/*
** mesh3d.cpp
**
** Textured, vertex coloured triangle lists drawn into a Bitmap with a
** camera matrix and a depth buffer. Wrapping and filtering are done in the
** fragment shader so non power of two pictures can repeat on GLES2 and the
** texture state shared with the rest of the engine is never changed.
** Opaque and blended groups whose picture size the GL can mipmap sample a
** mipmapped copy instead (trilinear, anisotropic when offered), so far,
** minified ground does not shimmer when the camera moves.
** Blended groups are drawn premultiplied and the target is turned back to
** straight alpha afterwards, so a half transparent picture on a cleared
** Bitmap shows its own colour, not a darkened one, when a sprite draws it.
*/

#include "mesh3d.h"

#include "sharedstate.h"
#include "bitmap.h"
#include "graphics.h"
#include "etc-internal.h"
#include "exception.h"
#include "debugwriter.h"

#include "gl-util.h"
#include "gl-meta.h"
#include "shader.h"
#include "glstate.h"

#include <SDL_video.h>

#include <algorithm>
#include <map>
#include <math.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <vector>

#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER 0x8D41
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT 0x8D00
#endif
#ifndef GL_DEPTH_COMPONENT16
#define GL_DEPTH_COMPONENT16 0x81A5
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_DEPTH_TEST
#define GL_DEPTH_TEST 0x0B71
#endif
#ifndef GL_LEQUAL
#define GL_LEQUAL 0x0203
#endif
#ifndef GL_DEPTH_BUFFER_BIT
#define GL_DEPTH_BUFFER_BIT 0x00000100
#endif
#ifndef GL_LINEAR_MIPMAP_LINEAR
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#endif
#ifndef GL_MIRRORED_REPEAT
#define GL_MIRRORED_REPEAT 0x8370
#endif
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF
#endif

#ifdef GLES2_HEADER
#define M3D_CALL GL_APIENTRY
#else
#define M3D_CALL APIENTRY
#endif

namespace
{

struct DepthFuns
{
	void (M3D_CALL *GenRenderbuffers)(GLsizei, GLuint *);
	void (M3D_CALL *DeleteRenderbuffers)(GLsizei, const GLuint *);
	void (M3D_CALL *BindRenderbuffer)(GLenum, GLuint);
	void (M3D_CALL *RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
	void (M3D_CALL *FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
	GLenum (M3D_CALL *CheckFramebufferStatus)(GLenum);
	void (M3D_CALL *DepthFunc)(GLenum);
	void (M3D_CALL *DepthMask)(GLboolean);

	bool loaded;
	bool ok;
};

DepthFuns df;

void *getProc(const char *name)
{
	void *f = SDL_GL_GetProcAddress(name);
	if (f)
		return f;

	std::string ext = std::string(name) + "EXT";
	return SDL_GL_GetProcAddress(ext.c_str());
}

bool loadDepthFuns()
{
	if (df.loaded)
		return df.ok;

	df.loaded = true;

#define M3D_LOAD(n) *(void **) &df.n = getProc("gl" #n)
	M3D_LOAD(GenRenderbuffers);
	M3D_LOAD(DeleteRenderbuffers);
	M3D_LOAD(BindRenderbuffer);
	M3D_LOAD(RenderbufferStorage);
	M3D_LOAD(FramebufferRenderbuffer);
	M3D_LOAD(CheckFramebufferStatus);
	M3D_LOAD(DepthFunc);
	M3D_LOAD(DepthMask);
#undef M3D_LOAD

	df.ok = df.GenRenderbuffers && df.DeleteRenderbuffers && df.BindRenderbuffer &&
	        df.RenderbufferStorage && df.FramebufferRenderbuffer &&
	        df.CheckFramebufferStatus && df.DepthFunc && df.DepthMask;

	if (!df.ok)
		Debug() << "Mesh3D: depth buffer functions missing";

	return df.ok;
}

/* Depth buffers by target size (GLES2 needs the size to match the target). A few are kept so
 * that drawing into pictures of different sizes in turn does not make a new one every time */
struct DepthBuffer
{
	GLuint id;
	int w, h;
	unsigned used;
};

enum { DepthKeep = 8 };
/* 16 bit depth: 2 bytes a pixel, so at most about 48 MB besides the buffer in use */
const long long DepthKeepPixels = 24LL * 1000 * 1000;

DepthBuffer depthKept[DepthKeep];
DepthBuffer depthRB;
unsigned depthTick;

void dropDepth(DepthBuffer &d)
{
	if (d.id)
		df.DeleteRenderbuffers(1, &d.id);
	d.id = 0;
	d.w = d.h = 0;
}

DepthBuffer *findDepth(int w, int h)
{
	for (int i = 0; i < DepthKeep; ++i)
		if (depthKept[i].id && depthKept[i].w == w && depthKept[i].h == h)
			return &depthKept[i];

	/* Make room: a free slot, and the other buffers within the pixel budget (oldest go first) */
	const long long need = (long long) w * h;
	for (;;)
	{
		long long total = 0;
		DepthBuffer *slot = 0, *old = 0;
		for (int i = 0; i < DepthKeep; ++i)
		{
			DepthBuffer &d = depthKept[i];
			if (!d.id)
			{
				slot = &d;
				continue;
			}
			total += (long long) d.w * d.h;
			if (!old || (int) (depthTick - d.used) > (int) (depthTick - old->used))
				old = &d;
		}

		if (!old || (slot && total + need <= DepthKeepPixels))
		{
			df.GenRenderbuffers(1, &slot->id);
			df.BindRenderbuffer(GL_RENDERBUFFER, slot->id);
			df.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
			df.BindRenderbuffer(GL_RENDERBUFFER, 0);
			slot->w = w;
			slot->h = h;
			return slot;
		}

		dropDepth(*old);
	}
}

bool bindDepth(int w, int h)
{
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		DepthBuffer *d = findDepth(w, h);
		d->used = ++depthTick;
		depthRB = *d;

		df.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, d->id);

		if (df.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
			return true;

		/* A kept buffer may be stale (lost context): make it again once */
		df.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
		dropDepth(*d);
		depthRB.id = 0;
		depthRB.w = depthRB.h = 0;
	}

	return false;
}

void unbindDepth()
{
	df.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
}

/* Bitmap drawn by a beginPass block, and whether its framebuffer still holds the depth buffer */
struct DrawPass
{
	Bitmap *target;
	GLuint held;
	bool attached;
} drawPass;

void releasePassDepth()
{
	if (!drawPass.attached)
		return;

	drawPass.attached = false;
	FBO::ID fbo(drawPass.held);
	FBO::bind(fbo);
	unbindDepth();
}

/* Bound framebuffer fbo gets the depth buffer unless the pass left it there */
bool holdDepth(FBO::ID fbo, int w, int h, bool inPass)
{
	if (inPass && drawPass.attached && drawPass.held == fbo.gl && depthRB.w == w && depthRB.h == h)
		return true;

	if (drawPass.attached)
	{
		releasePassDepth();
		FBO::bind(fbo);
	}

	if (!bindDepth(w, h))
		return false;

	if (inPass)
	{
		drawPass.attached = true;
		drawPass.held = fbo.gl;
	}

	return true;
}

struct MipFuns
{
	void (M3D_CALL *GenerateMipmap)(GLenum);
	void (M3D_CALL *TexParameterf)(GLenum, GLenum, GLfloat);
	void (M3D_CALL *GetFloatv)(GLenum, GLfloat *);

	bool loaded;
	bool ok;
	bool npot;
	float aniso;
};

MipFuns mf;

bool loadMipFuns()
{
	if (mf.loaded)
		return mf.ok;

	mf.loaded = true;
	*(void **) &mf.GenerateMipmap = getProc("glGenerateMipmap");
	*(void **) &mf.TexParameterf = getProc("glTexParameterf");
	*(void **) &mf.GetFloatv = getProc("glGetFloatv");
	mf.ok = mf.GenerateMipmap != 0;

	/* GLES2 mipmaps only power of two pictures unless the GL says otherwise */
	int esMajor = 0;
	const char *ver = (const char *) gl.GetString(GL_VERSION);
	if (ver)
	{
		const char *es = strstr(ver, "OpenGL ES ");
		if (es)
			sscanf(es + 10, "%d", &esMajor);
	}
	mf.npot = !gl.glsles || esMajor >= 3 || SDL_GL_ExtensionSupported("GL_OES_texture_npot");

	mf.aniso = 0.f;
	if (mf.TexParameterf && mf.GetFloatv && SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic"))
	{
		GLfloat m = 0.f;
		mf.GetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &m);
		mf.aniso = std::min(m, 4.0f);
	}

	if (!mf.ok)
		Debug() << "Mesh3D: glGenerateMipmap missing, no mipmaps";

	return mf.ok;
}

/* Mipmapped copy of one picture, refreshed when the picture changes, freed with it */
struct MipTex
{
	TEX::ID tex;
	bool dirty;
	sigslot::connection mod, gone;
};

std::map<Bitmap *, MipTex *> mips;

bool isPot(int v)
{
	return v > 0 && (v & (v - 1)) == 0;
}

void dropMip(Bitmap *b)
{
	std::map<Bitmap *, MipTex *>::iterator it = mips.find(b);
	if (it == mips.end())
		return;

	MipTex *m = it->second;
	m->mod.disconnect();
	m->gone.disconnect();
	TEX::del(m->tex);
	delete m;
	mips.erase(it);
}

/* Bring the copy up to date (binds framebuffers: call before binding the target) */
MipTex *prepareMip(Bitmap *b)
{
	if (!loadMipFuns())
		return 0;

	const TEXFBO &src = b->getGLTypes();
	if (src.width <= 0 || src.height <= 0)
		return 0;
	if (!mf.npot && (!isPot(src.width) || !isPot(src.height)))
		return 0;

	MipTex *m;
	std::map<Bitmap *, MipTex *>::iterator it = mips.find(b);
	if (it != mips.end())
	{
		m = it->second;
	}
	else
	{
		m = new MipTex();
		m->tex = TEX::gen();
		m->dirty = true;
		TEX::bind(m->tex);
		TEX::allocEmpty(src.width, src.height);
		m->mod = b->modified.connect([m]() { m->dirty = true; });
		m->gone = b->wasDisposed.connect([b]() { dropMip(b); });
		mips[b] = m;
	}

	if (m->dirty)
	{
		FBO::bind(src.fbo);
		TEX::bind(m->tex);
		gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, src.width, src.height);
		mf.GenerateMipmap(GL_TEXTURE_2D);
		m->dirty = false;
	}

	return m;
}

GLint wrapMode(int w)
{
	return w == 1 ? GL_REPEAT : w == 2 ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE;
}

const char meshVert[] =
"uniform mat4 mvp;\n"
"uniform vec4 eyeFade;\n"
"uniform vec2 fadeRange;\n"
"attribute vec3 position;\n"
"attribute vec2 texCoord;\n"
"attribute vec4 color;\n"
"varying highp vec2 v_uv;\n"
"varying lowp vec4 v_color;\n"
"void main()\n"
"{\n"
"	vec4 p = mvp * vec4(position, 1.0);\n"
"	p.y = -p.y;\n"
"	gl_Position = p;\n"
"	v_uv = texCoord;\n"
"	float k = smoothstep(fadeRange.x, fadeRange.y, distance(position, eyeFade.xyz));\n"
"	v_color = vec4(color.rgb, color.a * mix(1.0, k, eyeFade.w));\n"
"}\n";

/* Points: color = half width offset, half height offset, strength, unused */
const char pointVert[] =
"uniform mat4 mvp;\n"
"uniform vec3 right;\n"
"uniform vec3 move;\n"
"uniform float addMode;\n"
"attribute vec3 position;\n"
"attribute vec2 texCoord;\n"
"attribute vec4 color;\n"
"varying highp vec2 v_uv;\n"
"varying lowp vec4 v_color;\n"
"void main()\n"
"{\n"
"	vec4 p = mvp * vec4(position + move + right * color.x + vec3(0.0, color.y, 0.0), 1.0);\n"
"	p.y = -p.y;\n"
"	gl_Position = p;\n"
"	v_uv = texCoord;\n"
"	v_color = addMode > 0.5 ? vec4(vec3(color.z), 1.0) : vec4(1.0, 1.0, 1.0, color.z);\n"
"}\n";

const char meshFrag[] =
"#if defined(GLSLES) && !defined(GL_FRAGMENT_PRECISION_HIGH)\n"
"#define HP mediump\n"
"#else\n"
"#define HP highp\n"
"#endif\n"
"uniform sampler2D texture;\n"
"uniform HP vec2 texSize;\n"
"uniform vec2 wrap;\n"
"uniform float useTex;\n"
"uniform float smoothTex;\n"
"uniform float hwTex;\n"
"uniform float alphaMode;\n"
"uniform vec4 tint;\n"
"uniform vec3 addColor;\n"
"varying HP vec2 v_uv;\n"
"varying lowp vec4 v_color;\n"
"HP float wrapTexel(HP float i, HP float n, float m)\n"
"{\n"
"	if (m < 0.5) return clamp(i, 0.0, n - 1.0);\n"
"	if (m < 1.5) return i - n * floor(i / n);\n"
"	HP float p = 2.0 * n;\n"
"	HP float j = i - p * floor(i / p);\n"
"	return j < n ? j : p - 1.0 - j;\n"
"}\n"
"vec4 texel(HP vec2 i)\n"
"{\n"
"	HP vec2 j = vec2(wrapTexel(i.x, texSize.x, wrap.x), wrapTexel(i.y, texSize.y, wrap.y));\n"
"	return texture2D(texture, (j + 0.5) / texSize);\n"
"}\n"
"void main()\n"
"{\n"
"	vec4 c = v_color;\n"
"	if (useTex > 0.5)\n"
"	{\n"
"		HP vec2 p = v_uv * texSize;\n"
"		vec4 t;\n"
"		if (hwTex > 0.5)\n"
"			t = texture2D(texture, v_uv);\n"
"		else if (smoothTex > 0.5)\n"
"		{\n"
"			HP vec2 q = p - 0.5;\n"
"			HP vec2 i0 = floor(q);\n"
"			vec2 f = q - i0;\n"
"			t = mix(mix(texel(i0), texel(i0 + vec2(1.0, 0.0)), f.x),\n"
"			        mix(texel(i0 + vec2(0.0, 1.0)), texel(i0 + vec2(1.0, 1.0)), f.x), f.y);\n"
"		}\n"
"		else\n"
"			t = texel(floor(p));\n"
"		c *= t;\n"
"	}\n"
"	if (alphaMode < 0.5)\n"
"		c.a = 1.0;\n"
"	else if (alphaMode < 1.5)\n"
"	{\n"
"		if (c.a < 0.5) discard;\n"
"		c.a = 1.0;\n"
"	}\n"
"	c.rgb = c.rgb * tint.rgb + addColor;\n"
"	c.a *= tint.a;\n"
"	gl_FragColor = c;\n"
"}\n";

class MeshShader : public Shader
{
public:
	MeshShader(const char *vert, int vertSize, const char *name, const char *title)
	{
		Shader::init((const unsigned char *) vert, vertSize,
		             (const unsigned char *) meshFrag, sizeof(meshFrag) - 1,
		             name, "mesh3d", title);

		u_mvp = gl.GetUniformLocation(program, "mvp");
		u_texSize = gl.GetUniformLocation(program, "texSize");
		u_wrap = gl.GetUniformLocation(program, "wrap");
		u_useTex = gl.GetUniformLocation(program, "useTex");
		u_smooth = gl.GetUniformLocation(program, "smoothTex");
		u_hw = gl.GetUniformLocation(program, "hwTex");
		u_alpha = gl.GetUniformLocation(program, "alphaMode");
		u_tint = gl.GetUniformLocation(program, "tint");
		u_add = gl.GetUniformLocation(program, "addColor");
		u_tex = gl.GetUniformLocation(program, "texture");
		u_eyeFade = gl.GetUniformLocation(program, "eyeFade");
		u_fadeRange = gl.GetUniformLocation(program, "fadeRange");
		u_right = gl.GetUniformLocation(program, "right");
		u_move = gl.GetUniformLocation(program, "move");
		u_addMode = gl.GetUniformLocation(program, "addMode");
	}

	GLint u_mvp, u_texSize, u_wrap, u_useTex, u_smooth, u_hw, u_alpha, u_tint, u_add, u_tex;
	GLint u_eyeFade, u_fadeRange;
	GLint u_right, u_move, u_addMode;
};

MeshShader *meshShader;
bool meshShaderFailed;

MeshShader *getMeshShader()
{
	if (meshShader || meshShaderFailed)
		return meshShader;

	if (!loadDepthFuns())
	{
		meshShaderFailed = true;
		return 0;
	}

	try {
		meshShader = new MeshShader(meshVert, sizeof(meshVert) - 1, "mesh3d", "Mesh3DShader");
	} catch (const Exception &e) {
		meshShaderFailed = true;
		Debug() << "Mesh3D shader unavailable:" << e.msg;
	}

	return meshShader;
}

MeshShader *pointShader;
bool pointShaderFailed;

MeshShader *getPointShader()
{
	if (pointShader || pointShaderFailed)
		return pointShader;

	if (!getMeshShader())
	{
		pointShaderFailed = true;
		return 0;
	}

	try {
		pointShader = new MeshShader(pointVert, sizeof(pointVert) - 1, "mesh3d_points", "Mesh3DPointShader");
	} catch (const Exception &e) {
		pointShaderFailed = true;
		Debug() << "Mesh3D point shader unavailable:" << e.msg;
	}

	return pointShader;
}

struct MeshVertex
{
	float x, y, z, u, v, r, g, b, a;
};

const VertexAttribute meshAttr[] =
{
	{ Shader::Position, 3, GL_FLOAT, (GLvoid *) offsetof(MeshVertex, x) },
	{ Shader::TexCoord, 2, GL_FLOAT, (GLvoid *) offsetof(MeshVertex, u) },
	{ Shader::Color,    4, GL_FLOAT, (GLvoid *) offsetof(MeshVertex, r) },
};

bool m3dFinite(float v)
{
	return v == v && v - v == 0.0f;
}

const char unpremulFrag[] =
"#if defined(GLSLES) && !defined(GL_FRAGMENT_PRECISION_HIGH)\n"
"#define HP mediump\n"
"#else\n"
"#define HP highp\n"
"#endif\n"
"uniform sampler2D texture;\n"
"varying HP vec2 v_uv;\n"
"void main()\n"
"{\n"
"	vec4 c = texture2D(texture, v_uv);\n"
"	gl_FragColor = c.a > 0.0 ? vec4(min(c.rgb / c.a, 1.0), c.a) : vec4(0.0);\n"
"}\n";

class UnpremulShader : public Shader
{
public:
	UnpremulShader()
	{
		Shader::init((const unsigned char *) meshVert, sizeof(meshVert) - 1,
		             (const unsigned char *) unpremulFrag, sizeof(unpremulFrag) - 1,
		             "mesh3d", "mesh3d_unpremul", "Mesh3DUnpremulShader");

		u_mvp = gl.GetUniformLocation(program, "mvp");
		u_tex = gl.GetUniformLocation(program, "texture");
	}

	GLint u_mvp, u_tex;
};

UnpremulShader *unpremulShader;
bool unpremulFailed;

UnpremulShader *getUnpremulShader()
{
	if (unpremulShader || unpremulFailed)
		return unpremulShader;

	try {
		unpremulShader = new UnpremulShader();
	} catch (const Exception &e) {
		unpremulFailed = true;
		Debug() << "Mesh3D unpremultiply shader unavailable:" << e.msg;
	}

	return unpremulShader;
}

const float identityMat[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

/* Whole-target quad for the alpha passes; its texture coordinates cover w x h of a texW x texH copy */
struct PassQuad
{
	GLMeta::VAO vao;
	bool ready;
} passQuad;

void drawPassQuad(float su, float sv)
{
	if (!passQuad.ready)
	{
		passQuad.vao.attr = meshAttr;
		passQuad.vao.attrCount = sizeof(meshAttr) / sizeof(meshAttr[0]);
		passQuad.vao.vertSize = sizeof(MeshVertex);
		passQuad.vao.vbo = VBO::gen();
		passQuad.vao.ibo = IBO::gen();
		GLMeta::vaoInit(passQuad.vao);
		passQuad.ready = true;
	}

	/* the mesh vertex shader flips y, so v runs from 1 at y = -1 to 0 at y = 1 */
	const MeshVertex v[4] =
	{
		{ -1, -1, 0, 0,  sv, 1, 1, 1, 1 },
		{  1, -1, 0, su, sv, 1, 1, 1, 1 },
		{ -1,  1, 0, 0,  0,  1, 1, 1, 1 },
		{  1,  1, 0, su, 0,  1, 1, 1, 1 },
	};
	const GLushort idx[6] = { 0, 1, 2, 2, 1, 3 };

	GLMeta::vaoBind(passQuad.vao);
	VBO::bind(passQuad.vao.vbo);
	VBO::uploadData(sizeof(v), v);
	IBO::bind(passQuad.vao.ibo);
	IBO::uploadData(sizeof(idx), idx);
	gl.DrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0);
	GLMeta::vaoUnbind(passQuad.vao);
}

/* Bound target: rgb *= a in place, so straight content can take premultiplied blending */
void premultiplyTarget(MeshShader *shader)
{
	shader->bind();
	gl.UniformMatrix4fv(shader->u_mvp, 1, GL_FALSE, identityMat);
	gl.Uniform1f(shader->u_useTex, 0.0f);
	gl.Uniform1f(shader->u_alpha, 2.0f);
	gl.Uniform4f(shader->u_tint, 1, 1, 1, 1);
	gl.Uniform3f(shader->u_add, 0, 0, 0);

	glState.blend.set(true);
	gl.BlendEquation(GL_FUNC_ADD);
	gl.BlendFuncSeparate(GL_ZERO, GL_DST_ALPHA, GL_ZERO, GL_ONE);
	drawPassQuad(1, 1);
	glState.blendMode.refresh();
}

/* Copy of the target the unpremultiply pass reads; grows, never shrinks */
struct CopyTex
{
	TEX::ID tex;
	int w, h;
} copyTex;

/* Bound target: rgb /= a (a = 0 gives 0), back to the straight alpha sprites expect */
void unpremultiplyTarget(int w, int h)
{
	UnpremulShader *shader = getUnpremulShader();
	if (!shader)
		return;

	if (copyTex.w < w || copyTex.h < h)
	{
		if (copyTex.w == 0)
			copyTex.tex = TEX::gen();
		copyTex.w = std::max(copyTex.w, w);
		copyTex.h = std::max(copyTex.h, h);
		TEX::bind(copyTex.tex);
		TEX::allocEmpty(copyTex.w, copyTex.h);
		TEX::setRepeat(false);
		TEX::setSmooth(false);
	}

	TEX::bind(copyTex.tex);
	gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);

	shader->bind();
	gl.UniformMatrix4fv(shader->u_mvp, 1, GL_FALSE, identityMat);
	gl.Uniform1i(shader->u_tex, 0);

	glState.blend.set(false);
	drawPassQuad((float) w / copyTex.w, (float) h / copyTex.h);
}

} // namespace

struct MeshGroup
{
	Bitmap *texture;
	int first, count;
	int wrapS, wrapT, alpha;
	bool smooth;
	bool visible;
};

struct Mesh3DPrivate
{
	GLMeta::VAO vao;
	bool vaoReady;
	int vertexCount;
	int pointCount;
	std::vector<MeshGroup> groups;
	float eyeFade[5];
	bool eyeFadeOn;

	Mesh3DPrivate()
	    : vaoReady(false),
	      vertexCount(0),
	      pointCount(0),
	      eyeFadeOn(false)
	{}

	void ensureVAO()
	{
		if (vaoReady)
			return;

		vao.attr = meshAttr;
		vao.attrCount = sizeof(meshAttr) / sizeof(meshAttr[0]);
		vao.vertSize = sizeof(MeshVertex);
		vao.vbo = VBO::gen();
		vao.ibo = IBO::gen();

		GLMeta::vaoInit(vao);
		vaoReady = true;
	}

	void fini()
	{
		if (!vaoReady)
			return;

		GLMeta::vaoFini(vao);
		VBO::del(vao.vbo);
		IBO::del(vao.ibo);
		vaoReady = false;
	}
};

Mesh3D::Mesh3D()
{
	p = new Mesh3DPrivate();
}

Mesh3D::~Mesh3D()
{
	dispose();
}

int Mesh3D::setVertices(const float *data, int count)
{
	guardDisposed();

	if (count < 0)
		count = 0;
	if (count > MaxVertices)
		count = MaxVertices;
	count -= count % 3;

	std::vector<MeshVertex> verts((size_t) count);
	for (int i = 0; i < count; ++i)
	{
		float *dst = &verts[i].x;
		for (int k = 0; k < VertexFloats; ++k)
		{
			float v = data[i * VertexFloats + k];
			dst[k] = m3dFinite(v) ? v : 0.0f;
		}
	}

	std::vector<GLushort> index((size_t) count);
	for (int i = 0; i < count; ++i)
		index[i] = (GLushort) i;

	p->ensureVAO();

	GLMeta::vaoBind(p->vao);
	VBO::bind(p->vao.vbo);
	VBO::uploadData((GLsizeiptr) (count * sizeof(MeshVertex)), count ? &verts[0] : 0);
	IBO::bind(p->vao.ibo);
	IBO::uploadData((GLsizeiptr) (count * sizeof(GLushort)), count ? &index[0] : 0);
	GLMeta::vaoUnbind(p->vao);

	p->vertexCount = count;
	p->pointCount = 0;

	return count;
}

int Mesh3D::setPoints(const float *data, int count)
{
	guardDisposed();

	count = clamp(count, 0, (int) MaxPoints);

	std::vector<MeshVertex> verts((size_t) count * 4);
	std::vector<GLushort> index((size_t) count * 6);
	for (int i = 0; i < count; ++i)
	{
		float q[PointFloats];
		for (int k = 0; k < PointFloats; ++k)
		{
			const float v = data[i * PointFloats + k];
			q[k] = m3dFinite(v) ? v : 0.0f;
		}

		for (int c = 0; c < 4; ++c)
		{
			const bool rightSide = c == 1 || c == 2;
			const bool top = c >= 2;
			const MeshVertex v = { q[0], q[1], q[2], rightSide ? q[6] : q[5], top ? q[7] : q[8],
			                       rightSide ? q[3] : -q[3], top ? q[4] : -q[4], q[9], 1.0f };
			verts[i * 4 + c] = v;
		}

		const int order[6] = { 0, 1, 2, 0, 2, 3 };
		for (int k = 0; k < 6; ++k)
			index[i * 6 + k] = (GLushort) (i * 4 + order[k]);
	}

	p->ensureVAO();

	GLMeta::vaoBind(p->vao);
	VBO::bind(p->vao.vbo);
	VBO::uploadData((GLsizeiptr) (verts.size() * sizeof(MeshVertex)), count ? &verts[0] : 0);
	IBO::bind(p->vao.ibo);
	IBO::uploadData((GLsizeiptr) (index.size() * sizeof(GLushort)), count ? &index[0] : 0);
	GLMeta::vaoUnbind(p->vao);

	p->vertexCount = 0;
	p->pointCount = count;

	return count;
}

int Mesh3D::getPointCount() const
{
	guardDisposed();
	return p->pointCount;
}

int Mesh3D::getVertexCount() const
{
	guardDisposed();
	return p->vertexCount;
}

int Mesh3D::addGroup(Bitmap *texture, int first, int count,
                     int wrapS, int wrapT, int alpha, bool smooth)
{
	guardDisposed();

	if (texture)
		texture->ensureNonMega();

	MeshGroup g;
	g.texture = texture;
	g.first = first < 0 ? 0 : first;
	g.count = count < 0 ? 0 : count;
	g.count -= g.count % 3;
	g.wrapS = clamp(wrapS, 0, 2);
	g.wrapT = clamp(wrapT, 0, 2);
	g.alpha = clamp(alpha, 0, 4);
	g.smooth = smooth;
	g.visible = true;

	p->groups.push_back(g);

	return (int) p->groups.size() - 1;
}

void Mesh3D::clearGroups()
{
	guardDisposed();
	p->groups.clear();
}

int Mesh3D::getGroupCount() const
{
	guardDisposed();
	return (int) p->groups.size();
}

void Mesh3D::setGroupVisible(int index, bool visible)
{
	guardDisposed();

	if (index >= 0 && index < (int) p->groups.size())
		p->groups[index].visible = visible;
}

void Mesh3D::setEyeFade(const float *v)
{
	guardDisposed();

	p->eyeFadeOn = v && v[4] > v[3];
	if (p->eyeFadeOn)
		memcpy(p->eyeFade, v, sizeof(p->eyeFade));
}

void Mesh3D::render(Bitmap *target, const float *mvp,
                    const float *clearColor, const float *tint, const float *add,
                    bool keepDepth)
{
	guardDisposed();

	if (!target || target->isDisposed())
		return;

	target->ensureNonMega();

	MeshShader *shader = getMeshShader();
	if (!shader)
		return;

	TEXFBO &dst = target->renderTwin(shState->graphics().renderScale());
	const int w = dst.width;
	const int h = dst.height;

	if (w <= 0 || h <= 0)
		return;

	/* mipmapped copies for opaque and blended groups (cutout keeps its exact alpha edge) */
	std::vector<MipTex *> mip(p->groups.size(), (MipTex *) 0);
	for (size_t i = 0; i < p->groups.size(); ++i)
	{
		const MeshGroup &g = p->groups[i];
		if (g.visible && g.count > 0 && g.alpha != AlphaCutout &&
		    g.texture && !g.texture->isDisposed() && g.texture != target && !g.texture->hasTwin())
			mip[i] = prepareMip(g.texture);
	}

	FBO::bind(dst.fbo);

	const bool inPass = drawPass.target == target;

	if (!holdDepth(dst.fbo, w, h, inPass))
	{
		Debug() << "Mesh3D: target framebuffer incomplete with depth";
		return;
	}

	glState.viewport.pushSet(IntRect(0, 0, w, h));
	glState.scissorTest.pushSet(false);
	glState.blend.pushSet(false);
	glState.blendMode.pushSet(BlendNormal);

	/* Blended groups are drawn premultiplied (BlendNormal scales the source by its alpha but
	 * not the target), then the target is turned back to straight alpha */
	bool blendGroups = false;
	if (!inPass && p->vaoReady && p->vertexCount > 0)
		for (size_t i = 0; i < p->groups.size(); ++i)
		{
			const MeshGroup &g = p->groups[i];
			if (g.visible && g.count > 0 && g.first < p->vertexCount && g.alpha == AlphaBlend)
			{
				blendGroups = true;
				break;
			}
		}

	df.DepthMask(GL_TRUE);

	if (clearColor)
	{
		const float k = blendGroups ? clearColor[3] : 1.0f;
		glState.clearColor.pushSet(Vec4(clearColor[0] * k, clearColor[1] * k, clearColor[2] * k, clearColor[3]));
		gl.Clear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
		glState.clearColor.pop();
	}
	else
	{
		if (!keepDepth)
			gl.Clear(GL_DEPTH_BUFFER_BIT);
		if (blendGroups)
			premultiplyTarget(shader);
	}

	gl.Enable(GL_DEPTH_TEST);
	df.DepthFunc(GL_LEQUAL);

	shader->bind();
	gl.UniformMatrix4fv(shader->u_mvp, 1, GL_FALSE, mvp);
	gl.Uniform1i(shader->u_tex, 0);
	gl.Uniform4f(shader->u_tint, tint[0], tint[1], tint[2], tint[3]);
	gl.Uniform3f(shader->u_add, add[0], add[1], add[2]);
	if (p->eyeFadeOn)
	{
		gl.Uniform4f(shader->u_eyeFade, p->eyeFade[0], p->eyeFade[1], p->eyeFade[2], 1.0f);
		gl.Uniform2f(shader->u_fadeRange, p->eyeFade[3], p->eyeFade[4]);
	}
	else
	{
		gl.Uniform4f(shader->u_eyeFade, 0, 0, 0, 0);
		gl.Uniform2f(shader->u_fadeRange, 0, 1);
	}

	gl.ActiveTexture(GL_TEXTURE0);

	if (p->vaoReady && p->vertexCount > 0)
	{
		GLMeta::vaoBind(p->vao);

		for (size_t i = 0; i < p->groups.size(); ++i)
		{
			const MeshGroup &g = p->groups[i];

			if (!g.visible || g.count == 0 || g.first >= p->vertexCount)
				continue;

			const int count = std::min(g.count, p->vertexCount - g.first);
			const bool hasTex = g.texture && !g.texture->isDisposed();

			const bool hw = hasTex && mip[i];

			if (hw)
			{
				TEXFBO &src = g.texture->getGLTypes();
				TEX::bind(mip[i]->tex);
				gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapMode(g.wrapS));
				gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapMode(g.wrapT));
				gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
				gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g.smooth ? GL_LINEAR : GL_NEAREST);
				if (mf.aniso > 1.f)
					mf.TexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, mf.aniso);
				gl.Uniform2f(shader->u_texSize, (float) src.width, (float) src.height);
			}
			else if (hasTex)
			{
				TEXFBO &src = g.texture->shownGLTypes();
				TEX::bind(src.tex);
				gl.Uniform2f(shader->u_texSize, (float) src.width, (float) src.height);
			}

			gl.Uniform1f(shader->u_hw, hw ? 1.0f : 0.0f);

			gl.Uniform1f(shader->u_useTex, hasTex ? 1.0f : 0.0f);
			gl.Uniform2f(shader->u_wrap, (float) g.wrapS, (float) g.wrapT);
			gl.Uniform1f(shader->u_smooth, g.smooth ? 1.0f : 0.0f);
			gl.Uniform1f(shader->u_alpha, (float) g.alpha);

			if (g.alpha >= AlphaBlend)
			{
				glState.blend.set(true);
				glState.blendMode.set(g.alpha == AlphaAdd ? BlendAddition :
				                      g.alpha == AlphaSub ? BlendSubstraction : BlendNormal);
				df.DepthMask(GL_FALSE);
			}
			else
			{
				glState.blend.set(false);
				df.DepthMask(GL_TRUE);
			}

			gl.DrawElements(GL_TRIANGLES, count, GL_UNSIGNED_SHORT,
			                (const GLvoid *) (g.first * sizeof(GLushort)));
		}

		GLMeta::vaoUnbind(p->vao);
	}

	df.DepthMask(GL_TRUE);
	gl.Disable(GL_DEPTH_TEST);

	if (blendGroups)
		unpremultiplyTarget(w, h);

	if (!inPass)
		unbindDepth();

	glState.blendMode.pop();
	glState.blend.pop();
	glState.scissorTest.pop();
	glState.viewport.pop();

	if (target->hasTwin())
		target->twinDrawn();
	else
		target->gpuDrawn();
}

void Mesh3D::renderPoints(Bitmap *target, const float *mvp, int group, const float *right,
                          const float *draws, int drawCount, bool keepDepth)
{
	guardDisposed();

	if (!target || target->isDisposed() || drawCount <= 0 || !p->vaoReady || p->pointCount == 0)
		return;
	if (group < 0 || group >= (int) p->groups.size())
		return;

	const MeshGroup &g = p->groups[group];
	if (!g.visible || !g.texture || g.texture->isDisposed() || g.texture == target)
		return;

	target->ensureNonMega();

	MeshShader *shader = getPointShader();
	if (!shader)
		return;

	TEXFBO &dst = target->renderTwin(shState->graphics().renderScale());
	const int w = dst.width;
	const int h = dst.height;

	if (w <= 0 || h <= 0)
		return;

	MipTex *mip = g.texture->hasTwin() ? 0 : prepareMip(g.texture);

	FBO::bind(dst.fbo);

	const bool inPass = drawPass.target == target;

	if (!holdDepth(dst.fbo, w, h, inPass))
	{
		Debug() << "Mesh3D: target framebuffer incomplete with depth";
		return;
	}

	const bool additive = g.alpha == AlphaAdd;

	glState.viewport.pushSet(IntRect(0, 0, w, h));
	glState.scissorTest.pushSet(false);
	glState.blend.pushSet(false);
	glState.blendMode.pushSet(BlendNormal);

	df.DepthMask(GL_TRUE);
	if (!keepDepth)
		gl.Clear(GL_DEPTH_BUFFER_BIT);
	if (!additive && !inPass)
		premultiplyTarget(getMeshShader());

	gl.Enable(GL_DEPTH_TEST);
	df.DepthFunc(GL_LEQUAL);
	df.DepthMask(GL_FALSE);

	shader->bind();
	gl.UniformMatrix4fv(shader->u_mvp, 1, GL_FALSE, mvp);
	gl.Uniform3f(shader->u_right, right[0], right[1], right[2]);
	gl.Uniform1f(shader->u_addMode, additive ? 1.0f : 0.0f);
	gl.Uniform1i(shader->u_tex, 0);
	gl.Uniform3f(shader->u_add, 0, 0, 0);
	gl.Uniform1f(shader->u_useTex, 1.0f);
	gl.Uniform1f(shader->u_hw, mip ? 1.0f : 0.0f);
	gl.Uniform2f(shader->u_wrap, (float) g.wrapS, (float) g.wrapT);
	gl.Uniform1f(shader->u_smooth, g.smooth ? 1.0f : 0.0f);
	gl.Uniform1f(shader->u_alpha, (float) g.alpha);

	gl.ActiveTexture(GL_TEXTURE0);

	if (mip)
	{
		TEXFBO &src = g.texture->getGLTypes();
		TEX::bind(mip->tex);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapMode(g.wrapS));
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapMode(g.wrapT));
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
		gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g.smooth ? GL_LINEAR : GL_NEAREST);
		if (mf.aniso > 1.f)
			mf.TexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_ANISOTROPY_EXT, mf.aniso);
		gl.Uniform2f(shader->u_texSize, (float) src.width, (float) src.height);
	}
	else
	{
		TEXFBO &src = g.texture->shownGLTypes();
		TEX::bind(src.tex);
		gl.Uniform2f(shader->u_texSize, (float) src.width, (float) src.height);
	}

	glState.blend.set(true);
	glState.blendMode.set(additive ? BlendAddition : BlendNormal);

	GLMeta::vaoBind(p->vao);

	for (int i = 0; i < drawCount; ++i)
	{
		const float *d = draws + i * PointDrawFloats;
		const int first = clamp((int) d[0], 0, p->pointCount);
		const int count = clamp((int) d[1], 0, p->pointCount - first);
		if (count == 0)
			continue;

		gl.Uniform3f(shader->u_move, d[2], d[3], d[4]);
		gl.Uniform4f(shader->u_tint, d[5], d[6], d[7], d[8]);
		gl.DrawElements(GL_TRIANGLES, count * 6, GL_UNSIGNED_SHORT,
		                (const GLvoid *) (first * 6 * sizeof(GLushort)));
	}

	GLMeta::vaoUnbind(p->vao);

	df.DepthMask(GL_TRUE);
	gl.Disable(GL_DEPTH_TEST);

	if (!additive && !inPass)
		unpremultiplyTarget(w, h);

	if (!inPass)
		unbindDepth();

	glState.blendMode.pop();
	glState.blend.pop();
	glState.scissorTest.pop();
	glState.viewport.pop();

	if (target->hasTwin())
		target->twinDrawn();
	else
		target->gpuDrawn();
}

void Mesh3D::beginPass(Bitmap *target)
{
	releasePassDepth();
	drawPass.target = target;
}

void Mesh3D::endPass()
{
	if (drawPass.target && drawPass.target->isDisposed())
		drawPass.attached = false;

	releasePassDepth();
	drawPass.target = 0;
}

bool Mesh3D::available()
{
	return getMeshShader() != 0;
}

void Mesh3D::cameraMatrix(const float *eye, const float *target, float fovY,
                          float aspect, float zNear, float zFar, float *out)
{
	float f[3] = { target[0] - eye[0], target[1] - eye[1], target[2] - eye[2] };
	float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
	if (fl < 1e-6f)
		fl = 1e-6f;
	for (int i = 0; i < 3; ++i)
		f[i] /= fl;

	/* s = f x up, up = (0, 1, 0) */
	float s[3] = { -f[2], 0.0f, f[0] };
	float sl = sqrtf(s[0] * s[0] + s[2] * s[2]);
	if (sl < 1e-6f)
	{
		s[0] = 1.0f; s[2] = 0.0f; sl = 1.0f;
	}
	s[0] /= sl; s[2] /= sl;

	/* u = s x f */
	float u[3] = { s[1] * f[2] - s[2] * f[1],
	               s[2] * f[0] - s[0] * f[2],
	               s[0] * f[1] - s[1] * f[0] };

	float view[16] = {
		s[0], u[0], -f[0], 0,
		s[1], u[1], -f[1], 0,
		s[2], u[2], -f[2], 0,
		-(s[0] * eye[0] + s[1] * eye[1] + s[2] * eye[2]),
		-(u[0] * eye[0] + u[1] * eye[1] + u[2] * eye[2]),
		 (f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2]), 1
	};

	if (aspect <= 0.0f)
		aspect = 1.0f;
	if (zNear <= 0.0f)
		zNear = 0.01f;
	if (zFar <= zNear)
		zFar = zNear + 1.0f;

	const float t = 1.0f / tanf(fovY * 0.5f * 3.14159265358979f / 180.0f);
	float proj[16] = {
		t / aspect, 0, 0, 0,
		0, t, 0, 0,
		0, 0, (zFar + zNear) / (zNear - zFar), -1,
		0, 0, (2.0f * zFar * zNear) / (zNear - zFar), 0
	};

	for (int c = 0; c < 4; ++c)
		for (int r = 0; r < 4; ++r)
		{
			float v = 0.0f;
			for (int k = 0; k < 4; ++k)
				v += proj[k * 4 + r] * view[c * 4 + k];
			out[c * 4 + r] = v;
		}
}

void Mesh3D::modelMatrix(const float *mvp, float tx, float ty, float tz,
                         float s, float rotYDeg, float *out)
{
	const float a = rotYDeg * 3.14159265358979f / 180.0f;
	const float c = cosf(a) * s, sn = sinf(a) * s;
	const float model[16] = {
		c,  0, -sn, 0,
		0,  s,  0,  0,
		sn, 0,  c,  0,
		tx, ty, tz, 1
	};

	for (int col = 0; col < 4; ++col)
		for (int r = 0; r < 4; ++r)
		{
			float v = 0.0f;
			for (int k = 0; k < 4; ++k)
				v += mvp[k * 4 + r] * model[col * 4 + k];
			out[col * 4 + r] = v;
		}
}

static bool projectClip(const float *m, float x, float y, float z,
                        int width, int height, float *sx, float *sy, float *depth)
{
	float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
	float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
	float cz = m[2] * x + m[6] * y + m[10] * z + m[14];
	float cw = m[3] * x + m[7] * y + m[11] * z + m[15];

	if (cw <= 1e-6f)
		return false;

	*sx = (cx / cw * 0.5f + 0.5f) * width;
	*sy = (0.5f - cy / cw * 0.5f) * height;
	*depth = cz / cw * 0.5f + 0.5f;

	return true;
}

bool Mesh3D::project(const float *mvp, float x, float y, float z,
                     int width, int height, float *out)
{
	float sx, sy, d, ux, uy, ud;

	if (!projectClip(mvp, x, y, z, width, height, &sx, &sy, &d))
		return false;

	out[0] = sx;
	out[1] = sy;
	out[2] = d;
	out[3] = 0.0f;

	if (projectClip(mvp, x, y + 1.0f, z, width, height, &ux, &uy, &ud))
		out[3] = sqrtf((ux - sx) * (ux - sx) + (uy - sy) * (uy - sy));

	return true;
}

void Mesh3D::releaseResources()
{
	p->fini();
	delete p;
}

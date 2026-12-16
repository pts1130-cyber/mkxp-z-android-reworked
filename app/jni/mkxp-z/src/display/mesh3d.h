/*
** mesh3d.h
**
** Textured, vertex coloured triangle lists drawn into a Bitmap with a
** camera matrix and a depth buffer.
*/

#ifndef MESH3D_H
#define MESH3D_H

#include "disposable.h"

class Bitmap;

struct Mesh3DPrivate;

class Mesh3D : public Disposable
{
public:
	/* x y z u v r g b a; v = 0 is the top row of the picture */
	enum { VertexFloats = 9, MaxVertices = 65535 };

	/* x y z half_w half_h u0 u1 v0 v1 strength: a quad that turns to the camera when drawn */
	enum { PointFloats = 10, MaxPoints = 16383 };
	/* first count, move x y z, multiplier r g b a */
	enum { PointDrawFloats = 9 };

	enum Wrap { WrapClamp = 0, WrapRepeat = 1, WrapMirror = 2 };
	enum Alpha { AlphaOpaque = 0, AlphaCutout = 1, AlphaBlend = 2, AlphaAdd = 3, AlphaSub = 4 };

	Mesh3D();
	~Mesh3D();

	int setVertices(const float *data, int count);
	int getVertexCount() const;

	/* Replaces the vertices; only renderPoints draws them */
	int setPoints(const float *data, int count);
	int getPointCount() const;

	int addGroup(Bitmap *texture, int first, int count,
	             int wrapS, int wrapT, int alpha, bool smooth);
	void clearGroups();
	int getGroupCount() const;
	void setGroupVisible(int index, bool visible);
	/* Vertex alpha times smoothstep(near, far, distance to eye), mesh space:
	 * eye x y z, near, far; null turns it off */
	void setEyeFade(const float *v);

	/* mvp: 16 floats, column major, GL clip space (y up).
	 * tint multiplies rgba, add is added to rgb after the tint. */
	void render(Bitmap *target, const float *mvp,
	            const float *clearColor, const float *tint, const float *add,
	            bool keepDepth = false);

	/* Draws ranges of the points with one target pass. group: its picture, alpha mode
	 * (blend multiplies alpha by strength, add multiplies colour by it); right: world
	 * direction of the quads' width, their height is +y */
	void renderPoints(Bitmap *target, const float *mvp, int group, const float *right,
	                  const float *draws, int drawCount, bool keepDepth);

	/* Until endPass, draws into target keep its depth buffer attached and skip the straight
	 * alpha conversion. Only for a target whose every pixel is opaque after the first draw */
	static void beginPass(Bitmap *target);
	static void endPass();

	static bool available();

	/* Column-major perspective(fovY) * lookAt(eye, target, up = +y) */
	static void cameraMatrix(const float *eye, const float *target, float fovY,
	                         float aspect, float zNear, float zFar, float *out);
	/* Bitmap pixel position (y down) of a point; false when behind the camera.
	 * out: x, y, depth (0..1), pixels per world unit at that point */
	/* out = mvp * translate(t) * rotateY(deg) * scale(s) */
	static void modelMatrix(const float *mvp, float tx, float ty, float tz,
	                        float s, float rotYDeg, float *out);
	static bool project(const float *mvp, float x, float y, float z,
	                    int width, int height, float *out);

private:
	Mesh3DPrivate *p;

	void releaseResources();
	const char *klassName() const { return "mesh3d"; }
};

#endif // MESH3D_H

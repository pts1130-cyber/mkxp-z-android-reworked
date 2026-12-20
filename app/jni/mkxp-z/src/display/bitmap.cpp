/*
 ** bitmap.cpp
 **
 ** This file is part of mkxp.
 **
 ** Copyright (C) 2013 Jonas Kulla <Nyocurio@gmail.com>
 **
 ** mkxp is free software: you can redistribute it and/or modify
 ** it under the terms of the GNU General Public License as published by
 ** the Free Software Foundation, either version 2 of the License, or
 ** (at your option) any later version.
 **
 ** mkxp is distributed in the hope that it will be useful,
 ** but WITHOUT ANY WARRANTY; without even the implied warranty of
 ** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 ** GNU General Public License for more details.
 **
 ** You should have received a copy of the GNU General Public License
 ** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "bitmap.h"

#include <SDL.h>
#include <SDL_image.h>
#include <SDL_ttf.h>
#include <SDL_rect.h>
#include <SDL_surface.h>

#include <pixman.h>

#include "gl-util.h"
#include "gl-meta.h"
#include "quad.h"
#include "quadarray.h"
#include "transform.h"
#include "exception.h"

#include "sharedstate.h"
#include "glstate.h"
#include "texpool.h"
#include "shader.h"
#include "filesystem.h"
#include "font.h"
#include "eventthread.h"
#include "graphics.h"
#include "system.h"
#include "util/util.h"

#include "debugwriter.h"
#include "arc-prof.h"

#include "sigslot/signal.hpp"

#include <math.h>
#include <stdio.h>
#include <algorithm>
#include <vector>
#include <string.h>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <deque>
#include <map>
#include <unordered_set>
#include <list>
#include <stdlib.h>

extern "C" {
#include "libnsgif/libnsgif.h"
}

#define GUARD_MEGA \
{ \
if (p->megaSurface) \
throw Exception(Exception::MKXPError, \
"Operation not supported for mega surfaces"); \
}

#define GUARD_ANIMATED \
{ \
if (p->animation.enabled) \
throw Exception(Exception::MKXPError, \
"Operation not supported for animated bitmaps"); \
}

#define GUARD_UNANIMATED \
{ \
if (!p->animation.enabled) \
throw Exception(Exception::MKXPError, \
"Operation not supported for static bitmaps"); \
}

#define OUTLINE_SIZE 1

#define GUARD_SCALED \
{ \
if (p->lscale > 1) \
throw Exception(Exception::MKXPError, \
"Operation not supported for scaled bitmaps"); \
}

struct BitmapPrivate;
static void arcKeepRemove(BitmapPrivate *p);
static void arcKeepRegister(BitmapPrivate *p);

/* Normalize (= ensure width and
 * height are positive) */
static IntRect normalizedRect(const IntRect &rect)
{
    IntRect norm = rect;
    
    if (norm.w < 0)
    {
        norm.w = -norm.w;
        norm.x -= norm.w;
    }
    
    if (norm.h < 0)
    {
        norm.h = -norm.h;
        norm.y -= norm.h;
    }
    
    return norm;
}


// libnsgif loading callbacks, taken pretty much straight from their tests

static void *gif_bitmap_create(int width, int height)
{
    /* ensure a stupidly large bitmap is not created */
    return calloc(width * height, 4);
}


static void gif_bitmap_set_opaque(void *bitmap, bool opaque)
{
    (void) opaque;  /* unused */
    (void) bitmap;  /* unused */
    assert(bitmap);
}


static bool gif_bitmap_test_opaque(void *bitmap)
{
    (void) bitmap;  /* unused */
    assert(bitmap);
    return false;
}


static unsigned char *gif_bitmap_get_buffer(void *bitmap)
{
    assert(bitmap);
    return (unsigned char *)bitmap;
}


static void gif_bitmap_destroy(void *bitmap)
{
    assert(bitmap);
    free(bitmap);
}


static void gif_bitmap_modified(void *bitmap)
{
    (void) bitmap;  /* unused */
    assert(bitmap);
    return;
}

// --------------------

/* ARC: registry of live bitmaps so the picture memory can be summed natively
 * (the Ruby ObjectSpace walk cost 90-150 ms per snapshot). */
struct BitmapPrivate;
static std::unordered_set<BitmapPrivate*> g_arcLiveBitmaps;
static std::mutex g_arcLiveMx;

struct BitmapPrivate
{
    Bitmap *self;
    unsigned int modCount = 0;
    
    struct {
        int width;
        int height;
        
        bool enabled;
        bool playing;
        bool needsReset;
        bool loop;
        std::vector<TEXFBO> frames;
        float fps;
        int lastFrame;
        unsigned long long startTime;
        unsigned long long playTime;
        
        inline unsigned int currentFrameIRaw() {
            if (fps <= 0) return lastFrame;
            return floor(lastFrame + (playTime / ((1 / fps) * 1000000)));
        }
        
        unsigned int currentFrameI() {
            if (!playing || needsReset) return lastFrame;
            int i = currentFrameIRaw();
            return (loop) ? fmod(i, frames.size()) : (i > (int)frames.size() - 1) ? (int)frames.size() - 1 : i;
        }
        
        inline TEXFBO &currentFrame() {
            int i = currentFrameI();
            return frames[i];
        }
        
        inline void play() {
            playing = true;
            needsReset = true;
        }
        
        inline void stop() {
            lastFrame = currentFrameI();
            playing = false;
        }
        
        inline void seek(int frame) {
            lastFrame = clamp(frame, 0, (int)frames.size());
        }
        
        void updateTimer() {
            if (needsReset) {
                lastFrame = currentFrameI();
                playTime = 0;
                startTime = shState->runTime();
                needsReset = false;
                return;
            }
            
            playTime = shState->runTime() - startTime;
            return;
        }
    } animation;
    
    sigslot::connection prepareCon;
    
    TEXFBO gl;
    
    Font *font;
    
    /* "Mega surfaces" are a hack to allow Tilesets to be used
     * whose Bitmaps don't fit into a regular texture. They're
     * kept in RAM and will throw an error if they're used in
     * any context other than as Tilesets */
    SDL_Surface *megaSurface;
    
    /* A cached version of the bitmap in client memory, for
     * getPixel calls. Is invalidated any time the bitmap
     * is modified */
    SDL_Surface *surface;
    SDL_PixelFormat *format;
    
    /* The 'tainted' area describes which parts of the
     * bitmap are not cleared, ie. don't have 0 opacity.
     * If we're blitting / drawing text to a cleared part
     * with full opacity, we can disregard any old contents
     * in the texture and blit to it directly, saving
     * ourselves the expensive blending calculation */
    pixman_region16_t tainted;
    
    /* ARC: set_pixel batching. A script that calls set_pixel tens of
     * thousands of times used to do one 1x1 glTexSubImage2D per call (0.5 s
     * freeze on the phone). Now the pixels are written to the CPU copy
     * (surface) and the changed rectangle is uploaded ONCE, right before the
     * texture is used by anything else (flushPending is called from every
     * path that touches the GL texture/FBO of this bitmap). */
    bool pendDirty;
    int pendX1, pendY1, pendX2, pendY2;   /* bounding box, x2/y2 exclusive */
    int spStreak;                         /* consecutive setPixel calls */

    /* ARC: logical scale. gl holds the texture at 1/lscale size, width()/height()
     * report gl size * lscale (see Bitmap(const char*, int)) */
    int lscale;

    /* Sprite draws sample this bitmap with linear filtering */
    bool smooth;

    /* Copy with more pixels that 3D is drawn into and sprites show. twinNew: it
     * holds something this picture does not; twinOld: the other way round */
    TEXFBO twin;
    bool twinNew, twinOld;

    /* ARC: 'surface' (decoded file pixels or a read-back) is kept in RAM, bounded
     * by ARC_KEEP_MAX_BYTES across all bitmaps, so raw_data/get_pixel on a fresh
     * picture is a memcpy instead of a GPU read-back */
    bool kept;
    std::list<BitmapPrivate *>::iterator keepIt;
    
    BitmapPrivate(Bitmap *self)
    : self(self),
    megaSurface(0),
    surface(0),
    pendDirty(false),
    pendX1(0), pendY1(0), pendX2(0), pendY2(0),
    spStreak(0),
    lscale(1),
    smooth(false),
    twinNew(false),
    twinOld(false),
    kept(false)
    {
        format = SDL_AllocFormat(SDL_PIXELFORMAT_ABGR8888);
        
        animation.width = 0;
        animation.height = 0;
        animation.enabled = false;
        animation.playing = false;
        animation.loop = true;
        animation.playTime = 0;
        animation.startTime = 0;
        animation.fps = 0;
        animation.lastFrame = 0;
        
        prepareCon = shState->prepareDraw.connect(&BitmapPrivate::prepare, this);
        
        font = &shState->defaultFont();
        pixman_region_init(&tainted);
        
        {
            std::lock_guard<std::mutex> lk(g_arcLiveMx);
            g_arcLiveBitmaps.insert(this);
        }
    }
    
    ~BitmapPrivate()
    {
        {
            std::lock_guard<std::mutex> lk(g_arcLiveMx);
            g_arcLiveBitmaps.erase(this);
        }
        prepareCon.disconnect();
        arcKeepRemove(this);
        if (surface)
        {
            SDL_FreeSurface(surface);
            surface = 0;
        }
        SDL_FreeFormat(format);
        pixman_region_fini(&tainted);
    }
    
    /* Whole-picture copy. May be called while another blit or shader is set up,
     * so everything touched is put back */
    static void twinBlit(const TEXFBO &src, const TEXFBO &dst, bool linear)
    {
        static Quad *quad = 0;
        GLint fbo = 0, read = 0, program = 0;

        ::gl.GetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
        glState.scissorTest.pushSet(false);

        if (::gl.BlitFramebuffer)
        {
            ::gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
            ::gl.BindFramebuffer(GL_READ_FRAMEBUFFER, src.fbo.gl);
            ::gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, dst.fbo.gl);
            ::gl.BlitFramebuffer(0, 0, src.width, src.height, 0, 0, dst.width, dst.height,
                                 GL_COLOR_BUFFER_BIT, linear ? GL_LINEAR : GL_NEAREST);
            ::gl.BindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint) read);
            ::gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint) fbo);
        }
        else
        {
            if (!quad)
                quad = new Quad;

            ::gl.GetIntegerv(GL_CURRENT_PROGRAM, &program);
            FBO::bind(dst.fbo);
            glState.viewport.pushSet(IntRect(0, 0, dst.width, dst.height));
            glState.blend.pushSet(false);

            SimpleShader &shader = shState->shaders().simple;
            shader.bind();
            shader.applyViewportProj();
            shader.setTranslation(Vec2i());
            shader.setTexSize(Vec2i(src.width, src.height));
            TEX::bind(src.tex);
            if (linear)
                TEX::setSmooth(true);
            quad->setTexPosRect(IntRect(0, 0, src.width, src.height),
                                IntRect(0, 0, dst.width, dst.height));
            quad->draw();
            if (linear)
                TEX::setSmooth(false);

            glState.blend.pop();
            glState.viewport.pop();
            FBO::bind(FBO::ID((GLuint) fbo));
            shader.applyViewportProj();
            ::gl.UseProgram((GLuint) program);
        }

        glState.scissorTest.pop();
    }

    bool twinLive() const
    {
        return twin.tex != TEX::ID(0) && !animation.enabled;
    }

    /* Bring the 3D drawn into the copy back before this picture is used */
    void pullTwin()
    {
        if (!twinNew)
            return;
        twinNew = false;
        if (twinLive())
            twinBlit(twin, gl, true);
    }

    void fillTwin()
    {
        if (!twinOld)
            return;
        twinOld = false;
        if (twinLive())
            twinBlit(gl, twin, false);
    }

    void dropTwin()
    {
        if (twin.tex != TEX::ID(0))
            TEXFBO::fini(twin);
        twin = TEXFBO();
        twinNew = twinOld = false;
    }

    TEXFBO &shown()
    {
        return (twinLive() && !twinOld) ? twin :
               animation.enabled ? animation.currentFrame() : gl;
    }

    /* ARC: upload the pixels written by batched setPixel calls */
    void flushPending(bool pull = true)
    {
        if (pull)
            pullTwin();
        spStreak = 0;
        
        if (!pendDirty)
            return;
        
        pendDirty = false;
        
        if (!surface || animation.enabled)
            return;
        
        int w = pendX2 - pendX1;
        int h = pendY2 - pendY1;
        
        if (w <= 0 || h <= 0)
            return;
        
        const uint8_t *base = (const uint8_t *) surface->pixels;
        
        TEX::bind(gl.tex);
        
        if (w == surface->w)
        {
            /* full rows are contiguous in the surface */
            TEX::uploadSubImage(0, pendY1, w, h,
                                base + (size_t) pendY1 * surface->pitch, GL_RGBA);
        }
        else
        {
            std::vector<uint8_t> tmp((size_t) w * h * 4);
            
            for (int row = 0; row < h; ++row)
                memcpy(&tmp[(size_t) row * w * 4],
                       base + (size_t) (pendY1 + row) * surface->pitch + (size_t) pendX1 * 4,
                       (size_t) w * 4);
            
            TEX::uploadSubImage(pendX1, pendY1, w, h, tmp.data(), GL_RGBA);
        }
    }
    
    TEXFBO &getGLTypes() {
        flushPending();
        return (animation.enabled) ? animation.currentFrame() : gl;
    }
    
    void prepare()
    {
        fillTwin();

        if (!animation.enabled || !animation.playing) return;
        
        animation.updateTimer();
    }
    
    void allocSurface()
    {
        surface = SDL_CreateRGBSurface(0, gl.width, gl.height, format->BitsPerPixel,
                                       format->Rmask, format->Gmask,
                                       format->Bmask, format->Amask);
    }
    
    void clearTaintedArea()
    {
        pixman_region_fini(&tainted);
        pixman_region_init(&tainted);
    }
    
    void addTaintedArea(const IntRect &rect)
    {
        IntRect norm = normalizedRect(rect);
        pixman_region_union_rect
        (&tainted, &tainted, norm.x, norm.y, norm.w, norm.h);
    }
    
    void substractTaintedArea(const IntRect &rect)
    {
        if (!touchesTaintedArea(rect))
            return;
        
        pixman_region16_t m_reg;
        pixman_region_init_rect(&m_reg, rect.x, rect.y, rect.w, rect.h);
        
        pixman_region_subtract(&tainted, &m_reg, &tainted);
        
        pixman_region_fini(&m_reg);
    }
    
    bool touchesTaintedArea(const IntRect &rect)
    {
        pixman_box16_t box;
        box.x1 = rect.x;
        box.y1 = rect.y;
        box.x2 = rect.x + rect.w;
        box.y2 = rect.y + rect.h;
        
        pixman_region_overlap_t result =
        pixman_region_contains_rectangle(&tainted, &box);
        
        return result != PIXMAN_REGION_OUT;
    }
    
    void bindTexture(ShaderBase &shader)
    {
        flushPending(false);
        
        if (animation.enabled) {
            TEXFBO cframe = animation.currentFrame();
            TEX::bind(cframe.tex);
            shader.setTexSize(Vec2i(cframe.width, cframe.height));
            return;
        }
        TEX::bind(shown().tex);
        shader.setTexSize(Vec2i(gl.width * lscale, gl.height * lscale));
    }
    
    void bindFBO()
    {
        flushPending();
        FBO::bind((animation.enabled) ? animation.currentFrame().fbo : gl.fbo);
    }
    
    void pushSetViewport(ShaderBase &shader) const
    {
        glState.viewport.pushSet(IntRect(0, 0, gl.width, gl.height));
        shader.applyViewportProj();
    }
    
    void popViewport() const
    {
        glState.viewport.pop();
    }
    
    void blitQuad(Quad &quad)
    {
        glState.blend.pushSet(false);
        quad.draw();
        glState.blend.pop();
    }
    
    void fillRect(const IntRect &rect,
                  const Vec4 &color)
    {
        bindFBO();
        
        glState.scissorTest.pushSet(true);
        glState.scissorBox.pushSet(normalizedRect(rect));
        glState.scissorBox.refresh();
        glState.clearColor.pushSet(color);
        
        FBO::clear();
        
        glState.clearColor.pop();
        glState.scissorBox.pop();
        glState.scissorTest.pop();
    }
    
    static void ensureFormat(SDL_Surface *&surf, Uint32 format)
    {
        if (surf->format->format == format)
            return;
        
        SDL_Surface *surfConv = SDL_ConvertSurfaceFormat(surf, format, 0);
        SDL_FreeSurface(surf);
        surf = surfConv;
    }
    
    void onModified(bool freeSurface = true)
    {
        if (freeSurface)
            flushPending(false);   /* safety net: never lose batched pixels */
        
        if (twin.tex != TEX::ID(0) && !twinNew)
            twinOld = true;
        
        if (surface && freeSurface)
        {
            arcKeepRemove(this);
            SDL_FreeSurface(surface);
            surface = 0;
        }

        modCount++;
        self->modified();
    }
};

/* ARC: decoded pictures kept in RAM, most recently used first */
namespace
{
    std::list<BitmapPrivate *> arcKeepList;
    size_t arcKeepBytes = 0;
    const size_t ARC_KEEP_MAX_BYTES = 64u * 1024u * 1024u;

    size_t arcSurfBytes(SDL_Surface *s)
    {
        return s ? (size_t) s->pitch * (size_t) s->h : 0;
    }
}

static void arcKeepRemove(BitmapPrivate *p)
{
    if (!p->kept)
        return;

    p->kept = false;
    arcKeepList.erase(p->keepIt);
    size_t b = arcSurfBytes(p->surface);
    arcKeepBytes = arcKeepBytes > b ? arcKeepBytes - b : 0;
}

/* p->surface is set: count it and drop the least recently kept pictures over the cap */
static void arcKeepRegister(BitmapPrivate *p)
{
    if (!p->surface || p->kept)
        return;

    size_t b = arcSurfBytes(p->surface);
    if (b > ARC_KEEP_MAX_BYTES)
        return;

    arcKeepList.push_front(p);
    p->keepIt = arcKeepList.begin();
    p->kept = true;
    arcKeepBytes += b;

    while (arcKeepBytes > ARC_KEEP_MAX_BYTES && !arcKeepList.empty())
    {
        BitmapPrivate *old = arcKeepList.back();
        if (old == p)
            break;
        arcKeepRemove(old);
        if (old->surface)
        {
            old->flushPending();
            SDL_FreeSurface(old->surface);
            old->surface = 0;
        }
    }
}

/* ARC: shrink an ABGR8888 surface by an integer factor with an alpha-weighted
 * (premultiplied) box filter, so transparent pixels (RGB 0) do not darken edges.
 * Pure CPU work, safe on the preload worker thread. */
/* ARC: lossy WebP leaves colour noise under fully transparent pixels; clear them to 0 like the PNG sheets */
static void arcClearTransparent(SDL_Surface *s, const char *ext)
{
    if (!s || !ext || SDL_strcasecmp(ext, "webp") != 0) return;
    if (s->format->BytesPerPixel != 4 || !s->format->Amask) return;
    const Uint32 am = s->format->Amask;
    if (SDL_MUSTLOCK(s) && SDL_LockSurface(s) != 0) return;
    for (int y = 0; y < s->h; ++y) {
        Uint32 *row = (Uint32 *)((Uint8 *)s->pixels + (size_t)y * s->pitch);
        for (int x = 0; x < s->w; ++x)
            if (!(row[x] & am)) row[x] = 0;
    }
    if (SDL_MUSTLOCK(s)) SDL_UnlockSurface(s);
}

static SDL_Surface *arcDownscaleSurface(SDL_Surface *src, int div)
{
    if (!src || div <= 1 || src->format->BytesPerPixel != 4)
        return 0;

    int w = src->w, h = src->h;
    int dw = (w + div - 1) / div, dh = (h + div - 1) / div;

    SDL_Surface *dst = SDL_CreateRGBSurface(0, dw, dh, 32,
                                            src->format->Rmask, src->format->Gmask,
                                            src->format->Bmask, src->format->Amask);
    if (!dst)
        return 0;

    int ai = src->format->Ashift / 8;
    int ci[3];
    int nc = 0;
    for (int i = 0; i < 4; ++i)
        if (i != ai)
            ci[nc++] = i;

    const uint8_t *sp = (const uint8_t *) src->pixels;
    uint8_t *dp = (uint8_t *) dst->pixels;

    for (int dy = 0; dy < dh; ++dy)
    {
        int y0 = dy * div;
        int y1 = std::min(y0 + div, h);
        uint8_t *drow = dp + (size_t) dy * dst->pitch;

        for (int dx = 0; dx < dw; ++dx)
        {
            int x0 = dx * div;
            int x1 = std::min(x0 + div, w);
            uint32_t sa = 0, sc0 = 0, sc1 = 0, sc2 = 0;
            uint32_t n = 0;

            for (int y = y0; y < y1; ++y)
            {
                const uint8_t *px = sp + (size_t) y * src->pitch + (size_t) x0 * 4;
                for (int x = x0; x < x1; ++x, px += 4)
                {
                    uint32_t a = px[ai];
                    sa += a;
                    sc0 += px[ci[0]] * a;
                    sc1 += px[ci[1]] * a;
                    sc2 += px[ci[2]] * a;
                    ++n;
                }
            }

            uint8_t *out = drow + (size_t) dx * 4;
            out[ai] = (uint8_t) ((sa + n / 2) / n);
            out[ci[0]] = sa ? (uint8_t) ((sc0 + sa / 2) / sa) : 0;
            out[ci[1]] = sa ? (uint8_t) ((sc1 + sa / 2) / sa) : 0;
            out[ci[2]] = sa ? (uint8_t) ((sc2 + sa / 2) / sa) : 0;
        }
    }

    return dst;
}

/* ARC: logical-size (nearest) copy of a scaled bitmap's small surface */
static void arcUpscaleRaw(SDL_Surface *small, int div, int w, int h, void *output)
{
    uint8_t *out = (uint8_t *) output;
    const uint8_t *sp = (const uint8_t *) small->pixels;

    for (int y = 0; y < h; ++y)
    {
        const uint8_t *srow = sp + (size_t) std::min(y / div, small->h - 1) * small->pitch;
        uint8_t *orow = out + (size_t) y * w * 4;
        for (int x = 0; x < w; ++x)
            memcpy(orow + (size_t) x * 4, srow + (size_t) std::min(x / div, small->w - 1) * 4, 4);
    }
}

/* ARC: counters shown in the _log/engine_gfx.txt summary lines */
uint32_t arcImgCount = 0;
uint64_t arcImgTicks = 0;

/* ARC: image-load timing (file read vs decode) -> _log/engine_img.txt */
static size_t (*arcOrigRead)(SDL_RWops *, void *, size_t, size_t) = 0;
static Uint64 arcReadTicks = 0;
static size_t arcReadBytes = 0, arcReadCalls = 0;

static size_t arcTimedRead(SDL_RWops *ctx, void *ptr, size_t size, size_t maxnum)
{
    Uint64 a = SDL_GetPerformanceCounter();
    size_t r = arcOrigRead(ctx, ptr, size, maxnum);
    arcReadTicks += SDL_GetPerformanceCounter() - a;
    ++arcReadCalls;
    arcReadBytes += r * size;
    return r;
}

static double arcMs(Uint64 ticks)
{
    return (double)ticks * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

struct BitmapOpenHandler : FileSystem::OpenHandler
{
    // Non-GIF
    SDL_Surface *surface;
    
    // GIF
    std::string error;
    gif_animation *gif;
    unsigned char *gif_data;
    size_t gif_data_size;
    
    // ARC timing
    double readMs, decodeMs;
    size_t readBytes, readCalls;
    
    BitmapOpenHandler()
    : surface(0), gif(0), gif_data(0), gif_data_size(0),
      readMs(0), decodeMs(0), readBytes(0), readCalls(0)
    {}
    
    bool tryRead(SDL_RWops &ops, const char *ext)
    {
        if (IMG_isGIF(&ops)) {
            // Use libnsgif to initialise the gif data
            gif = new gif_animation;
            
            gif_bitmap_callback_vt gif_bitmap_callbacks = {
                gif_bitmap_create,
                gif_bitmap_destroy,
                gif_bitmap_get_buffer,
                gif_bitmap_set_opaque,
                gif_bitmap_test_opaque,
                gif_bitmap_modified
            };
            
            gif_create(gif, &gif_bitmap_callbacks);
            
            gif_data_size = ops.size(&ops);
            
            gif_data = new unsigned char[gif_data_size];
            ops.seek(&ops, 0, RW_SEEK_SET);
            ops.read(&ops, gif_data, gif_data_size, 1);
            
            int status;
            do {
                status = gif_initialise(gif, gif_data_size, gif_data);
                if (status != GIF_OK && status != GIF_WORKING) {
                    gif_finalise(gif);
                    delete gif;
                    delete gif_data;
                    error = "Failed to initialize GIF (Error " + std::to_string(status) + ")";
                    return false;
                }
            } while (status != GIF_OK);
            
            // Decode the first frame
            status = gif_decode_frame(gif, 0);
            if (status != GIF_OK && status != GIF_WORKING) {
                error = "Failed to decode first GIF frame. (Error " + std::to_string(status) + ")";
                gif_finalise(gif);
                delete gif;
                delete gif_data;
                return false;
            }
        } else {
            arcOrigRead = ops.read;
            arcReadTicks = 0; arcReadBytes = 0; arcReadCalls = 0;
            ops.read = arcTimedRead;
            Uint64 t0 = SDL_GetPerformanceCounter();
            surface = IMG_LoadTyped_RW(&ops, 1, ext);
            arcClearTransparent(surface, ext);
            Uint64 total = SDL_GetPerformanceCounter() - t0;
            readMs = arcMs(arcReadTicks);
            decodeMs = arcMs(total) - readMs;
            readBytes = arcReadBytes;
            readCalls = arcReadCalls;
        }
        return (surface || gif);
    }
};


/* ARC: background image decoding. Bitmap.preload(path) queues a file; a worker
 * thread reads and decodes it (PNG inflate is the slow part, 60-250 ms for the
 * big effect sheets on the phone) and Bitmap.new(path) then only has to upload
 * the finished pixels. The worker never touches OpenGL. To keep memory bounded
 * it stops decoding while PRE_MAX_DONE finished images are waiting to be taken. */
namespace
{
    enum ArcPreStage { PRE_QUEUED, PRE_WORKING, PRE_DONE };

    /* tex/rows: a finished picture uploaded ahead to a texture, rows uploaded so far (game thread only) */
    struct ArcPreItem
    {
        ArcPreStage stage;
        SDL_Surface *surf;
        TEXFBO tex;
        int rows;
        ArcPreItem() : stage(PRE_QUEUED), surf(0), rows(0) {}
    };

    const size_t PRE_MAX_DONE = 128;
    const size_t PRE_MAX_BYTES = 1024u * 1024u * 1024u;

    /* upload ahead: at most this many bytes of uploaded-but-not-taken textures, this many ms per frame */
    size_t arcUpMaxBytes = 64u * 1024u * 1024u;
    double arcUpBudgetMs = 1.0;
    const size_t ARC_UP_STRIP = 256u * 1024u;
    const size_t ARC_UP_BUSY_ALLOC = 4u * 1024u * 1024u;

    /* queue key: "<file>" or "<file>\x01<scale>" for a picture wanted at 1/scale */
    std::string arcPreKey(const char *filename, int lscale)
    {
        std::string key(filename);
        if (lscale > 1)
        {
            key += '\x01';
            key += std::to_string(lscale);
        }
        return key;
    }

    struct ArcPreState
    {
        std::mutex lock;
        std::condition_variable cond;
        std::deque<std::string> queue;
        std::map<std::string, ArcPreItem> items;
        std::deque<std::string> doneOrder;
        size_t doneCount;
        size_t doneBytes;
        size_t upBytes;
        bool quit;
        std::thread worker;

        ArcPreState() : doneCount(0), doneBytes(0), upBytes(0), quit(false) {}
    };

    /* upload-ahead statistics since the last preload_clear */
    struct ArcUpStats
    {
        int pictures, taken, partial;
        double mb, ms, frameMax, idleMs;
        ArcUpStats() : pictures(0), taken(0), partial(0), mb(0), ms(0), frameMax(0), idleMs(0) {}
    };
    ArcUpStats arcUp;

    /* game thread: free a table item (decoded pixels and an uploaded-ahead texture) */
    void arcPreFreeItem(ArcPreState *st, ArcPreItem &e)
    {
        if (e.tex.tex.gl)
        {
            if (e.surf)
                st->upBytes -= (size_t)e.surf->w * (size_t)e.surf->h * 4;
            shState->texPool().release(e.tex);
            e.tex = TEXFBO();
        }
        if (e.surf)
            SDL_FreeSurface(e.surf);
        e.surf = 0;
    }

    ArcPreState *arcPre = 0;

    char arcPreMiss[96] = "";

    struct ArcPreHandler : FileSystem::OpenHandler
    {
        SDL_Surface *surface;
        bool isGif;

        ArcPreHandler() : surface(0), isGif(false) {}

        bool tryRead(SDL_RWops &ops, const char *ext)
        {
            isGif = IMG_isGIF(&ops) != 0;
            surface = IMG_LoadTyped_RW(&ops, 1, ext);
            arcClearTransparent(surface, ext);
            return surface != 0;
        }
    };

    void arcPreWorkerMain(ArcPreState *st)
    {
        for (;;)
        {
            std::string name;

            {
                std::unique_lock<std::mutex> lk(st->lock);
                st->cond.wait(lk, [st] {
                    return st->quit ||
                           (!st->queue.empty() &&
                            st->doneCount < PRE_MAX_DONE &&
                            st->doneBytes < PRE_MAX_BYTES);
                });

                if (st->quit)
                    return;

                name = st->queue.front();
                st->queue.pop_front();

                std::map<std::string, ArcPreItem>::iterator it = st->items.find(name);
                if (it == st->items.end() || it->second.stage != PRE_QUEUED)
                    continue;
                it->second.stage = PRE_WORKING;
            }

            SDL_Surface *surf = 0;
            std::string file = name;
            int lscale = 1;
            {
                size_t sep = name.find('\x01');
                if (sep != std::string::npos)
                {
                    lscale = atoi(name.c_str() + sep + 1);
                    file = name.substr(0, sep);
                }
            }

            try
            {
                ArcPreHandler h;
                shState->fileSystem().openRead(h, file.c_str());

                if (h.surface && !h.isGif)
                {
                    surf = h.surface;
                    if (surf->format->format != SDL_PIXELFORMAT_ABGR8888)
                    {
                        SDL_Surface *conv = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_ABGR8888, 0);
                        SDL_FreeSurface(surf);
                        surf = conv;
                    }
                    if (surf && lscale > 1)
                    {
                        SDL_Surface *small = arcDownscaleSurface(surf, lscale);
                        if (small)
                        {
                            SDL_FreeSurface(surf);
                            surf = small;
                        }
                    }
                }
                else if (h.surface)
                {
                    SDL_FreeSurface(h.surface);
                }
            }
            catch (...)
            {
                surf = 0;
            }

            {
                std::lock_guard<std::mutex> lk(st->lock);
                std::map<std::string, ArcPreItem>::iterator it = st->items.find(name);

                if (it == st->items.end())
                {
                    if (surf)
                        SDL_FreeSurface(surf);
                }
                else if (!surf)
                {
                    st->items.erase(it);
                }
                else
                {
                    it->second.surf = surf;
                    it->second.stage = PRE_DONE;
                    ++st->doneCount;
                    st->doneBytes += (size_t)surf->pitch * (size_t)surf->h;
                    st->doneOrder.push_back(name);
                }
            }

            st->cond.notify_all();
        }
    }

    /* game thread: returns the decoded surface if the file was preloaded.
     * A file still waiting in the queue is not waited for (the caller loads it itself) */
    SDL_Surface *arcPreTake(const char *filename, int lscale, double *waitedMs, TEXFBO *upTex, int *upRows)
    {
        *waitedMs = -1.0;
        *upTex = TEXFBO();
        *upRows = 0;
        arcPreMiss[0] = 0;

        if (!arcPre)
            return 0;

        ArcPreState *st = arcPre;
        std::string name = arcPreKey(filename, lscale);
        Uint64 t0 = 0;
        bool waited = false;

        std::unique_lock<std::mutex> lk(st->lock);

        for (;;)
        {
            std::map<std::string, ArcPreItem>::iterator it = st->items.find(name);

            if (it == st->items.end())
            {
                snprintf(arcPreMiss, sizeof(arcPreMiss), " [선읽기 표에 없음 완료%zu개 %zuMB 대기%zu]",
                         st->doneCount, st->doneBytes >> 20, st->queue.size());
                return 0;
            }

            if (it->second.stage == PRE_QUEUED)
            {
                snprintf(arcPreMiss, sizeof(arcPreMiss), " [선읽기 못 끝냄 완료%zu개 %zuMB 대기%zu]",
                         st->doneCount, st->doneBytes >> 20, st->queue.size());
                st->items.erase(it);
                for (std::deque<std::string>::iterator q = st->queue.begin(); q != st->queue.end(); ++q)
                {
                    if (*q == name)
                    {
                        st->queue.erase(q);
                        break;
                    }
                }
                return 0;
            }

            if (it->second.stage == PRE_DONE)
            {
                SDL_Surface *surf = it->second.surf;
                st->doneBytes -= (size_t)surf->pitch * (size_t)surf->h;
                --st->doneCount;
                if (it->second.tex.tex.gl)
                {
                    *upTex = it->second.tex;
                    *upRows = it->second.rows;
                    st->upBytes -= (size_t)surf->w * (size_t)surf->h * 4;
                    ++arcUp.taken;
                    if (it->second.rows < surf->h)
                        ++arcUp.partial;
                }
                st->items.erase(it);
                lk.unlock();
                st->cond.notify_all();
                *waitedMs = waited ? arcMs(SDL_GetPerformanceCounter() - t0) : 0.0;
                return surf;
            }

            if (!waited)
            {
                waited = true;
                t0 = SDL_GetPerformanceCounter();
            }
            st->cond.wait(lk);
        }
    }
}

/* ARC: the game says this picture's pixels will not be read (an effect sheet that is only drawn):
 * drop the RAM copy of the decoded file. raw_data/get_pixel still work (they read back from the texture) */
void Bitmap::releasePixels()
{
    guardDisposed();

    if (p->megaSurface || p->animation.enabled || !p->surface)
        return;

    p->flushPending();
    arcKeepRemove(p);
    SDL_FreeSurface(p->surface);
    p->surface = 0;
}

/* ARC: RAM held by the engine outside textures: kept decoded pixels, finished preload pictures */
void arcMemStats(unsigned long long *keptBytes, unsigned long long *preDoneBytes, int *preDone, int *preQueued)
{
    *keptBytes = (unsigned long long) arcKeepBytes;
    *preDoneBytes = 0;
    *preDone = 0;
    *preQueued = 0;
    if (!arcPre)
        return;
    std::lock_guard<std::mutex> lk(arcPre->lock);
    *preDoneBytes = (unsigned long long) arcPre->doneBytes;
    *preDone = (int) arcPre->doneCount;
    *preQueued = (int) arcPre->queue.size();
}

void Bitmap::preloadLimits(int *maxDone, unsigned long long *maxBytes)
{
    if (maxDone)
        *maxDone = (int) PRE_MAX_DONE;
    if (maxBytes)
        *maxBytes = (unsigned long long) PRE_MAX_BYTES;
}

void Bitmap::preload(const char *filename, int lscale)
{
    if (!filename || !*filename)
        return;

    if (!arcPre)
        arcPre = new ArcPreState();

    ArcPreState *st = arcPre;
    std::string key = arcPreKey(filename, lscale < 1 ? 1 : lscale);

    {
        std::lock_guard<std::mutex> lk(st->lock);

        if (st->quit || st->items.count(key))
            return;

        st->items[key] = ArcPreItem();
        st->queue.push_back(key);

        if (!st->worker.joinable())
            st->worker = std::thread(arcPreWorkerMain, st);
    }

    st->cond.notify_all();
}

void Bitmap::preloadClear()
{
    if (!arcPre)
        return;

    ArcPreState *st = arcPre;

    {
        std::lock_guard<std::mutex> lk(st->lock);

        st->queue.clear();

        for (std::map<std::string, ArcPreItem>::iterator it = st->items.begin(); it != st->items.end();)
        {
            arcPreFreeItem(st, it->second);
            it = st->items.erase(it);
        }

        st->doneCount = 0;
        st->doneBytes = 0;
        st->upBytes = 0;
        st->doneOrder.clear();
    }

    st->cond.notify_all();

    if (arcUp.pictures > 0)
    {
        FILE *lf = fopen("_log/engine_img.txt", "a");
        if (lf)
        {
            char clk[16];
            fprintf(lf, "[%s 엔진 %.1f초] 미리 올림 %d장 %.1fMB 합 %.1fms(쉬는 시간 %.1fms) 한 프레임 최대 %.1fms | 받아 감 %d장(덜 올라간 채 %d장)\n",
                    arcClockStr(clk), SDL_GetTicks() / 1000.0, arcUp.pictures, arcUp.mb, arcUp.ms, arcUp.idleMs, arcUp.frameMax,
                    arcUp.taken, arcUp.partial);
            fclose(lf);
        }
    }
    arcUp = ArcUpStats();
}

/* ARC: drop one picture from the preload table (queued, being decoded or finished) and keep the rest.
 * preloadClear() frees every finished picture, so evicting a few that way makes the worker decode the kept ones again */
void Bitmap::preloadDrop(const char *filename, int lscale)
{
    if (!arcPre || !filename || !*filename)
        return;

    ArcPreState *st = arcPre;
    std::string key = arcPreKey(filename, lscale < 1 ? 1 : lscale);

    {
        std::lock_guard<std::mutex> lk(st->lock);
        std::map<std::string, ArcPreItem>::iterator it = st->items.find(key);

        if (it == st->items.end())
            return;

        if (it->second.stage == PRE_DONE)
        {
            SDL_Surface *surf = it->second.surf;
            st->doneBytes -= (size_t)surf->pitch * (size_t)surf->h;
            --st->doneCount;
            arcPreFreeItem(st, it->second);
        }
        else if (it->second.stage == PRE_QUEUED)
        {
            for (std::deque<std::string>::iterator q = st->queue.begin(); q != st->queue.end(); ++q)
            {
                if (*q == key)
                {
                    st->queue.erase(q);
                    break;
                }
            }
        }

        /* PRE_WORKING: the worker frees the result when it finds the item gone */
        st->items.erase(it);
    }

    st->cond.notify_all();
}

/* ARC: game thread: upload finished pictures to textures ahead of use, in the order they finished,
 * a strip at a time, for at most budgetMs. Called with a small fixed budget from Graphics.update and with the
 * frame's spare time (what the frame limiter would otherwise sleep) right before the swap.
 * A picture that does not fit under arcUpMaxBytes yet is skipped, not waited for. Bitmap.new then only takes the texture */
static bool arcPreUploadOne(ArcPreState *st, ArcPreItem &e, Uint64 t0, double budgetMs)
{
    SDL_Surface *s = e.surf;
    TEX::bind(e.tex.tex);
    int strip = (int)(ARC_UP_STRIP / ((size_t)s->w * 4));
    if (strip < 1)
        strip = 1;

    while (e.rows < s->h)
    {
        int n = std::min(strip, s->h - e.rows);
        TEX::uploadSubImage(0, e.rows, s->w, n, (const Uint8 *)s->pixels + (size_t)e.rows * s->pitch, GL_RGBA);
        e.rows += n;
        if (arcMs(SDL_GetPerformanceCounter() - t0) >= budgetMs)
            break;
    }
    (void)st;
    return e.rows >= s->h;
}

void Bitmap::preloadPump(double budgetMs, bool idle)
{
    if (budgetMs < 0.0)
        budgetMs = arcUpBudgetMs;
    if (!arcPre || budgetMs <= 0.0 || arcUpBudgetMs <= 0.0)
        return;

    ArcPreState *st = arcPre;
    Uint64 t0 = SDL_GetPerformanceCounter();
    bool did = false;
    std::lock_guard<std::mutex> lk(st->lock);

    for (size_t i = 0; i < st->doneOrder.size();)
    {
        if (arcMs(SDL_GetPerformanceCounter() - t0) >= budgetMs)
            break;

        std::map<std::string, ArcPreItem>::iterator it = st->items.find(st->doneOrder[i]);
        if (it == st->items.end() || it->second.stage != PRE_DONE || !it->second.surf)
        {
            st->doneOrder.erase(st->doneOrder.begin() + i);
            continue;
        }

        ArcPreItem &e = it->second;
        SDL_Surface *s = e.surf;

        if (!e.tex.tex.gl)
        {
            size_t bytes = (size_t)s->w * (size_t)s->h * 4;
            if (s->w > glState.caps.maxTexSize || s->h > glState.caps.maxTexSize ||
                s->pitch != s->w * 4 || bytes > arcUpMaxBytes)
            {
                st->doneOrder.erase(st->doneOrder.begin() + i);
                continue;
            }
            /* a new big texture (allocation is one blocking step) only in spare time, never in a busy frame */
            if (st->upBytes + bytes > arcUpMaxBytes || (!idle && bytes > ARC_UP_BUSY_ALLOC))
            {
                ++i;
                continue;
            }
            try
            {
                e.tex = shState->texPool().request(s->w, s->h);
            }
            catch (const Exception &)
            {
                e.tex = TEXFBO();
                st->doneOrder.erase(st->doneOrder.begin() + i);
                continue;
            }
            e.rows = 0;
            st->upBytes += bytes;
        }

        did = true;
        if (arcPreUploadOne(st, e, t0, budgetMs))
        {
            ++arcUp.pictures;
            arcUp.mb += (double)s->w * s->h * 4 / 1048576.0;
            st->doneOrder.erase(st->doneOrder.begin() + i);
            continue;
        }
        break;
    }

    if (did)
    {
        double ms = arcMs(SDL_GetPerformanceCounter() - t0);
        arcUp.ms += ms;
        if (idle)
            arcUp.idleMs += ms;
        if (ms > arcUp.frameMax)
            arcUp.frameMax = ms;
    }
}

void Bitmap::preloadUploadSettings(double budgetMs, long long maxBytes)
{
    if (budgetMs >= 0.0)
        arcUpBudgetMs = budgetMs;
    if (maxBytes >= 0)
        arcUpMaxBytes = (size_t)maxBytes;
}

void Bitmap::preloadUploadInfo(double *budgetMs, unsigned long long *maxBytes, unsigned long long *usedBytes)
{
    *budgetMs = arcUpBudgetMs;
    *maxBytes = (unsigned long long)arcUpMaxBytes;
    *usedBytes = 0;
    if (arcPre)
    {
        std::lock_guard<std::mutex> lk(arcPre->lock);
        *usedBytes = (unsigned long long)arcPre->upBytes;
    }
}

void Bitmap::preloadShutdown()
{
    if (!arcPre)
        return;

    ArcPreState *st = arcPre;

    {
        std::lock_guard<std::mutex> lk(st->lock);
        st->quit = true;
    }

    st->cond.notify_all();

    if (st->worker.joinable())
        st->worker.join();

    for (std::map<std::string, ArcPreItem>::iterator it = st->items.begin(); it != st->items.end(); ++it)
        if (it->second.surf)
            SDL_FreeSurface(it->second.surf);

    st->items.clear();
    arcPre = 0;
    delete st;
}

/* ARC: small memory of decoded pictures. Loading the same file again after the game
 * dropped its Bitmap (scene changes, cache clears) skips the file read and the PNG
 * inflate. Entries hold final ABGR8888 pixels (already scaled); the total is capped and
 * the least recently used entry goes first. A hit hands out a private copy. */
namespace
{
    struct ArcDecEntry
    {
        std::string key;
        SDL_Surface *surf;
        int lscale;
    };

    std::list<ArcDecEntry> arcDec;
    size_t arcDecBytes = 0;
    std::mutex arcDecMx;

    const size_t DEC_MAX_BYTES = 32u * 1024u * 1024u;
    const size_t DEC_MAX_ONE = 6u * 1024u * 1024u;

    std::string arcDecKey(const char *filename, int lscale)
    {
        std::string key(filename);
        key += '\x02';
        key += std::to_string(lscale);
        return key;
    }

    SDL_Surface *arcCopySurface(SDL_Surface *src)
    {
        if (!src || src->format->BytesPerPixel != 4)
            return 0;

        SDL_Surface *dst = SDL_CreateRGBSurface(0, src->w, src->h, 32,
                                                src->format->Rmask, src->format->Gmask,
                                                src->format->Bmask, src->format->Amask);
        if (!dst)
            return 0;

        const uint8_t *sp = (const uint8_t *) src->pixels;
        uint8_t *dp = (uint8_t *) dst->pixels;
        size_t row = (size_t) src->w * 4;

        for (int y = 0; y < src->h; ++y)
            memcpy(dp + (size_t) y * dst->pitch, sp + (size_t) y * src->pitch, row);

        return dst;
    }

    SDL_Surface *arcDecGet(const char *filename, int lscale, int *effLscale)
    {
        std::lock_guard<std::mutex> lk(arcDecMx);

        if (arcDec.empty())
            return 0;

        std::string key = arcDecKey(filename, lscale);

        for (std::list<ArcDecEntry>::iterator it = arcDec.begin(); it != arcDec.end(); ++it)
        {
            if (it->key != key)
                continue;

            SDL_Surface *copy = arcCopySurface(it->surf);

            if (!copy)
                return 0;

            *effLscale = it->lscale;
            arcDec.splice(arcDec.begin(), arcDec, it);
            return copy;
        }

        return 0;
    }

    void arcDecPut(const char *filename, int lscale, SDL_Surface *surf, int effLscale)
    {
        if (!surf || surf->format->BytesPerPixel != 4)
            return;

        size_t bytes = (size_t) surf->pitch * (size_t) surf->h;

        if (bytes > DEC_MAX_ONE)
            return;

        std::string key = arcDecKey(filename, lscale);
        std::lock_guard<std::mutex> lk(arcDecMx);

        for (std::list<ArcDecEntry>::iterator it = arcDec.begin(); it != arcDec.end(); ++it)
        {
            if (it->key == key)
            {
                arcDec.splice(arcDec.begin(), arcDec, it);
                return;
            }
        }

        SDL_Surface *copy = arcCopySurface(surf);

        if (!copy)
            return;

        ArcDecEntry e;
        e.key = key;
        e.surf = copy;
        e.lscale = effLscale;
        arcDec.push_front(e);
        arcDecBytes += bytes;

        while (arcDecBytes > DEC_MAX_BYTES && !arcDec.empty())
        {
            ArcDecEntry &last = arcDec.back();
            arcDecBytes -= (size_t) last.surf->pitch * (size_t) last.surf->h;
            SDL_FreeSurface(last.surf);
            arcDec.pop_back();
        }
    }

    void arcDecClear()
    {
        std::lock_guard<std::mutex> lk(arcDecMx);

        for (std::list<ArcDecEntry>::iterator it = arcDec.begin(); it != arcDec.end(); ++it)
            SDL_FreeSurface(it->surf);

        arcDec.clear();
        arcDecBytes = 0;
    }
}

/* ARC: low memory (game thread only): drop the spare RAM copies. Textures in use are untouched */
void arcLowMemFreePictures(unsigned long long *preBytes, int *preDone, int *preQueued,
                           unsigned long long *keptBytes, int *keptCount,
                           unsigned long long *decBytes, int *decCount)
{
    *preBytes = 0;
    *preDone = 0;
    *preQueued = 0;

    if (arcPre)
    {
        ArcPreState *st = arcPre;

        {
            std::lock_guard<std::mutex> lk(st->lock);

            *preBytes = (unsigned long long) st->doneBytes;
            *preDone = (int) st->doneCount;
            *preQueued = (int) st->queue.size();
            st->queue.clear();

            for (std::map<std::string, ArcPreItem>::iterator it = st->items.begin(); it != st->items.end();)
            {
                arcPreFreeItem(st, it->second);
                it = st->items.erase(it);
            }

            st->doneCount = 0;
            st->doneBytes = 0;
            st->upBytes = 0;
            st->doneOrder.clear();
        }

        st->cond.notify_all();
    }

    *keptBytes = (unsigned long long) arcKeepBytes;
    *keptCount = (int) arcKeepList.size();

    while (!arcKeepList.empty())
    {
        BitmapPrivate *old = arcKeepList.back();
        arcKeepRemove(old);
        if (old->surface)
        {
            old->flushPending();
            SDL_FreeSurface(old->surface);
            old->surface = 0;
        }
    }

    {
        std::lock_guard<std::mutex> lk(arcDecMx);
        *decBytes = (unsigned long long) arcDecBytes;
        *decCount = (int) arcDec.size();
    }

    arcDecClear();
}

Bitmap::Bitmap(const char *filename, int lscale)
{
    Uint64 arcT0 = SDL_GetPerformanceCounter();
    BitmapOpenHandler handler;
    double arcPreWaitMs = -1.0;
    if (lscale < 1)
        lscale = 1;
    const int arcReqLscale = lscale;
    TEXFBO arcUpTex;
    int arcUpRows = 0;
    handler.surface = arcPreTake(filename, lscale, &arcPreWaitMs, &arcUpTex, &arcUpRows);
    bool arcPreScaled = handler.surface != 0;   /* a preloaded picture is already at 1/lscale */
    bool arcFromCache = false;
    if (!handler.surface)
    {
        int cachedLscale = 1;
        handler.surface = arcDecGet(filename, lscale, &cachedLscale);
        if (handler.surface)
        {
            arcFromCache = true;
            arcPreScaled = true;
            lscale = cachedLscale;
        }
    }
    if (!handler.surface)
        shState->fileSystem().openRead(handler, filename);
    Uint64 arcT1 = SDL_GetPerformanceCounter();
    
    if (!handler.error.empty()) {
        // Not loaded with SDL, but I want it to be caught with the same exception type
        throw Exception(Exception::SDLError, "Error loading image '%s': %s", filename, handler.error.c_str());
    }
    else if (!handler.gif && !handler.surface) {
        throw Exception(Exception::SDLError, "Error loading image '%s': %s",
                        filename, SDL_GetError());
    }
    
    if (handler.gif) {
        p = new BitmapPrivate(this);
        
        if (handler.gif->width >= (uint32_t)glState.caps.maxTexSize || handler.gif->height > (uint32_t)glState.caps.maxTexSize)
        {
            throw new Exception(Exception::MKXPError, "Animation too large (%ix%i, max %ix%i)",
                                handler.gif->width, handler.gif->height, glState.caps.maxTexSize, glState.caps.maxTexSize);
        }
        
        if (handler.gif->frame_count == 1) {
            TEXFBO texfbo;
            try {
                texfbo = shState->texPool().request(handler.gif->width, handler.gif->height);
            }
            catch (const Exception &e)
            {
                gif_finalise(handler.gif);
                delete handler.gif;
                delete handler.gif_data;
                
                throw e;
            }
            
            TEX::bind(texfbo.tex);
            TEX::uploadImage(handler.gif->width, handler.gif->height, handler.gif->frame_image, GL_RGBA);
            gif_finalise(handler.gif);
            delete handler.gif;
            delete handler.gif_data;
            
            p->gl = texfbo;
            p->addTaintedArea(rect());
            return;
        }
        
        p->animation.enabled = true;
        p->animation.width = handler.gif->width;
        p->animation.height = handler.gif->height;
        
        // Guess framerate based on the first frame's delay
        p->animation.fps = 1 / ((float)handler.gif->frames[handler.gif->decoded_frame].frame_delay / 100);
        if (p->animation.fps < 0) p->animation.fps = shState->graphics().getFrameRate();
        
        // Loop gif (Either it's looping or it's not, at the moment)
        p->animation.loop = handler.gif->loop_count >= 0;
        
        int fcount = handler.gif->frame_count;
        int fcount_partial = handler.gif->frame_count_partial;
        if (fcount > fcount_partial) {
            Debug() << "Non-fatal error reading" << filename << ": Only decoded" << fcount_partial << "out of" << fcount << "frames";
        }
        for (int i = 0; i < fcount_partial; i++) {
            if (i > 0) {
                int status = gif_decode_frame(handler.gif, i);
                if (status != GIF_OK && status != GIF_WORKING) {
                    for (TEXFBO &frame : p->animation.frames)
                        shState->texPool().release(frame);
                    
                    gif_finalise(handler.gif);
                    delete handler.gif;
                    delete handler.gif_data;
                    
                    throw Exception(Exception::MKXPError, "Failed to decode GIF frame %i out of %i (Status %i)",
                                    i + 1, fcount_partial, status);
                }
            }
            
            TEXFBO texfbo;
            try {
                texfbo = shState->texPool().request(p->animation.width, p->animation.height);
            }
            catch (const Exception &e)
            {
                for (TEXFBO &frame : p->animation.frames)
                    shState->texPool().release(frame);
                
                gif_finalise(handler.gif);
                delete handler.gif;
                delete handler.gif_data;
                
                throw e;
            }
            
            TEX::bind(texfbo.tex);
            TEX::uploadImage(p->animation.width, p->animation.height, handler.gif->frame_image, GL_RGBA);
            p->animation.frames.push_back(texfbo);
        }
        
        gif_finalise(handler.gif);
        delete handler.gif;
        delete handler.gif_data;
        p->addTaintedArea(rect());
        return;
    }
    
    SDL_Surface *imgSurf = handler.surface;

    Uint64 arcS0 = SDL_GetPerformanceCounter();
    p->ensureFormat(imgSurf, SDL_PIXELFORMAT_ABGR8888);

    if (lscale > 1 && !arcPreScaled)
    {
        SDL_Surface *small = arcDownscaleSurface(imgSurf, lscale);
        if (small)
        {
            SDL_FreeSurface(imgSurf);
            imgSurf = small;
        }
        else
            lscale = 1;
    }

    Uint64 arcS1 = SDL_GetPerformanceCounter();
    if (!arcFromCache)
        arcDecPut(filename, arcReqLscale, imgSurf, lscale);
    Uint64 arcS2 = SDL_GetPerformanceCounter();
    Uint64 arcS3 = arcS2;
    int arcUpPct = -1;

    if (arcUpTex.tex.gl && (arcUpTex.width != imgSurf->w || arcUpTex.height != imgSurf->h))
    {
        shState->texPool().release(arcUpTex);
        arcUpTex = TEXFBO();
    }

    if (imgSurf->w > glState.caps.maxTexSize || imgSurf->h > glState.caps.maxTexSize)
    {
        /* Mega surface (a scaled picture that is still too large keeps its small size; lscale stays 1) */
        p = new BitmapPrivate(this);
        p->megaSurface = imgSurf;
        SDL_SetSurfaceBlendMode(p->megaSurface, SDL_BLENDMODE_NONE);
    }
    else
    {
        /* Regular surface */
        TEXFBO tex;
        int fromRow = 0;

        if (arcUpTex.tex.gl)
        {
            tex = arcUpTex;
            fromRow = arcUpRows;
            arcUpPct = (int)((long long)arcUpRows * 100 / imgSurf->h);
        }
        else
        {
            try
            {
                tex = shState->texPool().request(imgSurf->w, imgSurf->h);
            }
            catch (const Exception &e)
            {
                SDL_FreeSurface(imgSurf);
                throw e;
            }
        }
        arcS3 = SDL_GetPerformanceCounter();

        p = new BitmapPrivate(this);
        p->gl = tex;
        p->lscale = lscale;

        /* the pool hands out a texture already allocated at this size: fill it instead of reallocating */
        TEX::bind(p->gl.tex);
        if (fromRow < imgSurf->h)
            TEX::uploadSubImage(0, fromRow, p->gl.width, imgSurf->h - fromRow,
                                (const Uint8 *)imgSurf->pixels + (size_t)fromRow * imgSurf->pitch, GL_RGBA);
        if (lscale > 1)
            TEX::setSmooth(true);

        /* keep the decoded pixels (bounded) instead of freeing them */
        p->surface = imgSurf;
        arcKeepRegister(p);
        if (!p->kept)
        {
            SDL_FreeSurface(imgSurf);
            p->surface = 0;
        }
    }
    
    p->addTaintedArea(rect());
    
    {
        /* ARC: count every image loaded from a file, log the slow ones
         * (12 ms or more, at most 400 lines per run) */
        static int arcImgLines = 0;
        Uint64 arcT2 = SDL_GetPerformanceCounter();
        double total = arcMs(arcT2 - arcT0);

        ++arcImgCount;
        arcImgTicks += (arcT2 - arcT0);

        if (total >= 12.0 && arcImgLines < 400)
        {
            FILE *lf = fopen("_log/engine_img.txt", "a");
            if (lf)
            {
                char clk[16];
                ++arcImgLines;
                char upTxt[32] = "";
                if (arcUpPct >= 0)
                    snprintf(upTxt, sizeof(upTxt), " [미리 올림 %d%%]", arcUpPct);
                fprintf(lf, "[%s 엔진 %.1f초] %.0fms 합계 | 파일열기+목록 %.0fms 읽기 %.0fms(%zu바이트 %zu번) 풀기 %.0fms | 올리기·변환 %.0fms(변환 %.1f 그림기억 %.1f 텍스처 %.1f 올리기 %.1f) | %dx%d %s%s%s%s\n",
                        arcClockStr(clk), SDL_GetTicks() / 1000.0,
                        total, arcMs(arcT1 - arcT0) - handler.readMs - handler.decodeMs,
                        handler.readMs, handler.readBytes, handler.readCalls,
                        handler.decodeMs, arcMs(arcT2 - arcT1),
                        arcMs(arcS1 - arcS0), arcMs(arcS2 - arcS1), arcMs(arcS3 - arcS2), arcMs(arcT2 - arcS3),
                        width(), height(), filename, upTxt,
                        arcFromCache ? " [그림기억 적중]" : (arcPreWaitMs < 0.0 ? "" : (arcPreWaitMs < 1.0 ? " [선읽기 적중]" : " [선읽기 기다림]")),
                        arcPreMiss);
                fclose(lf);
            }
        }
    }
}

Bitmap::Bitmap(int width, int height)
{
    if (width <= 0 || height <= 0)
        throw Exception(Exception::RGSSError, "failed to create bitmap");
    
    TEXFBO tex = shState->texPool().request(width, height);
    
    p = new BitmapPrivate(this);
    p->gl = tex;
    
    clear();
}

Bitmap::Bitmap(void *pixeldata, int width, int height)
{
    SDL_Surface *surface = SDL_CreateRGBSurface(0, width, height, p->format->BitsPerPixel,
                                                p->format->Rmask,
                                                p->format->Gmask,
                                                p->format->Bmask,
                                                p->format->Amask);
    
    if (!surface)
        throw Exception(Exception::SDLError, "Error creating Bitmap: %s",
                        SDL_GetError());
    
    memcpy(surface->pixels, pixeldata, width*height*(p->format->BitsPerPixel/8));
    
    if (surface->w > glState.caps.maxTexSize || surface->h > glState.caps.maxTexSize)
    {
        p = new BitmapPrivate(this);
        p->megaSurface = surface;
        SDL_SetSurfaceBlendMode(p->megaSurface, SDL_BLENDMODE_NONE);
    }
    else
    {
        TEXFBO tex;
        
        try
        {
            tex = shState->texPool().request(surface->w, surface->h);
        }
        catch (const Exception &e)
        {
            SDL_FreeSurface(surface);
            throw e;
        }
        
        p = new BitmapPrivate(this);
        p->gl = tex;

        TEX::bind(p->gl.tex);
        TEX::uploadSubImage(0, 0, p->gl.width, p->gl.height, surface->pixels, GL_RGBA);

        SDL_FreeSurface(surface);
    }
    
    p->addTaintedArea(rect());
}

// frame is -2 for "any and all", -1 for "current", anything else for a specific frame
Bitmap::Bitmap(const Bitmap &other, int frame)
{
    other.guardDisposed();
    other.ensureNonMega();
    if (frame > -2) other.ensureAnimated();
    
    p = new BitmapPrivate(this);
    
    // TODO: Clean me up
    if (!other.isAnimated() || frame >= -1) {
        p->gl = shState->texPool().request(other.width(), other.height());
        
        GLMeta::blitBegin(p->gl);
        // Blit just the current frame of the other animated bitmap
        if (!other.isAnimated() || frame == -1) {
            GLMeta::blitSource(other.getGLTypes());
        }
        else {
            auto &frames = other.getFrames();
            GLMeta::blitSource(frames[clamp(frame, 0, (int)frames.size() - 1)]);
        }
        GLMeta::blitRectangle(other.p->lscale > 1 ? IntRect(0, 0, other.p->gl.width, other.p->gl.height) : rect(),
                              rect(), true);
        GLMeta::blitEnd();
    }
    else {
        p->animation.enabled = true;
        p->animation.fps = other.getAnimationFPS();
        p->animation.width = other.width();
        p->animation.height = other.height();
        p->animation.lastFrame = 0;
        p->animation.playTime = 0;
        p->animation.startTime = 0;
        p->animation.loop = other.getLooping();
        
        for (TEXFBO &sourceframe : other.getFrames()) {
            TEXFBO newframe;
            try {
                newframe = shState->texPool().request(p->animation.width, p->animation.height);
            } catch(const Exception &e) {
                for (TEXFBO &f : p->animation.frames)
                    shState->texPool().release(f);
                throw e;
            }
            
            GLMeta::blitBegin(newframe);
            GLMeta::blitSource(sourceframe);
            GLMeta::blitRectangle(rect(), rect(), true);
            GLMeta::blitEnd();
            
            p->animation.frames.push_back(newframe);
        }
    }
    
    p->addTaintedArea(rect());
}

Bitmap::~Bitmap()
{
    dispose();
}

unsigned int Bitmap::modCount() const
{
    guardDisposed();
    return p->modCount;
}

int Bitmap::width() const
{
    guardDisposed();
    
    if (p->megaSurface) {
        return p->megaSurface->w;
    }
    
    if (p->animation.enabled) {
        return p->animation.width;
    }
    
    return p->gl.width * p->lscale;
}

int Bitmap::height() const
{
    guardDisposed();
    
    if (p->megaSurface)
        return p->megaSurface->h;
    
    if (p->animation.enabled)
        return p->animation.height;
    
    return p->gl.height * p->lscale;
}

int Bitmap::logicalScale() const
{
    guardDisposed();

    return p->lscale;
}

bool Bitmap::getSmooth() const
{
    guardDisposed();

    return p->smooth;
}

void Bitmap::setSmooth(bool value)
{
    guardDisposed();

    p->smooth = value;
}

void Bitmap::restoreTexFilter()
{
    if (p->animation.enabled) {
        TEX::bind(p->animation.currentFrame().tex);
        TEX::setSmooth(false);
        return;
    }
    TEX::bind(p->shown().tex);
    TEX::setSmooth(p->lscale > 1);
}

bool Bitmap::isMega() const{
    guardDisposed();
    
    return p->megaSurface;
}

bool Bitmap::isAnimated() const {
    guardDisposed();
    
    return p->animation.enabled;
}

IntRect Bitmap::rect() const
{
    guardDisposed();
    
    return IntRect(0, 0, width(), height());
}

void Bitmap::blt(int x, int y,
                 const Bitmap &source, IntRect rect,
                 int opacity)
{
    if (source.isDisposed())
        return;
    
    // FIXME: RGSS allows the source rect to both lie outside
    // the bitmap rect and be inverted in both directions;
    // clamping only covers a subset of these cases (and
    // doesn't fix anything for a direct stretch_blt call).
    
    /* Clamp rect to source bitmap size */
    if (rect.x + rect.w > source.width())
        rect.w = source.width() - rect.x;
    
    if (rect.y + rect.h > source.height())
        rect.h = source.height() - rect.y;
    
    stretchBlt(IntRect(x, y, rect.w, rect.h),
               source, rect, opacity);
}

void Bitmap::stretchBlt(const IntRect &destRect,
                        const Bitmap &source, const IntRect &sourceRect,
                        int opacity)
{
    guardDisposed();
    
    // Don't need this, right? This function is fine with megasurfaces it seems
    //GUARD_MEGA;
    GUARD_SCALED;
    
    if (source.isDisposed())
        return;
    
    opacity = clamp(opacity, 0, 255);
    
    if (opacity == 0)
        return;
    
    SDL_Surface *srcSurf = source.megaSurface();
    
    if (srcSurf && shState->config().subImageFix)
    {
        /* Blit from software surface, for broken GL drivers */
        Vec2i gpTexSize;
        shState->ensureTexSize(sourceRect.w, sourceRect.h, gpTexSize);
        shState->bindTex();
        
        GLMeta::subRectImageUpload(srcSurf->w, sourceRect.x, sourceRect.y, 0, 0,
                                   sourceRect.w, sourceRect.h, srcSurf, GL_RGBA);
        GLMeta::subRectImageEnd();
        
        SimpleShader &shader = shState->shaders().simple;
        shader.bind();
        shader.setTranslation(Vec2i());
        shader.setTexSize(gpTexSize);
        
        p->pushSetViewport(shader);
        p->bindFBO();
        
        Quad &quad = shState->gpQuad();
        quad.setTexRect(FloatRect(0, 0, sourceRect.w, sourceRect.h));
        quad.setPosRect(destRect);
        
        p->blitQuad(quad);
        p->popViewport();
        
        p->addTaintedArea(destRect);
        p->onModified();
        
        return;
    }
    else if (srcSurf)
    {
        /* Blit from software surface */
        /* Don't do transparent blits for now */
        if (opacity < 255)
            source.ensureNonMega();
        
        SDL_Rect srcRect = sourceRect;
        SDL_Rect dstRect = destRect;
        SDL_Rect btmRect = { 0, 0, width(), height() };
        SDL_Rect bltRect;
        
        if (SDL_IntersectRect(&btmRect, &dstRect, &bltRect) != SDL_TRUE)
            return;
        
        int bpp;
        Uint32 rMask, gMask, bMask, aMask;
        SDL_PixelFormatEnumToMasks(SDL_PIXELFORMAT_ABGR8888,
                                   &bpp, &rMask, &gMask, &bMask, &aMask);
        SDL_Surface *blitTemp =
        SDL_CreateRGBSurface(0, destRect.w, destRect.h, bpp, rMask, gMask, bMask, aMask);
        
        SDL_BlitScaled(srcSurf, &srcRect, blitTemp, 0);
        
        TEX::bind(getGLTypes().tex);
        
        if (bltRect.w == dstRect.w && bltRect.h == dstRect.h)
        {
            /* Dest rectangle lies within bounding box */
            TEX::uploadSubImage(destRect.x, destRect.y,
                                destRect.w, destRect.h,
                                blitTemp->pixels, GL_RGBA);
        }
        else
        {
            /* Clipped blit */
            GLMeta::subRectImageUpload(blitTemp->w, bltRect.x - dstRect.x, bltRect.y - dstRect.y,
                                       bltRect.x, bltRect.y, bltRect.w, bltRect.h, blitTemp, GL_RGBA);
            GLMeta::subRectImageEnd();
        }
        
        SDL_FreeSurface(blitTemp);
        
        p->onModified();
        return;
    }
    
    if (opacity == 255 && !p->touchesTaintedArea(destRect))
    {
        /* Fast blit */
        GLMeta::blitBegin(getGLTypes());
        GLMeta::blitSource(source.getGLTypes());
        if (source.p->lscale > 1)
        {
            int ls = source.p->lscale;
            GLMeta::blitRectangle(IntRect(sourceRect.x / ls, sourceRect.y / ls, sourceRect.w / ls, sourceRect.h / ls),
                                  destRect, true);
        }
        else
            GLMeta::blitRectangle(sourceRect, destRect);
        GLMeta::blitEnd();
    }
    else
    {
        /* Fragment pipeline */
        float normOpacity = (float) opacity / 255.0f;
        
        TEXFBO &gpTex = shState->gpTexFBO(destRect.w, destRect.h);
        
        GLMeta::blitBegin(gpTex);
        GLMeta::blitSource(getGLTypes());
        GLMeta::blitRectangle(destRect, Vec2i());
        GLMeta::blitEnd();
        
        FloatRect bltSubRect((float) sourceRect.x / source.width(),
                             (float) sourceRect.y / source.height(),
                             ((float) source.width() / sourceRect.w) * ((float) destRect.w / gpTex.width),
                             ((float) source.height() / sourceRect.h) * ((float) destRect.h / gpTex.height));
        
        BltShader &shader = shState->shaders().blt;
        shader.bind();
        shader.setDestination(gpTex.tex);
        shader.setSubRect(bltSubRect);
        shader.setOpacity(normOpacity);
        
        Quad &quad = shState->gpQuad();
        quad.setTexPosRect(sourceRect, destRect);
        quad.setColor(Vec4(1, 1, 1, normOpacity));
        
        source.p->bindTexture(shader);
        p->bindFBO();
        p->pushSetViewport(shader);
        
        p->blitQuad(quad);
        
        p->popViewport();
    }
    
    p->addTaintedArea(destRect);
    p->onModified();
}

void Bitmap::fillRect(int x, int y,
                      int width, int height,
                      const Vec4 &color)
{
    fillRect(IntRect(x, y, width, height), color);
}

void Bitmap::fillRect(const IntRect &rect, const Vec4 &color)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    p->fillRect(rect, color);
    
    if (color.w == 0)
    /* Clear op */
        p->substractTaintedArea(rect);
    else
    /* Fill op */
        p->addTaintedArea(rect);
    
    p->onModified();
}

void Bitmap::gradientFillRect(int x, int y,
                              int width, int height,
                              const Vec4 &color1, const Vec4 &color2,
                              bool vertical)
{
    gradientFillRect(IntRect(x, y, width, height), color1, color2, vertical);
}

void Bitmap::gradientFillRect(const IntRect &rect,
                              const Vec4 &color1, const Vec4 &color2,
                              bool vertical)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    SimpleColorShader &shader = shState->shaders().simpleColor;
    shader.bind();
    shader.setTranslation(Vec2i());
    
    Quad &quad = shState->gpQuad();
    
    if (vertical)
    {
        quad.vert[0].color = color1;
        quad.vert[1].color = color1;
        quad.vert[2].color = color2;
        quad.vert[3].color = color2;
    }
    else
    {
        quad.vert[0].color = color1;
        quad.vert[3].color = color1;
        quad.vert[1].color = color2;
        quad.vert[2].color = color2;
    }
    
    quad.setPosRect(rect);
    
    p->bindFBO();
    p->pushSetViewport(shader);
    
    p->blitQuad(quad);
    
    p->popViewport();
    
    p->addTaintedArea(rect);
    
    p->onModified();
}

void Bitmap::clearRect(int x, int y, int width, int height)
{
    clearRect(IntRect(x, y, width, height));
}

void Bitmap::clearRect(const IntRect &rect)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    p->fillRect(rect, Vec4());
    
    p->onModified();
}

void Bitmap::blur()
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    Quad &quad = shState->gpQuad();
    FloatRect rect(0, 0, width(), height());
    quad.setTexPosRect(rect, rect);
    
    TEXFBO auxTex = shState->texPool().request(width(), height());
    
    BlurShader &shader = shState->shaders().blur;
    BlurShader::HPass &pass1 = shader.pass1;
    BlurShader::VPass &pass2 = shader.pass2;
    
    glState.blend.pushSet(false);
    glState.viewport.pushSet(IntRect(0, 0, width(), height()));
    
    p->flushPending();
    TEX::bind(p->gl.tex);
    FBO::bind(auxTex.fbo);
    
    pass1.bind();
    pass1.setTexSize(Vec2i(width(), height()));
    pass1.applyViewportProj();
    
    quad.draw();
    
    TEX::bind(auxTex.tex);
    p->bindFBO();
    
    pass2.bind();
    pass2.setTexSize(Vec2i(width(), height()));
    pass2.applyViewportProj();
    
    quad.draw();
    
    glState.viewport.pop();
    glState.blend.pop();
    
    shState->texPool().release(auxTex);
    
    p->onModified();
}

void Bitmap::radialBlur(int angle, int divisions)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    angle     = clamp<int>(angle, 0, 359);
    divisions = clamp<int>(divisions, 2, 100);
    
    const int _width = width();
    const int _height = height();
    
    float angleStep = (float) angle / (divisions-1);
    float opacity   = 1.0f / divisions;
    float baseAngle = -((float) angle / 2);
    
    ColorQuadArray qArray;
    qArray.resize(5);
    
    std::vector<Vertex> &vert = qArray.vertices;
    
    int i = 0;
    
    /* Center */
    FloatRect texRect(0, 0, _width, _height);
    FloatRect posRect(0, 0, _width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Upper */
    posRect = FloatRect(0, 0, _width, -_height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Lower */
    posRect = FloatRect(0, _height*2, _width, -_height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Left */
    posRect = FloatRect(0, 0, -_width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    /* Right */
    posRect = FloatRect(_width*2, 0, -_width, _height);
    
    i += Quad::setTexPosRect(&vert[i*4], texRect, posRect);
    
    for (int i = 0; i < 4*5; ++i)
        vert[i].color = Vec4(1, 1, 1, opacity);
    
    qArray.commit();
    
    TEXFBO newTex = shState->texPool().request(_width, _height);
    
    FBO::bind(newTex.fbo);
    
    glState.clearColor.pushSet(Vec4());
    FBO::clear();
    
    Transform trans;
    trans.setOrigin(Vec2(_width / 2.0f, _height / 2.0f));
    trans.setPosition(Vec2(_width / 2.0f, _height / 2.0f));
    
    glState.blendMode.pushSet(BlendAddition);
    
    SimpleMatrixShader &shader = shState->shaders().simpleMatrix;
    shader.bind();
    
    p->bindTexture(shader);
    TEX::setSmooth(true);
    
    p->pushSetViewport(shader);
    
    for (int i = 0; i < divisions; ++i)
    {
        trans.setRotation(baseAngle + i*angleStep);
        shader.setMatrix(trans.getMatrix());
        qArray.draw();
    }
    
    p->popViewport();
    
    TEX::setSmooth(false);
    
    glState.blendMode.pop();
    glState.clearColor.pop();
    
    shState->texPool().release(p->gl);
    p->gl = newTex;
    
    p->onModified();
}

void Bitmap::clear()
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    p->twinNew = false;   /* nothing to keep */
    p->bindFBO();
    
    glState.clearColor.pushSet(Vec4());
    
    FBO::clear();
    
    glState.clearColor.pop();
    
    p->clearTaintedArea();
    
    p->onModified();
}

static uint32_t &getPixelAt(SDL_Surface *surf, SDL_PixelFormat *form, int x, int y)
{
    size_t offset = x*form->BytesPerPixel + y*surf->pitch;
    uint8_t *bytes = (uint8_t*) surf->pixels + offset;
    
    return *((uint32_t*) bytes);
}

Color Bitmap::getPixel(int x, int y) const
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_ANIMATED;
    
    if (x < 0 || y < 0 || x >= width() || y >= height())
        return Vec4();
    
    if (!p->surface)
    {
        p->pullTwin();
        p->allocSurface();

        FBO::bind(p->gl.fbo);

        glState.viewport.pushSet(IntRect(0, 0, p->gl.width, p->gl.height));

        gl.ReadPixels(0, 0, p->gl.width, p->gl.height, GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);

        glState.viewport.pop();

        arcKeepRegister(p);
    }

    uint32_t pixel = getPixelAt(p->surface, p->format, x / p->lscale, y / p->lscale);
    
    return Color((pixel >> p->format->Rshift) & 0xFF,
                 (pixel >> p->format->Gshift) & 0xFF,
                 (pixel >> p->format->Bshift) & 0xFF,
                 (pixel >> p->format->Ashift) & 0xFF);
}

void Bitmap::setPixel(int x, int y, const Color &color)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    uint8_t pixel[] =
    {
        (uint8_t) clamp<double>(color.red,   0, 255),
        (uint8_t) clamp<double>(color.green, 0, 255),
        (uint8_t) clamp<double>(color.blue,  0, 255),
        (uint8_t) clamp<double>(color.alpha, 0, 255)
    };
    
    /* ARC: batch long runs of setPixel calls (see BitmapPrivate::flushPending).
     * A lone setPixel keeps the old immediate upload so single calls do not
     * pay for a full read-back of the bitmap. Out-of-range coordinates keep
     * the old (GL decides) path as well. */
    bool inRange = x >= 0 && y >= 0 && x < width() && y < height();
    
    if (inRange && (p->surface || p->spStreak >= 32))
    {
        if (!p->surface)
        {
            p->allocSurface();

            FBO::bind(p->gl.fbo);

            glState.viewport.pushSet(IntRect(0, 0, width(), height()));

            gl.ReadPixels(0, 0, width(), height(), GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);

            glState.viewport.pop();

            arcKeepRegister(p);
        }
        
        uint32_t &surfPixel = getPixelAt(p->surface, p->format, x, y);
        surfPixel = SDL_MapRGBA(p->format, pixel[0], pixel[1], pixel[2], pixel[3]);
        
        if (!p->pendDirty)
        {
            p->pendDirty = true;
            p->pendX1 = x;     p->pendY1 = y;
            p->pendX2 = x + 1; p->pendY2 = y + 1;
        }
        else
        {
            if (x < p->pendX1)     p->pendX1 = x;
            if (y < p->pendY1)     p->pendY1 = y;
            if (x + 1 > p->pendX2) p->pendX2 = x + 1;
            if (y + 1 > p->pendY2) p->pendY2 = y + 1;
        }
        
        ++p->spStreak;
        p->addTaintedArea(IntRect(x, y, 1, 1));
        p->onModified(false);
        return;
    }
    
    ++p->spStreak;
    
    TEX::bind(p->gl.tex);
    TEX::uploadSubImage(x, y, 1, 1, &pixel, GL_RGBA);
    
    p->addTaintedArea(IntRect(x, y, 1, 1));
    
    /* Setting just a single pixel is no reason to throw away the
     * whole cached surface; we can just apply the same change */
    
    if (p->surface)
    {
        uint32_t &surfPixel = getPixelAt(p->surface, p->format, x, y);
        surfPixel = SDL_MapRGBA(p->format, pixel[0], pixel[1], pixel[2], pixel[3]);
    }
    
    p->onModified(false);
}

bool Bitmap::getRaw(void *output, int output_size)
{
    if (output_size != width()*height()*4) return false;
    
    guardDisposed();
    
    if (p->lscale > 1 && !p->animation.enabled && !p->megaSurface) {
        /* ARC: scaled bitmap -> the logical-size picture (nearest upscale of the small texture) */
        if (!p->surface) {
            p->allocSurface();
            FBO::bind(p->gl.fbo);
            glState.viewport.pushSet(IntRect(0, 0, p->gl.width, p->gl.height));
            gl.ReadPixels(0, 0, p->gl.width, p->gl.height, GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);
            glState.viewport.pop();
            arcKeepRegister(p);
        }
        arcUpscaleRaw(p->surface, p->lscale, width(), height(), output);
    }
    else if (!p->animation.enabled && (p->surface || p->megaSurface)) {
        void *src = (p->megaSurface) ? p->megaSurface->pixels : p->surface->pixels;
        memcpy(output, src, output_size);
    }
    else if (!p->animation.enabled) {
        /* ARC: read back once, keep the copy (bounded) so repeated raw_data calls are memcpy */
        p->flushPending();
        p->allocSurface();
        FBO::bind(p->gl.fbo);
        glState.viewport.pushSet(IntRect(0, 0, p->gl.width, p->gl.height));
        gl.ReadPixels(0, 0, p->gl.width, p->gl.height, GL_RGBA, GL_UNSIGNED_BYTE, p->surface->pixels);
        glState.viewport.pop();
        memcpy(output, p->surface->pixels, output_size);
        arcKeepRegister(p);
        if (!p->kept) {
            SDL_FreeSurface(p->surface);
            p->surface = 0;
        }
    }
    else {
        FBO::bind(getGLTypes().fbo);
        gl.ReadPixels(0,0,width(),height(),GL_RGBA,GL_UNSIGNED_BYTE,output);
    }
    return true;
}

void Bitmap::replaceRaw(void *pixel_data, int size)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    
    int w = width();
    int h = height();
    int requiredsize = w*h*4;
    
    if (size != w*h*4)
        throw Exception(Exception::MKXPError, "Replacement bitmap data is not large enough (given %i bytes, need %i)", size, requiredsize);
    
    TEX::bind(getGLTypes().tex);
    TEX::uploadImage(w, h, pixel_data, GL_RGBA);
    
    taintArea(IntRect(0,0,w,h));
    p->onModified();
}

void Bitmap::saveToFile(const char *filename)
{
    guardDisposed();
    arcDecClear();
    
    SDL_Surface *surf;
    
    if (p->surface || p->megaSurface) {
        surf = (p->surface) ? p->surface : p->megaSurface;
    }
    else {
        surf = SDL_CreateRGBSurface(0, width(), height(),p->format->BitsPerPixel, p->format->Rmask,p->format->Gmask,p->format->Bmask,p->format->Amask);
        
        if (!surf)
            throw Exception(Exception::SDLError, "Failed to prepare bitmap for saving: %s", SDL_GetError());
        
        getRaw(surf->pixels, surf->w * surf->h * 4);
    }
    
    // Try and determine the intended image format from the filename extension
    const char *period = strrchr(filename, '.');
    int filetype = 0;
    if (period) {
        period++;
        std::string ext;
        for (int i = 0; i < (int)strlen(period); i++) {
            ext += tolower(period[i]);
        }
        
        if (!ext.compare("png")) {
            filetype = 1;
        }
        else if (!ext.compare("jpg") || !ext.compare("jpeg")) {
            filetype = 2;
        }
    }
    
    std::string fn_normalized = shState->fileSystem().normalize(filename, 1, 1);
    int rc;
    switch (filetype) {
        case 2:
            rc = IMG_SaveJPG(surf, fn_normalized.c_str(), 90);
            break;
        case 1:
            rc = IMG_SavePNG(surf, fn_normalized.c_str());
            break;
        case 0: default:
            rc = SDL_SaveBMP(surf, fn_normalized.c_str());
            break;
    }
    
    if (!p->surface && !p->megaSurface)
        SDL_FreeSurface(surf);
    
    if (rc) throw Exception(Exception::SDLError, "%s", SDL_GetError());
}

void Bitmap::hueChange(int hue)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    if ((hue % 360) == 0)
        return;
    
    TEXFBO newTex = shState->texPool().request(width(), height());
    
    FloatRect texRect(rect());
    
    Quad &quad = shState->gpQuad();
    quad.setTexPosRect(texRect, texRect);
    quad.setColor(Vec4(1, 1, 1, 1));
    
    HueShader &shader = shState->shaders().hue;
    shader.bind();
    /* Shader expects normalized value */
    shader.setHueAdjust(wrapRange(hue, 0, 359) / 360.0f);
    
    FBO::bind(newTex.fbo);
    p->pushSetViewport(shader);
    p->bindTexture(shader);
    
    p->blitQuad(quad);
    
    p->popViewport();
    
    TEX::unbind();
    
    shState->texPool().release(p->gl);
    p->gl = newTex;
    
    p->onModified();
}

void Bitmap::drawText(int x, int y,
                      int width, int height,
                      const char *str, int align)
{
    drawText(IntRect(x, y, width, height), str, align);
}

static std::string fixupString(const char *str)
{
    std::string s(str);
    
    /* RMXP actually draws LF as a "missing gylph" box,
     * but since we might have accidentally converted CRs
     * to LFs when editing scripts on a Unix OS, treat them
     * as white space too */
    for (size_t i = 0; i < s.size(); ++i)
        if (s[i] == '\r' || s[i] == '\n')
            s[i] = ' ';
    
    return s;
}

static void applyShadow(SDL_Surface *&in, const SDL_PixelFormat &fm, const SDL_Color &c)
{
    SDL_Surface *out = SDL_CreateRGBSurface
    (0, in->w+1, in->h+1, fm.BitsPerPixel, fm.Rmask, fm.Gmask, fm.Bmask, fm.Amask);
    
    float fr = c.r / 255.0f;
    float fg = c.g / 255.0f;
    float fb = c.b / 255.0f;
    
    /* We allocate an output surface one pixel wider and higher than the input,
     * (implicitly) blit a copy of the input with RGB values set to black into
     * it with x/y offset by 1, then blend the input surface over it at origin
     * (0,0) using the bitmap blit equation (see shader/bitmapBlit.frag) */
    
    for (int y = 0; y < in->h+1; ++y)
        for (int x = 0; x < in->w+1; ++x)
        {
            /* src: input pixel, shd: shadow pixel */
            uint32_t src = 0, shd = 0;
            
            /* Output pixel location */
            uint32_t *outP = ((uint32_t*) ((uint8_t*) out->pixels + y*out->pitch)) + x;
            
            if (y < in->h && x < in->w)
                src = ((uint32_t*) ((uint8_t*) in->pixels + y*in->pitch))[x];
            
            if (y > 0 && x > 0)
                shd = ((uint32_t*) ((uint8_t*) in->pixels + (y-1)*in->pitch))[x-1];
            
            /* Set shadow pixel RGB values to 0 (black) */
            shd &= fm.Amask;
            
            if (x == 0 || y == 0)
            {
                *outP = src;
                continue;
            }
            
            if (x == in->w || y == in->h)
            {
                *outP = shd;
                continue;
            }
            
            /* Input and shadow alpha values */
            uint8_t srcA, shdA;
            srcA = (src & fm.Amask) >> fm.Ashift;
            shdA = (shd & fm.Amask) >> fm.Ashift;
            
            if (srcA == 255 || shdA == 0)
            {
                *outP = src;
                continue;
            }
            
            if (srcA == 0 && shdA == 0)
            {
                *outP = 0;
                continue;
            }
            
            float fSrcA = srcA / 255.0f;
            float fShdA = shdA / 255.0f;
            
            /* Because opacity == 1, co1 == fSrcA */
            float co2 = fShdA * (1.0f - fSrcA);
            /* Result alpha */
            float fa = fSrcA + co2;
            /* Temp value to simplify arithmetic below */
            float co3 = fSrcA / fa;
            
            /* Result colors */
            uint8_t r, g, b, a;
            
            r = clamp<float>(fr * co3, 0, 1) * 255.0f;
            g = clamp<float>(fg * co3, 0, 1) * 255.0f;
            b = clamp<float>(fb * co3, 0, 1) * 255.0f;
            a = clamp<float>(fa, 0, 1) * 255.0f;
            
            *outP = SDL_MapRGBA(&fm, r, g, b, a);
        }
    
    /* Store new surface in the input pointer */
    SDL_FreeSurface(in);
    in = out;
}

void Bitmap::drawText(const IntRect &rect, const char *str, int align)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    GUARD_ANIMATED;
    
    p->flushPending();   /* ARC: batched setPixel data goes to the GPU first */
    
    std::string fixed = fixupString(str);
    str = fixed.c_str();
    
    if (*str == '\0')
        return;
    
    if (str[0] == ' ' && str[1] == '\0')
        return;
    
    TTF_Font *font = p->font->getSdlFont();
    const Color &fontColor = p->font->getColor();
    const Color &outColor = p->font->getOutColor();
    
    SDL_Color c = fontColor.toSDLColor();
    c.a = 255;
    
    float txtAlpha = fontColor.norm.w;
    
    SDL_Surface *txtSurf;
    
    if (shState->rtData().config.solidFonts)
        txtSurf = TTF_RenderUTF8_Solid(font, str, c);
    else
        txtSurf = TTF_RenderUTF8_Blended(font, str, c);
    
    p->ensureFormat(txtSurf, SDL_PIXELFORMAT_ABGR8888);
    
    int rawTxtSurfH = txtSurf->h;
    
    if (p->font->getShadow())
        applyShadow(txtSurf, *p->format, c);
    
    /* outline using TTF_Outline and blending it together with SDL_BlitSurface
     * FIXME: outline is forced to have the same opacity as the font color */
    if (p->font->getOutline())
    {
        SDL_Color co = outColor.toSDLColor();
        co.a = 255;
        SDL_Surface *outline;
        /* set the next font render to render the outline */
        TTF_SetFontOutline(font, OUTLINE_SIZE);
        if (shState->rtData().config.solidFonts)
            outline = TTF_RenderUTF8_Solid(font, str, co);
        else
            outline = TTF_RenderUTF8_Blended(font, str, co);
        
        p->ensureFormat(outline, SDL_PIXELFORMAT_ABGR8888);
        SDL_Rect outRect = {OUTLINE_SIZE, OUTLINE_SIZE, txtSurf->w, txtSurf->h};
        
        SDL_SetSurfaceBlendMode(txtSurf, SDL_BLENDMODE_BLEND);
        SDL_BlitSurface(txtSurf, NULL, outline, &outRect);
        SDL_FreeSurface(txtSurf);
        txtSurf = outline;
        /* reset outline to 0 */
        TTF_SetFontOutline(font, 0);
    }
    
    int alignX = rect.x;
    
    switch (align)
    {
        default:
        case Left :
            break;
            
        case Center :
            alignX += (rect.w - txtSurf->w) / 2;
            break;
            
        case Right :
            alignX += rect.w - txtSurf->w;
            break;
    }
    
    if (alignX < rect.x)
        alignX = rect.x;
    
    int alignY = rect.y + (rect.h - rawTxtSurfH) / 2;
    
    float squeeze = (float) rect.w / txtSurf->w;
    
    if (squeeze > 1)
        squeeze = 1;
    
    FloatRect posRect(alignX, alignY, txtSurf->w * squeeze, txtSurf->h);
    
    Vec2i gpTexSize;
    shState->ensureTexSize(txtSurf->w, txtSurf->h, gpTexSize);
    
    bool fastBlit = !p->touchesTaintedArea(posRect) && txtAlpha == 1.0f;
    
    if (fastBlit)
    {
        if (squeeze == 1.0f && !shState->config().subImageFix)
        {
            /* Even faster: upload directly to bitmap texture.
             * We have to make sure the posRect lies within the texture
             * boundaries or texSubImage will generate errors.
             * If it partly lies outside bounds we have to upload
             * the clipped visible part of it. */
            SDL_Rect btmRect;
            btmRect.x = btmRect.y = 0;
            btmRect.w = width();
            btmRect.h = height();
            
            SDL_Rect txtRect;
            txtRect.x = posRect.x;
            txtRect.y = posRect.y;
            txtRect.w = posRect.w;
            txtRect.h = posRect.h;
            
            SDL_Rect inters;
            
            /* If we have no intersection at all,
             * there's nothing to upload to begin with */
            if (SDL_IntersectRect(&btmRect, &txtRect, &inters))
            {
                bool subImage = false;
                int subSrcX = 0, subSrcY = 0;
                
                if (inters.w != txtRect.w || inters.h != txtRect.h)
                {
                    /* Clip the text surface */
                    subSrcX = inters.x - txtRect.x;
                    subSrcY = inters.y - txtRect.y;
                    subImage = true;
                    
                    posRect.x = inters.x;
                    posRect.y = inters.y;
                    posRect.w = inters.w;
                    posRect.h = inters.h;
                }
                
                p->flushPending();
                TEX::bind(p->gl.tex);
                
                if (!subImage)
                {
                    TEX::uploadSubImage(posRect.x, posRect.y,
                                        posRect.w, posRect.h,
                                        txtSurf->pixels, GL_RGBA);
                }
                else
                {
                    GLMeta::subRectImageUpload(txtSurf->w, subSrcX, subSrcY,
                                               posRect.x, posRect.y,
                                               posRect.w, posRect.h,
                                               txtSurf, GL_RGBA);
                    GLMeta::subRectImageEnd();
                }
            }
        }
        else
        {
            /* Squeezing involved: need to use intermediary TexFBO */
            TEXFBO &gpTF = shState->gpTexFBO(txtSurf->w, txtSurf->h);
            
            TEX::bind(gpTF.tex);
            TEX::uploadSubImage(0, 0, txtSurf->w, txtSurf->h, txtSurf->pixels, GL_RGBA);
            
            GLMeta::blitBegin(p->gl);
            GLMeta::blitSource(gpTF);
            GLMeta::blitRectangle(IntRect(0, 0, txtSurf->w, txtSurf->h),
                                  posRect, true);
            GLMeta::blitEnd();
        }
    }
    else
    {
        /* Aquire a partial copy of the destination
         * buffer we're about to render to */
        TEXFBO &gpTex2 = shState->gpTexFBO(posRect.w, posRect.h);
        
        GLMeta::blitBegin(gpTex2);
        GLMeta::blitSource(p->gl);
        GLMeta::blitRectangle(posRect, Vec2i());
        GLMeta::blitEnd();
        
        FloatRect bltRect(0, 0,
                          (float) (gpTexSize.x * squeeze) / gpTex2.width,
                          (float) gpTexSize.y / gpTex2.height);
        
        BltShader &shader = shState->shaders().blt;
        shader.bind();
        shader.setTexSize(gpTexSize);
        shader.setSource();
        shader.setDestination(gpTex2.tex);
        shader.setSubRect(bltRect);
        shader.setOpacity(txtAlpha);
        
        shState->bindTex();
        TEX::uploadSubImage(0, 0, txtSurf->w, txtSurf->h, txtSurf->pixels, GL_RGBA);
        TEX::setSmooth(true);
        
        Quad &quad = shState->gpQuad();
        quad.setTexRect(FloatRect(0, 0, txtSurf->w, txtSurf->h));
        quad.setPosRect(posRect);
        
        p->bindFBO();
        p->pushSetViewport(shader);
        
        p->blitQuad(quad);
        
        p->popViewport();
    }
    
    SDL_FreeSurface(txtSurf);
    p->addTaintedArea(posRect);
    
    p->onModified();
}

/* http://www.lemoda.net/c/utf8-to-ucs2/index.html */
static uint16_t utf8_to_ucs2(const char *_input,
                             const char **end_ptr)
{
    const unsigned char *input =
    reinterpret_cast<const unsigned char*>(_input);
    *end_ptr = _input;
    
    if (input[0] == 0)
        return -1;
    
    if (input[0] < 0x80)
    {
        *end_ptr = _input + 1;
        
        return input[0];
    }
    
    if ((input[0] & 0xE0) == 0xE0)
    {
        if (input[1] == 0 || input[2] == 0)
            return -1;
        
        *end_ptr = _input + 3;
        
        return (input[0] & 0x0F)<<12 |
        (input[1] & 0x3F)<<6  |
        (input[2] & 0x3F);
    }
    
    if ((input[0] & 0xC0) == 0xC0)
    {
        if (input[1] == 0)
            return -1;
        
        *end_ptr = _input + 2;
        
        return (input[0] & 0x1F)<<6  |
        (input[1] & 0x3F);
    }
    
    return -1;
}

IntRect Bitmap::textSize(const char *str)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_ANIMATED;
    
    TTF_Font *font = p->font->getSdlFont();
    
    std::string fixed = fixupString(str);
    str = fixed.c_str();
    
    int w, h;
    TTF_SizeUTF8(font, str, &w, &h);
    
    /* If str is one character long, *endPtr == 0 */
    const char *endPtr;
    uint16_t ucs2 = utf8_to_ucs2(str, &endPtr);
    
    /* For cursive characters, returning the advance
     * as width yields better results */
    if (p->font->getItalic() && *endPtr == '\0')
        TTF_GlyphMetrics(font, ucs2, 0, 0, 0, 0, &w);
    
    return IntRect(0, 0, w, h);
}

DEF_ATTR_RD_SIMPLE(Bitmap, Font, Font&, *p->font)

void Bitmap::setFont(Font &value)
{
    *p->font = value;
}

void Bitmap::setInitFont(Font *value)
{
    p->font = value;
}

TEXFBO &Bitmap::getGLTypes() const
{
    return p->getGLTypes();
}

SDL_Surface *Bitmap::surface() const
{
    return p->surface;
}

SDL_Surface *Bitmap::megaSurface() const
{
    return p->megaSurface;
}

void Bitmap::ensureNonMega() const
{
    if (isDisposed())
        return;
    
    GUARD_MEGA;
}

void Bitmap::ensureNonAnimated() const
{
    if (isDisposed())
        return;
    
    GUARD_ANIMATED;
}

void Bitmap::ensureAnimated() const
{
    if (isDisposed())
        return;
    
    GUARD_UNANIMATED;
}

void Bitmap::stop()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    if (!p->animation.playing) return;
    
    p->animation.stop();
}

void Bitmap::play()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    if (p->animation.playing) return;
    p->animation.play();
}

bool Bitmap::isPlaying() const
{
    guardDisposed();
    
    if (!p->animation.playing)
        return false;
    
    if (p->animation.loop)
        return true;
    
    return p->animation.currentFrameIRaw() < p->animation.frames.size();
}

void Bitmap::gotoAndStop(int frame)
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    p->animation.stop();
    p->animation.seek(frame);
}
void Bitmap::gotoAndPlay(int frame)
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    p->animation.stop();
    p->animation.seek(frame);
    p->animation.play();
}

int Bitmap::numFrames() const
{
    guardDisposed();
    
    if (!p->animation.enabled) return 1;
    return (int)p->animation.frames.size();
}

int Bitmap::currentFrameI() const
{
    guardDisposed();
    
    if (!p->animation.enabled) return 0;
    return p->animation.currentFrameI();
}

int Bitmap::addFrame(Bitmap &source, int position)
{
    guardDisposed();
    
    GUARD_MEGA;
    GUARD_SCALED;
    
    if (source.height() != height() || source.width() != width())
        throw Exception(Exception::MKXPError, "Animations with varying dimensions are not supported (%ix%i vs %ix%i)",
                        source.width(), source.height(), width(), height());
    
    p->flushPending();
    source.p->flushPending();
    
    if (source.p->lscale > 1)
        throw Exception(Exception::MKXPError, "Operation not supported for scaled bitmaps");

    TEXFBO newframe = shState->texPool().request(source.width(), source.height());

    // Convert the bitmap into an animated bitmap if it isn't already one
    if (!p->animation.enabled) {
        p->animation.width = p->gl.width;
        p->animation.height = p->gl.height;
        p->animation.enabled = true;
        p->animation.lastFrame = 0;
        p->animation.playTime = 0;
        p->animation.startTime = 0;
        
        if (p->animation.fps <= 0)
            p->animation.fps = shState->graphics().getFrameRate();
        
        p->animation.frames.push_back(p->gl);

        arcKeepRemove(p);
        if (p->surface)
            SDL_FreeSurface(p->surface);
        p->surface = 0;
        p->gl = TEXFBO();
    }

    if (source.surface()) {
        TEX::bind(newframe.tex);
        TEX::uploadImage(source.width(), source.height(), source.surface()->pixels, GL_RGBA);
        arcKeepRemove(p);
        if (p->surface)
            SDL_FreeSurface(p->surface);
        p->surface = 0;
    }
    else {
        GLMeta::blitBegin(newframe);
        GLMeta::blitSource(source.getGLTypes());
        GLMeta::blitRectangle(rect(), rect(), true);
        GLMeta::blitEnd();
    }
    
    int ret;
    
    if (position < 0) {
        p->animation.frames.push_back(newframe);
        ret = (int)p->animation.frames.size();
    }
    else {
        p->animation.frames.insert(p->animation.frames.begin() + clamp(position, 0, (int)p->animation.frames.size()), newframe);
        ret = position;
    }
    
    return ret;
}

void Bitmap::removeFrame(int position) {
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    int pos = (position < 0) ? (int)p->animation.frames.size() - 1 : clamp(position, 0, (int)(p->animation.frames.size() - 1));
    shState->texPool().release(p->animation.frames[pos]);
    p->animation.frames.erase(p->animation.frames.begin() + pos);
    
    // Change the animated bitmap back to a normal one if there's only one frame left
    if (p->animation.frames.size() == 1) {
        
        p->animation.enabled = false;
        p->animation.playing = false;
        p->animation.width = 0;
        p->animation.height = 0;
        p->animation.lastFrame = 0;
        
        p->gl = p->animation.frames[0];
        p->animation.frames.erase(p->animation.frames.begin());
        
        FBO::bind(p->gl.fbo);
        taintArea(rect());
    }
}

void Bitmap::nextFrame()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    stop();
    if ((uint32_t)p->animation.lastFrame >= p->animation.frames.size() - 1)  {
        if (!p->animation.loop) return;
        p->animation.lastFrame = 0;
        return;
    }
    
    p->animation.lastFrame++;
}

void Bitmap::previousFrame()
{
    guardDisposed();
    
    GUARD_UNANIMATED;
    
    stop();
    if (p->animation.lastFrame <= 0) {
        if (!p->animation.loop) {
            p->animation.lastFrame = 0;
            return;
        }
        p->animation.lastFrame = (int)p->animation.frames.size() - 1;
        return;
    }
    
    p->animation.lastFrame--;
}

void Bitmap::setAnimationFPS(float FPS)
{
    guardDisposed();
    
    GUARD_MEGA;
    
    bool restart = p->animation.playing;
    p->animation.stop();
    p->animation.fps = (FPS < 0) ? 0 : FPS;
    if (restart) p->animation.play();
}

std::vector<TEXFBO> &Bitmap::getFrames() const
{
    return p->animation.frames;
}

float Bitmap::getAnimationFPS() const
{
    guardDisposed();
    
    GUARD_MEGA;
    
    return p->animation.fps;
}

void Bitmap::setLooping(bool loop)
{
    guardDisposed();
    
    GUARD_MEGA;
    
    p->animation.loop = loop;
}

bool Bitmap::getLooping() const
{
    guardDisposed();
    
    GUARD_MEGA;
    
    return p->animation.loop;
}

void Bitmap::bindTex(ShaderBase &shader)
{
    p->bindTexture(shader);
}

void Bitmap::taintArea(const IntRect &rect)
{
    p->addTaintedArea(rect);
}

void Bitmap::gpuDrawn()
{
    guardDisposed();
    p->onModified();
}

TEXFBO &Bitmap::shownGLTypes() const
{
    p->flushPending(false);
    return p->shown();
}

bool Bitmap::hasTwin() const
{
    return p->twinLive();
}

void Bitmap::twinDrawn()
{
    guardDisposed();
    p->twinNew = p->twinLive();
    p->twinOld = false;
    p->onModified();
}

TEXFBO &Bitmap::renderTwin(float scale)
{
    guardDisposed();

    const int w = (int) lround(p->gl.width * scale);
    const int h = (int) lround(p->gl.height * scale);

    if (scale <= 1.f || p->animation.enabled || p->megaSurface ||
        p->lscale > 1 || w > maxSize() || h > maxSize())
    {
        p->pullTwin();
        p->dropTwin();
        return p->getGLTypes();
    }

    if (p->twin.tex == TEX::ID(0) || p->twin.width != w || p->twin.height != h)
    {
        p->flushPending();
        p->dropTwin();
        TEXFBO::init(p->twin);
        TEXFBO::allocEmpty(p->twin, w, h);
        TEXFBO::linkFBO(p->twin);
        p->twinOld = true;
    }

    p->flushPending(false);
    p->fillTwin();
    return p->twin;
}

int Bitmap::maxSize(){
    return glState.caps.maxTexSize;
}

void Bitmap::releaseResources()
{
    p->dropTwin();

    if (p->megaSurface)
        SDL_FreeSurface(p->megaSurface);
    else if (p->animation.enabled) {
        p->animation.enabled = false;
        p->animation.playing = false;
        for (TEXFBO &tex : p->animation.frames)
            shState->texPool().release(tex);
    }
    else
    {
        if (p->lscale > 1)
        {
            TEX::bind(p->gl.tex);
            TEX::setSmooth(false);
        }
        shState->texPool().release(p->gl);
    }

    delete p;
}

/* ARC: total picture memory of all live bitmaps (RGBA, 4 bytes per pixel).
 * bigW/bigH = size of the largest single bitmap. */
void arcBitmapStats(unsigned long long *bytes, int *count,
                    int *bigW, int *bigH)
{
    unsigned long long total = 0;
    int n = 0, bw = 0, bh = 0;
    unsigned long long bigA = 0;
    
    std::lock_guard<std::mutex> lk(g_arcLiveMx);
    for (BitmapPrivate *b : g_arcLiveBitmaps) {
        unsigned long long w, h, frames = 1;
        
        if (b->megaSurface) {
            w = b->megaSurface->w;
            h = b->megaSurface->h;
        } else if (b->animation.enabled) {
            w = b->animation.width;
            h = b->animation.height;
            frames = b->animation.frames.size();
        } else {
            w = b->gl.width;
            h = b->gl.height;
        }
        
        unsigned long long a = w * h;
        total += a * 4ULL * frames;
        ++n;
        
        if (a > bigA) {
            bigA = a;
            bw = (int)w;
            bh = (int)h;
        }
    }
    
    *bytes = total;
    *count = n;
    *bigW = bw;
    *bigH = bh;
}

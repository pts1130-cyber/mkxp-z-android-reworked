/*
** moviebitmap-binding.cpp
**
** Ruby class MovieBitmap: a Theora video decoded on a worker thread and
** shown one frame at a time in a Bitmap, without blocking the game.
**
**   m = MovieBitmap.new("Movies/x.ogv"[, buffer_frames = 8])
**   m.update(sec)  # upload the latest frame with time <= sec; true if a new one
**   m.bitmap / m.width / m.height / m.fps / m.finished?
**   m.dispose / m.disposed?   (dispose also disposes m.bitmap)
**
** Audio streams are decoded by theoraplay but dropped.
*/

#include "binding-types.h"
#include "binding-util.h"
#include "bitmap.h"
#include "debugwriter.h"
#include "exception.h"
#include "filesystem.h"
#include "graphics.h"
#include "sharedstate.h"
#include "theoraplay/theoraplay.h"

#include <SDL_rwops.h>
#include <SDL_timer.h>

#include <stdlib.h>

/* Raised outside the catch block; the copy is freed before raising */
static void movieBitmapRaise(Exception *err)
{
#ifdef RB_METHOD_GUARD
    raiseRbExc(err);
#else
    VALUE msg = rb_str_new2(err->msg.c_str());
    Exception::Type type = err->type;
    delete err;
    raiseRbExc(Exception(type, "%s", RSTRING_PTR(msg)));
#endif
}

#define MB_DEFAULT_BUFFER 8
#define MB_MAX_BUFFER 120
#define MB_OPEN_TIMEOUT_MS 10000

static long mbRead(THEORAPLAY_Io *io, void *buf, long buflen)
{
    SDL_RWops *f = (SDL_RWops *) io->userdata;
    return (long) SDL_RWread(f, buf, 1, buflen);
}

static void mbClose(THEORAPLAY_Io *io)
{
    SDL_RWops *f = (SDL_RWops *) io->userdata;
    SDL_RWclose(f);
    free(io);
}

struct MovieBitmap
{
    /* Read by the decoder thread until THEORAPLAY_stopDecode returns */
    SDL_RWops ops;
    THEORAPLAY_Decoder *decoder;
    const THEORAPLAY_VideoFrame *pending;
    VALUE bitmapObj;
    /* Theora stamps a frame with its end time; times are taken from the first */
    unsigned int baseMs;
    int width, height;
    double fps;
    bool disposed;

    MovieBitmap()
    : decoder(0), pending(0), bitmapObj(Qnil), baseMs(0),
      width(0), height(0), fps(0), disposed(false)
    {}

    ~MovieBitmap()
    {
        stop();
    }

    void stop()
    {
        if (pending)
            THEORAPLAY_freeVideo(pending);
        pending = 0;

        if (decoder)
            THEORAPLAY_stopDecode(decoder);
        decoder = 0;
    }

    void dropAudio()
    {
        const THEORAPLAY_AudioPacket *a;
        while ((a = THEORAPLAY_getAudio(decoder)) != NULL)
            THEORAPLAY_freeAudio(a);
    }

    bool finished()
    {
        if (!decoder)
            return true;

        dropAudio();

        if (pending || THEORAPLAY_availableVideo(decoder) > 0)
            return false;

        return !THEORAPLAY_isDecoding(decoder);
    }
};

struct MovieBitmapOpenHandler : FileSystem::OpenHandler
{
    SDL_RWops *dst;

    MovieBitmapOpenHandler(SDL_RWops &ops) : dst(&ops) {}

    bool tryRead(SDL_RWops &ops, const char *)
    {
        *dst = ops;
        return true;
    }
};

#if RAPI_FULL > 187
DEF_TYPE(MovieBitmap);
#else
DEF_ALLOCFUNC(MovieBitmap);
#endif

static MovieBitmap *movieBitmapGet(VALUE self)
{
#if RAPI_FULL > 187
    MovieBitmap *m = static_cast<MovieBitmap *>(RTYPEDDATA_DATA(self));
#else
    MovieBitmap *m = static_cast<MovieBitmap *>(DATA_PTR(self));
#endif
    if (!m || m->disposed)
        raiseDisposedAccess(self);
    return m;
}

static Bitmap *movieBitmapTarget(MovieBitmap *m)
{
    if (NIL_P(m->bitmapObj))
        return 0;
#if RAPI_FULL > 187
    Bitmap *b = static_cast<Bitmap *>(RTYPEDDATA_DATA(m->bitmapObj));
#else
    Bitmap *b = static_cast<Bitmap *>(DATA_PTR(m->bitmapObj));
#endif
    if (!b || b->isDisposed())
        return 0;
    return b;
}

RB_METHOD(movieBitmapInitialize)
{
    VALUE pathObj, bufObj = Qnil;
    rb_scan_args(argc, argv, "11", &pathObj, &bufObj);
    const char *path = StringValueCStr(pathObj);

    int buffer = NIL_P(bufObj) ? MB_DEFAULT_BUFFER : NUM2INT(bufObj);
    if (buffer < 2)
        buffer = 2;
    if (buffer > MB_MAX_BUFFER)
        buffer = MB_MAX_BUFFER;

#if RAPI_FULL > 187
    if (RTYPEDDATA_DATA(self))
#else
    if (DATA_PTR(self))
#endif
        rb_raise(rb_eRuntimeError, "MovieBitmap already initialized");

    MovieBitmap *m = new MovieBitmap();
    setPrivateData(self, m);

    Exception *err = 0;
    {
        MovieBitmapOpenHandler handler(m->ops);
        try {
            shState->fileSystem().openRead(handler, path);
        } catch (const Exception &e) {
            err = new Exception(e);
        }
    }
    if (err)
        movieBitmapRaise(err);

    THEORAPLAY_Io *io = (THEORAPLAY_Io *) malloc(sizeof(THEORAPLAY_Io));
    if (!io) {
        SDL_RWclose(&m->ops);
        rb_raise(rb_eNoMemError, "MovieBitmap: out of memory");
    }
    io->read = mbRead;
    io->close = mbClose;
    io->userdata = &m->ops;

    /* From here on the decoder (or its failure path) closes the file */
    m->decoder = THEORAPLAY_startDecode(io, (unsigned int) buffer, THEORAPLAY_VIDFMT_RGBA);
    if (!m->decoder)
        rb_raise(rb_eRuntimeError, "MovieBitmap: cannot start decoder for %s", path);

    Uint32 start = SDL_GetTicks();
    while (!THEORAPLAY_isInitialized(m->decoder)) {
        if (!THEORAPLAY_isDecoding(m->decoder) || SDL_GetTicks() - start > MB_OPEN_TIMEOUT_MS) {
            m->stop();
            rb_raise(rb_eRuntimeError, "MovieBitmap: not a valid Ogg/Theora file: %s", path);
        }
        SDL_Delay(1);
    }

    if (!THEORAPLAY_hasVideoStream(m->decoder)) {
        m->stop();
        rb_raise(rb_eRuntimeError, "MovieBitmap: no video stream in %s", path);
    }

    /* Frame size and rate are only known from the first frame */
    while (!(m->pending = THEORAPLAY_getVideo(m->decoder))) {
        m->dropAudio();
        if (!THEORAPLAY_isDecoding(m->decoder) || SDL_GetTicks() - start > MB_OPEN_TIMEOUT_MS) {
            m->stop();
            rb_raise(rb_eRuntimeError, "MovieBitmap: no video frame in %s", path);
        }
        SDL_Delay(1);
    }

    m->width = (int) m->pending->width;
    m->height = (int) m->pending->height;
    m->fps = m->pending->fps;
    m->baseMs = m->pending->playms;

    if (m->width <= 0 || m->height <= 0) {
        m->stop();
        rb_raise(rb_eRuntimeError, "MovieBitmap: bad frame size in %s", path);
    }

    VALUE args[2] = { INT2NUM(m->width), INT2NUM(m->height) };
    VALUE bitmapKlass = rb_const_get(rb_cObject, rb_intern("Bitmap"));
    VALUE bmp = rb_class_new_instance(2, args, bitmapKlass);
    rb_iv_set(self, "bitmap", bmp);
    m->bitmapObj = bmp;

    return self;
}

RB_METHOD(movieBitmapUpdate)
{
    MovieBitmap *m = movieBitmapGet(self);

    VALUE secObj;
    rb_scan_args(argc, argv, "1", &secObj);
    double sec = NUM2DBL(secObj);
    double posMs = sec > 0 ? sec * 1000.0 : 0.0;

    if (!m->decoder)
        return Qfalse;

    m->dropAudio();

    const THEORAPLAY_VideoFrame *show = 0;
    for (;;) {
        if (!m->pending)
            m->pending = THEORAPLAY_getVideo(m->decoder);
        if (!m->pending || (double) m->pending->playms - (double) m->baseMs > posMs)
            break;
        if (show)
            THEORAPLAY_freeVideo(show);
        show = m->pending;
        m->pending = 0;
    }

    if (!show)
        return Qfalse;

    Bitmap *b = movieBitmapTarget(m);
    bool uploaded = false;

    if (b && (int) show->width == b->width() && (int) show->height == b->height()) {
        GFX_LOCK;
        try {
            b->replaceRaw(show->pixels, (int) (show->width * show->height * 4));
            uploaded = true;
        } catch (const Exception &e) {
            Debug() << "MovieBitmap: frame upload failed:" << e.msg;
        }
        GFX_UNLOCK;
    }

    THEORAPLAY_freeVideo(show);

    return rb_bool_new(uploaded);
}

RB_METHOD(movieBitmapBitmap)
{
    RB_UNUSED_PARAM;
    movieBitmapGet(self);
    return rb_iv_get(self, "bitmap");
}

RB_METHOD(movieBitmapWidth)
{
    RB_UNUSED_PARAM;
    return INT2NUM(movieBitmapGet(self)->width);
}

RB_METHOD(movieBitmapHeight)
{
    RB_UNUSED_PARAM;
    return INT2NUM(movieBitmapGet(self)->height);
}

RB_METHOD(movieBitmapFps)
{
    RB_UNUSED_PARAM;
    return rb_float_new(movieBitmapGet(self)->fps);
}

RB_METHOD(movieBitmapFinished)
{
    RB_UNUSED_PARAM;
    return rb_bool_new(movieBitmapGet(self)->finished());
}

RB_METHOD(movieBitmapDispose)
{
    RB_UNUSED_PARAM;
#if RAPI_FULL > 187
    MovieBitmap *m = static_cast<MovieBitmap *>(RTYPEDDATA_DATA(self));
#else
    MovieBitmap *m = static_cast<MovieBitmap *>(DATA_PTR(self));
#endif
    if (!m || m->disposed)
        return Qnil;

    m->disposed = true;
    m->stop();

    VALUE bmp = m->bitmapObj;
    bool live = movieBitmapTarget(m) != 0;
    m->bitmapObj = Qnil;
    if (live)
        rb_funcall(bmp, rb_intern("dispose"), 0);

    return Qnil;
}

RB_METHOD(movieBitmapIsDisposed)
{
    RB_UNUSED_PARAM;
#if RAPI_FULL > 187
    MovieBitmap *m = static_cast<MovieBitmap *>(RTYPEDDATA_DATA(self));
#else
    MovieBitmap *m = static_cast<MovieBitmap *>(DATA_PTR(self));
#endif
    return rb_bool_new(!m || m->disposed);
}

void movieBitmapBindingInit()
{
    VALUE klass = rb_define_class("MovieBitmap", rb_cObject);
#if RAPI_FULL > 187
    rb_define_alloc_func(klass, classAllocate<&MovieBitmapType>);
#else
    rb_define_alloc_func(klass, MovieBitmapAllocate);
#endif

    _rb_define_method(klass, "initialize", movieBitmapInitialize);
    _rb_define_method(klass, "update", movieBitmapUpdate);
    _rb_define_method(klass, "bitmap", movieBitmapBitmap);
    _rb_define_method(klass, "width", movieBitmapWidth);
    _rb_define_method(klass, "height", movieBitmapHeight);
    _rb_define_method(klass, "fps", movieBitmapFps);
    _rb_define_method(klass, "finished?", movieBitmapFinished);
    _rb_define_method(klass, "dispose", movieBitmapDispose);
    _rb_define_method(klass, "disposed?", movieBitmapIsDisposed);
}

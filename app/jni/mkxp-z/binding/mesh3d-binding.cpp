/*
** mesh3d-binding.cpp
**
** Ruby class Mesh3D.
**
**   m = Mesh3D.new
**   m.vertices = data      # packed "f*" String or Array, 9 floats a vertex:
**                          # x y z u v r g b a (v = 0 is the picture's top)
**   m.add_group(bitmap_or_nil, first, count[, wrap_s = 1, wrap_t = 1,
**               alpha = 1, smooth = false])   # wrap 0 clamp 1 repeat 2 mirror
**                          # alpha 0 opaque 1 cutout 2 blend 3 add 4 subtract
**                          # (subtract: target rgb - rgb * a, target alpha kept)
**   m.group_visible(i, bool) / m.clear_groups
**   m.eye_fade = [x, y, z, near, far] or nil   # mesh space; alpha fades in
**                          # from near to far distance from the eye point
**   m.render(target_bitmap, mvp[, clear_color, tint, add, keep_depth])
**                          # mvp: 16 floats column major; clear_color: Color,
**                          # [r,g,b,a] 0..255 or nil (keep the picture);
**                          # tint: [r,g,b(,a)] multipliers; add: [r,g,b] 0..255
**   m.points = data        # 10 floats a point, at most MAX_POINTS: x y z half_w half_h
**                          # u0 u1 v0 v1 strength; replaces the vertices
**   m.render_points(target_bitmap, mvp, group, right, draws[, keep_depth])
**                          # quads turned to the camera: right = [x, y, z] world
**                          # direction of their width, height is +y; draws: 9 floats
**                          # each: first count, move x y z, multiplier r g b a
**   Mesh3D.opaque_pass(bitmap) { ... }   # several renders into one picture that is
**                          # opaque all over: no alpha conversion between them
**   Mesh3D.camera(eye, target, fov_y, aspect, near, far)  -> 16 floats
**   Mesh3D.model(mvp, x, y, z[, scale, rot_y_deg]) -> 16 floats
**   Mesh3D.project(mvp, x, y, z, width, height) -> [px, py, depth, px_per_unit] or nil
**   Mesh3D.available?
*/

#include "binding-types.h"
#include "binding-util.h"
#include "disposable-binding.h"
#include "mesh3d.h"
#include "bitmap.h"
#include "etc.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef RB_METHOD_GUARD
#define M3_METHOD(name) RB_METHOD_GUARD(name)
#define M3_METHOD_END RB_METHOD_GUARD_END
#else
#define M3_METHOD(name) RB_METHOD(name)
#define M3_METHOD_END
#endif

#if RAPI_FULL > 187
DEF_TYPE(Mesh3D);
#else
DEF_ALLOCFUNC(Mesh3D);
#endif

/* Floats from a packed String or a flat/nested Array; result kept alive by the caller */
static VALUE mesh3dFloats(VALUE data, int stride, long maxCount, const float **out, long *count)
{
  *out = 0;
  *count = 0;

  if (NIL_P(data))
    return Qnil;

  if (RB_TYPE_P(data, RUBY_T_STRING)) {
    long n = RSTRING_LEN(data) / (long) (sizeof(float) * stride);
    if (n > maxCount)
      n = maxCount;

    VALUE buf = rb_str_new(RSTRING_PTR(data), n * (long) sizeof(float) * stride);
    *out = (const float *) RSTRING_PTR(buf);
    *count = n;
    return buf;
  }

  data = rb_Array(data);
  long len = RARRAY_LEN(data);
  bool nested = len > 0 && RB_TYPE_P(rb_ary_entry(data, 0), RUBY_T_ARRAY);
  long n = nested ? len : len / stride;
  if (n > maxCount)
    n = maxCount;

  VALUE buf = rb_str_new(0, n * (long) sizeof(float) * stride);
  float *dst = (float *) RSTRING_PTR(buf);

  for (long i = 0; i < n; ++i) {
    if (nested) {
      VALUE row = rb_Array(rb_ary_entry(data, i));
      long rl = RARRAY_LEN(row);
      for (int k = 0; k < stride; ++k)
        dst[i * stride + k] = (k < rl) ? (float) NUM2DBL(rb_ary_entry(row, k)) : 0.0f;
    } else {
      for (int k = 0; k < stride; ++k)
        dst[i * stride + k] = (float) NUM2DBL(rb_ary_entry(data, i * stride + k));
    }
  }

  *out = dst;
  *count = n;
  return buf;
}

static void mesh3dMatrix(VALUE v, float *out)
{
  const float *m = 0;
  long n = 0;
  VALUE keep = mesh3dFloats(v, 16, 1, &m, &n);
  if (n != 1)
    rb_raise(rb_eArgError, "matrix needs 16 numbers");
  memcpy(out, m, sizeof(float) * 16);
  RB_GC_GUARD(keep);
}

/* Color, or Array of numbers in 0..255 (missing ones = def) */
static void mesh3dColor(VALUE v, float *out, int n, float def, float scale)
{
  for (int i = 0; i < n; ++i)
    out[i] = def;

  if (NIL_P(v))
    return;

  if (rb_obj_is_kind_of(v, rb_const_get(rb_cObject, rb_intern("Color")))) {
    out[0] = (float) NUM2DBL(rb_funcall(v, rb_intern("red"), 0)) / 255.0f;
    if (n > 1) out[1] = (float) NUM2DBL(rb_funcall(v, rb_intern("green"), 0)) / 255.0f;
    if (n > 2) out[2] = (float) NUM2DBL(rb_funcall(v, rb_intern("blue"), 0)) / 255.0f;
    if (n > 3) out[3] = (float) NUM2DBL(rb_funcall(v, rb_intern("alpha"), 0)) / 255.0f;
    return;
  }

  VALUE a = rb_Array(v);
  long len = RARRAY_LEN(a);
  for (int i = 0; i < n && i < len; ++i)
    out[i] = (float) NUM2DBL(rb_ary_entry(a, i)) / scale;
}

static void mesh3dVec3(VALUE v, float *out)
{
  VALUE a = rb_Array(v);
  if (RARRAY_LEN(a) < 3)
    rb_raise(rb_eArgError, "need [x, y, z]");
  for (int i = 0; i < 3; ++i)
    out[i] = (float) NUM2DBL(rb_ary_entry(a, i));
}

M3_METHOD(mesh3dInitialize) {
  RB_UNUSED_PARAM;

  Mesh3D *m = 0;
  GFX_LOCK;
  m = new Mesh3D();
  GFX_UNLOCK;

  setPrivateData(self, m);
  rb_iv_set(self, "@__groups", rb_ary_new());

  return self;
}
M3_METHOD_END

M3_METHOD(mesh3dSetVertices) {
  rb_check_argc(argc, 1);

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  const float *data = 0;
  long n = 0;
  VALUE keep = mesh3dFloats(argv[0], Mesh3D::VertexFloats, Mesh3D::MaxVertices, &data, &n);

  int count = 0;
  GFX_GUARD_EXC(count = m->setVertices(data, (int) n);)

  RB_GC_GUARD(keep);
  return rb_fix_new(count);
}
M3_METHOD_END

M3_METHOD(mesh3dVertexCount) {
  RB_UNUSED_PARAM;

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  int v = 0;
  GFX_GUARD_EXC(v = m->getVertexCount();)

  return rb_fix_new(v);
}
M3_METHOD_END

M3_METHOD(mesh3dAddGroup) {
  VALUE bmpV, firstV, countV, wsV, wtV, alphaV, smoothV;
  rb_scan_args(argc, argv, "34", &bmpV, &firstV, &countV, &wsV, &wtV, &alphaV, &smoothV);

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  Bitmap *b = NIL_P(bmpV) ? 0 : getPrivateDataCheck<Bitmap>(bmpV, BitmapType);
  int ws = NIL_P(wsV) ? Mesh3D::WrapRepeat : NUM2INT(wsV);
  int wt = NIL_P(wtV) ? Mesh3D::WrapRepeat : NUM2INT(wtV);
  int alpha = NIL_P(alphaV) ? Mesh3D::AlphaCutout : NUM2INT(alphaV);
  bool smooth = RTEST(smoothV);

  int idx = 0;
  GFX_GUARD_EXC(idx = m->addGroup(b, NUM2INT(firstV), NUM2INT(countV), ws, wt, alpha, smooth);)

  /* The pictures stay referenced while the mesh uses them */
  rb_ary_push(rb_iv_get(self, "@__groups"), bmpV);

  return rb_fix_new(idx);
}
M3_METHOD_END

M3_METHOD(mesh3dClearGroups) {
  RB_UNUSED_PARAM;

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  GFX_GUARD_EXC(m->clearGroups();)
  rb_iv_set(self, "@__groups", rb_ary_new());

  return Qnil;
}
M3_METHOD_END

M3_METHOD(mesh3dGroupCount) {
  RB_UNUSED_PARAM;

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  int v = 0;
  GFX_GUARD_EXC(v = m->getGroupCount();)

  return rb_fix_new(v);
}
M3_METHOD_END

M3_METHOD(mesh3dGroupVisible) {
  rb_check_argc(argc, 2);

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  GFX_GUARD_EXC(m->setGroupVisible(NUM2INT(argv[0]), RTEST(argv[1]));)

  return argv[1];
}
M3_METHOD_END

M3_METHOD(mesh3dSetEyeFade) {
  rb_check_argc(argc, 1);

  Mesh3D *m = getPrivateData<Mesh3D>(self);
  VALUE v = argv[0];

  if (NIL_P(v)) {
    GFX_GUARD_EXC(m->setEyeFade(0);)
    return v;
  }
  Check_Type(v, T_ARRAY);
  if (RARRAY_LEN(v) < 5)
    rb_raise(rb_eArgError, "eye_fade needs [x, y, z, near, far]");
  float f[5];
  for (int i = 0; i < 5; i++)
    f[i] = (float) NUM2DBL(rb_ary_entry(v, i));
  GFX_GUARD_EXC(m->setEyeFade(f);)

  return v;
}
M3_METHOD_END

M3_METHOD(mesh3dRender) {
  VALUE targetV, mvpV, clearV, tintV, addV, keepV;
  rb_scan_args(argc, argv, "24", &targetV, &mvpV, &clearV, &tintV, &addV, &keepV);

  Mesh3D *m = getPrivateData<Mesh3D>(self);
  Bitmap *target = getPrivateDataCheck<Bitmap>(targetV, BitmapType);

  float mvp[16];
  mesh3dMatrix(mvpV, mvp);

  float clear[4], tint[4], add[3];
  mesh3dColor(clearV, clear, 4, 0.0f, 255.0f);
  if (!NIL_P(clearV) && !rb_obj_is_kind_of(clearV, rb_const_get(rb_cObject, rb_intern("Color")))
      && RARRAY_LEN(rb_Array(clearV)) < 4)
    clear[3] = 1.0f;
  mesh3dColor(tintV, tint, 4, 1.0f, 1.0f);
  mesh3dColor(addV, add, 3, 0.0f, 255.0f);

  GFX_GUARD_EXC(m->render(target, mvp, NIL_P(clearV) ? 0 : clear, tint, add, RTEST(keepV));)

  return Qnil;
}
M3_METHOD_END

M3_METHOD(mesh3dSetPoints) {
  rb_check_argc(argc, 1);

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  const float *data = 0;
  long n = 0;
  VALUE keep = mesh3dFloats(argv[0], Mesh3D::PointFloats, Mesh3D::MaxPoints, &data, &n);

  int count = 0;
  GFX_GUARD_EXC(count = m->setPoints(data, (int) n);)

  RB_GC_GUARD(keep);
  return rb_fix_new(count);
}
M3_METHOD_END

M3_METHOD(mesh3dPointCount) {
  RB_UNUSED_PARAM;

  Mesh3D *m = getPrivateData<Mesh3D>(self);

  int v = 0;
  GFX_GUARD_EXC(v = m->getPointCount();)

  return rb_fix_new(v);
}
M3_METHOD_END

M3_METHOD(mesh3dRenderPoints) {
  VALUE targetV, mvpV, groupV, rightV, drawsV, keepV;
  rb_scan_args(argc, argv, "51", &targetV, &mvpV, &groupV, &rightV, &drawsV, &keepV);

  Mesh3D *m = getPrivateData<Mesh3D>(self);
  Bitmap *target = getPrivateDataCheck<Bitmap>(targetV, BitmapType);

  float mvp[16], right[3];
  mesh3dMatrix(mvpV, mvp);
  mesh3dVec3(rightV, right);
  const int group = NUM2INT(groupV);

  const float *draws = 0;
  long n = 0;
  VALUE keep = mesh3dFloats(drawsV, Mesh3D::PointDrawFloats, 4096, &draws, &n);

  GFX_GUARD_EXC(m->renderPoints(target, mvp, group, right, draws, (int) n, RTEST(keepV));)

  RB_GC_GUARD(keep);
  return Qnil;
}
M3_METHOD_END

static VALUE mesh3dPassEnd(VALUE) {
  GFX_LOCK;
  Mesh3D::endPass();
  GFX_UNLOCK;
  return Qnil;
}

M3_METHOD(mesh3dOpaquePass) {
  RB_UNUSED_PARAM;
  rb_check_argc(argc, 1);
  rb_need_block();

  VALUE targetV = argv[0];
  Bitmap *target = getPrivateDataCheck<Bitmap>(targetV, BitmapType);
  GFX_GUARD_EXC(Mesh3D::beginPass(target);)

  VALUE ret = rb_ensure(rb_yield, targetV, mesh3dPassEnd, Qnil);
  RB_GC_GUARD(targetV);
  return ret;
}
M3_METHOD_END

M3_METHOD(mesh3dAvailable) {
  RB_UNUSED_PARAM;

  bool v = false;
  GFX_GUARD_EXC(v = Mesh3D::available();)

  return rb_bool_new(v);
}
M3_METHOD_END

RB_METHOD(mesh3dCamera) {
  RB_UNUSED_PARAM;

  VALUE eyeV, targetV, fovV, aspectV, nearV, farV;
  rb_scan_args(argc, argv, "33", &eyeV, &targetV, &fovV, &aspectV, &nearV, &farV);

  float eye[3], target[3], out[16];
  mesh3dVec3(eyeV, eye);
  mesh3dVec3(targetV, target);

  float aspect = NIL_P(aspectV) ? 682.0f / 384.0f : (float) NUM2DBL(aspectV);
  float zn = NIL_P(nearV) ? 0.1f : (float) NUM2DBL(nearV);
  float zf = NIL_P(farV) ? 1000.0f : (float) NUM2DBL(farV);

  Mesh3D::cameraMatrix(eye, target, (float) NUM2DBL(fovV), aspect, zn, zf, out);

  VALUE ary = rb_ary_new2(16);
  for (int i = 0; i < 16; ++i)
    rb_ary_push(ary, rb_float_new(out[i]));

  return ary;
}

RB_METHOD(mesh3dModel) {
  RB_UNUSED_PARAM;

  VALUE mvpV, txV, tyV, tzV, sV, rotV;
  rb_scan_args(argc, argv, "42", &mvpV, &txV, &tyV, &tzV, &sV, &rotV);

  float mvp[16], out[16];
  mesh3dMatrix(mvpV, mvp);

  Mesh3D::modelMatrix(mvp, (float) NUM2DBL(txV), (float) NUM2DBL(tyV), (float) NUM2DBL(tzV),
                      NIL_P(sV) ? 1.0f : (float) NUM2DBL(sV),
                      NIL_P(rotV) ? 0.0f : (float) NUM2DBL(rotV), out);

  VALUE ary = rb_ary_new2(16);
  for (int i = 0; i < 16; ++i)
    rb_ary_push(ary, rb_float_new(out[i]));

  return ary;
}

RB_METHOD(mesh3dProject) {
  RB_UNUSED_PARAM;

  rb_check_argc(argc, 6);

  float mvp[16], out[4];
  mesh3dMatrix(argv[0], mvp);

  if (!Mesh3D::project(mvp, (float) NUM2DBL(argv[1]), (float) NUM2DBL(argv[2]),
                       (float) NUM2DBL(argv[3]), NUM2INT(argv[4]), NUM2INT(argv[5]), out))
    return Qnil;

  VALUE ary = rb_ary_new2(4);
  for (int i = 0; i < 4; ++i)
    rb_ary_push(ary, rb_float_new(out[i]));

  return ary;
}

void mesh3dBindingInit() {
  VALUE klass = rb_define_class("Mesh3D", rb_cObject);
#if RAPI_FULL > 187
  rb_define_alloc_func(klass, classAllocate<&Mesh3DType>);
#else
  rb_define_alloc_func(klass, Mesh3DAllocate);
#endif

  disposableBindingInit<Mesh3D>(klass);

  _rb_define_method(klass, "initialize", mesh3dInitialize);
  _rb_define_method(klass, "vertices=", mesh3dSetVertices);
  _rb_define_method(klass, "set_vertices", mesh3dSetVertices);
  _rb_define_method(klass, "vertex_count", mesh3dVertexCount);
  _rb_define_method(klass, "add_group", mesh3dAddGroup);
  _rb_define_method(klass, "clear_groups", mesh3dClearGroups);
  _rb_define_method(klass, "group_count", mesh3dGroupCount);
  _rb_define_method(klass, "group_visible", mesh3dGroupVisible);
  _rb_define_method(klass, "eye_fade=", mesh3dSetEyeFade);
  _rb_define_method(klass, "render", mesh3dRender);
  _rb_define_method(klass, "points=", mesh3dSetPoints);
  _rb_define_method(klass, "point_count", mesh3dPointCount);
  _rb_define_method(klass, "render_points", mesh3dRenderPoints);

  rb_define_class_method(klass, "available?", mesh3dAvailable);
  rb_define_class_method(klass, "opaque_pass", mesh3dOpaquePass);
  rb_define_class_method(klass, "camera", mesh3dCamera);
  rb_define_class_method(klass, "model", mesh3dModel);
  rb_define_class_method(klass, "project", mesh3dProject);

  rb_define_const(klass, "VERTEX_FLOATS", INT2FIX(Mesh3D::VertexFloats));
  rb_define_const(klass, "MAX_VERTICES", INT2FIX(Mesh3D::MaxVertices));
  rb_define_const(klass, "MAX_POINTS", INT2FIX(Mesh3D::MaxPoints));
}

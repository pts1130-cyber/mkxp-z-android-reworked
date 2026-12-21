// Tera body material map builder (port of build.py make_map). C++17, no dependencies.
// Output: (h*k) x (w*k) RGBA8. R = facet level, G,B = facet normal xy, A = blend weight.
#pragma once
#include <cstdint>
#include <string>

namespace tmap {

struct Params {
  // values mirror build.py P.get(...) defaults; NaN-free
  bool hash_mix = false;
  bool tri_check = false; float tri_lo = 0.5f, tri_hi = 2.0f;
  int hole_na = 12, hole_nb = 3;
  bool hole_grow = false;         // rejected triangles' body pixels take the nearest kept facet through the body
  double shade_w = 0.9, tilt = 0.45, smooth_n = 0.0;
  bool broad_fast = false;        // float32 sums for the body-scale blur (not bit-exact, ~2x faster)
  double broad = 0.0, broad_gain = 0.8, broad_tilt = 0.15, facet_n = 0.0;
  double thick_blur = 2.0, lx = -0.6, ly = -0.7;
  double facet = 0.0, facet_pow = 2.5, lam = 0.25;
  double base = 0.0, thick = 0.0, thick_pow = 1.4, thick_facet = 0.7;
  double accent = 0.0, accent_v = 0.0;
  double white_frac = 0.0, white_lev = 1.0, white_comp = 0.0;
  double keep_small = 0.0, keep_w = 0.1;
  double dark_frac = 0.0, dark_lev = 0.12, dark_w = 1.0, thin = 0.0;   // thin: no dark facet within thin*k px of the outline
  double keep_upper = 0.0;         // > 0: keep_small spots only in the top keep_upper of the body rows
  double edge = 0.0, edge_frac = 0.4;
  double rim = 0.0, rim_w = 0.0, rim_min = 0.35;
  double lum_base = 0.0, lum_ratio = 0.0;
  double outline_comp = 0.0, outline_rim = 0.0, line_floor = -9.0;
  double inner_comp = 0.0, inner_lum = 0.22;
  double keep_sat = 0.0;
  int keep_main = 1;               // 1 = True, 0 = False, 2 = 'area'
  bool has_main_hf = false; double main_h = 0.0, main_frac = 0.0; bool main_none = false;
  double main_frac0 = 0.55, main_frac_w = 0.13;
  bool has_a_lo = false; double a_lo = 0.0, a_pow = 1.0;
};

// parse "key v1 v2 ..." lines (export_mesh.py .par format)
bool parse_params(const std::string& text, Params& P);

struct Timing { double fill = 0, normals = 0, holes = 0, stats = 0, broad = 0, thick = 0, colour = 0, rim = 0, out = 0; };

// rgba: one frame, w x h, 1x. p0: frame-0 vertices (nv x 2, k-scale px). tri: nt x 3.
// v: this frame's vertices (nv x 2). out: (h*k)*(w*k)*4 bytes. ids_out (optional): (h*k)*(w*k).
// tri_ok (optional): bit i = triangle i passes the area check for this frame (precomputed from float positions,
// so positions may be stored at 1/16 px). When null the check runs here on p0/v.
// returns 0 on success.
int build(const uint8_t* rgba, int w, int h, int k, int nv, const float* p0, int nt, const int32_t* tri,
          const float* v, uint32_t sid, const Params& P, uint8_t* out, int32_t* ids_out = nullptr, Timing* tm = nullptr,
          const uint8_t* tri_ok = nullptr);

// helpers exposed for checks
void resize_linear_f32(const float* src, int w, int h, int k, float* dst);
void gauss_f32(float* a, int w, int h, double sigma);
void gauss_f64(double* a, int w, int h, double sigma);
void edt(const uint8_t* m, int w, int h, double* out);
// a triangle keeps its shape from frame 0 (p) to this frame (q): not flipped and stretched / squeezed along no axis past hi / lo
bool shape_ok(const double* p, const double* q, double lo, double hi);
void fill_tris(const float* v, int nt, const int32_t* tri, const uint8_t* ok, int W, int H, int32_t* ids);
void rgb2hsv8(const uint8_t* rgb, int stride, int n, uint8_t* hsv);
double hmix(uint32_t a, uint32_t b, uint32_t c);

}  // namespace tmap

#ifdef _WIN32
#define TMAP_EXPORT __declspec(dllexport)
#else
#define TMAP_EXPORT __attribute__((visibility("default")))
#endif
#define TMAP_VERSION 13

// C ABI (MiniFFI: integers and pointers only, <= 10 args; returns are numbers)
// ip = int32[8] {buf_w, h, frame_w, k, sid, frame, src_x, flags}: rgba = buf_w x h pixels holding the frame at x = src_x
// (src_x < 0: frame * frame_w), flags bit0 = rgba is BGRA (Bitmap#raw_data order); tmv = .tmv with zlib part inflated;
// par = params text; out = (h*k)*(frame_w*k)*4 bytes. Errors are positive codes (11..19), 0 = ok.
extern "C" {
TMAP_EXPORT int tmap_version(void);  // TMAP_VERSION
TMAP_EXPORT int tmap_frame(const int32_t* ip, const uint8_t* rgba, const uint8_t* tmv, const char* par, uint8_t* out);
TMAP_EXPORT intptr_t tmap_job_new(const int32_t* ip, const uint8_t* rgba, const uint8_t* tmv, const char* par);  // 0 = bad input
TMAP_EXPORT int tmap_job_step(intptr_t job, int budget_us);   // 1 done, 0 more work, >= 11 error
TMAP_EXPORT int tmap_job_take(intptr_t job, uint8_t* out);    // after step returned 1
TMAP_EXPORT void tmap_job_free(intptr_t job);
// crc32 of the pixels in RGBA order with fully transparent pixels as 0 (picture key); ip = int32[2] {npx, flags}, io = uint32 seed in / crc out
TMAP_EXPORT int tmap_hash(const uint8_t* rgba, const int32_t* ip, uint32_t* io);
// v3: vertex tracks (.tmv) for a picture the pack does not have, worked out on background threads.
// ip = int32[8] {frame_w, frame_h, nf, k, flags (bit0 BGRA), threads (0 = cores-1, at most 3), 0, 0};
// rgba = the nf frames one after another (copied). Handles are small positive ints (0 = refused).
TMAP_EXPORT int tmap_batch_new(const int32_t* ip, const uint8_t* rgba);
TMAP_EXPORT int tmap_batch_poll(int batch, int32_t* io);   // 0 running, 1 done, >= 11 error; io int32[4] {done, nf, bytes, state}
TMAP_EXPORT int tmap_batch_take(int batch, uint8_t* out);  // .tmv, zlib part not applied (io[2] bytes)
TMAP_EXPORT int tmap_batch_free(int batch);                // cancels if still running
// v5: a whole body map (every frame's map, eye cut, body crop, frame-0 centre, atlas pack) on background threads,
// read from / written to a disk cache file. ip = int32[12] {frame_w, frame_h, nf, k, sid, threads (0 = cores-2, phones at most 4),
// tmv_len, eyes_len, grad*1e6, lr*1000, urgent, 0}; tmv/par/eyes copied; path = cache file (UTF-8, may be null/empty = no cache).
// Then tmap_map_add every frame (RGBA fw*fh*4, copied), tmap_map_go. Result blob (see tmap.cpp) read with tmap_map_read.
TMAP_EXPORT int tmap_map_new(const int32_t* ip, const uint8_t* tmv, const char* par, const uint8_t* eyes, const char* path);
TMAP_EXPORT int tmap_map_add(int map, int frame, const uint8_t* rgba);
TMAP_EXPORT int tmap_map_go(int map);
TMAP_EXPORT int tmap_map_poll(int map, int32_t* io);  // 0 running, 1 done, >= 11 error; io int32[4] {frames done, nf, blob bytes, from cache}
TMAP_EXPORT int tmap_map_read(int map, int off, int len, uint8_t* out);
TMAP_EXPORT int tmap_map_free(int map);               // cancels if still running
// v10: the shown frame first (tmap_map_start before go), frames' own maps readable as soon as built (before the passes
// over all frames); those passes run per frame on all workers (threads 0 = cores-2, at most 4 on Android). Blob and
// cache bytes as v9 (cache header keeps 9)
TMAP_EXPORT int tmap_map_start(int map, int frame);
TMAP_EXPORT int tmap_map_ready(int map, uint8_t* out);           // nf bytes, 1 = frame readable with tmap_map_cell
TMAP_EXPORT int tmap_map_cell(int map, int frame, int32_t* io);  // io int32[14], 14 not built yet, 15 gone (wait for the blob)
TMAP_EXPORT int tmap_map_cell_read(int map, int frame, int kind, uint8_t* out);  // kind 0 map, 1 facet, 2 aux
// v12: triangle check on both axes of the frame-0 to frame change (not area alone); par "hole_grow 1"
// v12: map flags bit1 = glass maps (facet atlases hold each pixel's offset to frame 0, 1/16 sprite px big-endian + 32768)
// v13: map flags bit2 (with bits 0 and 1) = glass maps only: per frame the aux values (G = 255 where the glass shader keeps the
// body: sprite alpha > 0 and no eye bit, else 0) and the frame-0 offsets at sprite px (the v12 facet atlas bytes at map px
// (k x, k y)) over the aux box; no frame maps, no disk cache, no blob. All frames' aux values first (shown frame, then
// playback order), then the offsets every 4th frame, every 2nd, the rest. tmap_map_ready bytes: bit0 aux, bit1 offsets;
// tmap_map_cell io[6..11] = aux box (rows, crop, median 0 / count -1); tmap_map_cell_read kind 2 aux, kind 1 offsets (aux box size)
TMAP_EXPORT int tm_glass(const uint8_t* tmv, int len, const uint8_t* rgba, int fw, int fh, int f, float* out);
// v11: sprite sheet read (PNG decode, frame cut, picture key, frame-0 brightness spread) on a worker, frames handed to a map
TMAP_EXPORT int tmap_prep_new(const int32_t* ip, const char* path, const int32_t* tab, const double* lut);
TMAP_EXPORT int tmap_prep_poll(int prep, uint8_t* out);           // 0 running, 1 done, >= 11 error; out int32[4]
TMAP_EXPORT int tmap_prep_lum(int prep, uint8_t* out);
TMAP_EXPORT int tmap_prep_frame(int prep, int frame, uint8_t* out);
TMAP_EXPORT int tmap_map_take(int map, int prep);                 // instead of tmap_map_add for every frame
TMAP_EXPORT int tmap_prep_free(int prep);
}

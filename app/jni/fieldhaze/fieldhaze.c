/* fieldhaze — 3D 필드 아지랑이 고리의 둘레 칸별 세기(덩이 합)를 계산해 정점 알파에 바로 씀.
 * 루비 쪽(ARCAtmos3D::Terrain#haze_env)과 같은 식. */
#include <math.h>
#include <stdint.h>

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif

#define FIELDHAZE_VERSION 1
#define MAX_SEGS 4096

EXPORT long fieldhaze_version(void) { return FIELDHAZE_VERSION; }

/* cfg(double): t, base, width, rise, fall, k, segs, bursts, slots
 * bursts(double): t0, 각, 세기 × bursts / nf(double): segs+1 / slots(int32): 정점 배열 자리, 칸 × slots
 * rows(float): 정점 배열(9 float 한 점) — 알파 자리만 덮어씀. 돌려줌: 쓴 칸 수, 잘못된 입력이면 -1 */
EXPORT long fieldhaze_env(const double *cfg, const double *bursts, const double *nf, const int32_t *slots, float *rows) {
  static double env[MAX_SEGS + 1];
  const double two_pi = 2.0 * M_PI;
  double t = cfg[0], base = cfg[1], w = cfg[2], rise = cfg[3], fall = cfg[4], k = cfg[5];
  int ns = (int)cfg[6], nb = (int)cfg[7], nsl = (int)cfg[8];
  int i, j, span;
  if (ns <= 0 || ns > MAX_SEGS || nb < 0 || nsl < 0) return -1;
  for (j = 0; j < ns; j++) env[j] = base;
  span = (int)ceil(3.0 * w * ns / two_pi);
  for (i = 0; i < nb; i++) {
    double tau = t - bursts[i * 3], amp = bursts[i * 3 + 2], e, c;
    int j0, j1;
    if (tau <= 0.0) continue;
    e = tau < rise ? tau / rise : 1.0 - ((tau - rise) / fall);
    e = amp * e * e * (3.0 - (2.0 * e));
    c = bursts[i * 3 + 1] * ns / two_pi;
    j0 = (int)floor(c - span);
    j1 = (int)ceil(c + span);
    for (j = j0; j <= j1; j++) {
      double d = (j - c) * two_pi / ns, q = d / w;
      int m = j % ns;
      if (m < 0) m += ns;
      env[m] += e * exp(-(q * q));
    }
  }
  env[ns] = env[0];
  for (i = 0; i < nsl; i++) {
    int at = slots[i * 2], col = slots[i * 2 + 1];
    rows[at] = (float)(nf[col] * env[col] * k);
  }
  return nsl;
}

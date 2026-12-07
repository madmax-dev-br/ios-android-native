// The simd library's exported functions (simd/math.h, simd/extern.h; libsystem_m), ported from the ios-browser-lab's
// libsystem/simd.js:
//  * the identity matrices matrix_identity_<t>NxN (data);
//  * the matrix inverses __invert_f2..d4: the adjugate over the determinant, each operation rounded in the matrix's
//    precision (Apple's own elimination order is not published; the lab's bounds hold);
//  * the vector math _simd_<f>_f4 / _d2 and the older __sin_f4 / __cos_f4 / __sin_d2 / __cos_d2: each lane is the
//    device's scalar function of the same name; a NaN lane is the default NaN, as Apple's answers.
// Arguments as the AAPCS64 passes them, which the compiler does here for the same C types: a vector or a homogeneous
// aggregate of up to four short vectors in v0..v7, larger ones by reference. The geometric predicates (_simd_orient_*,
// _simd_incircle_*, _simd_insphere_*) are not provided: they fail by name.
#include "runtime.h"
#include <math.h>
#include <string.h>
#pragma clang fp contract(off)

typedef float f2 __attribute__((ext_vector_type(2)));
typedef float f3 __attribute__((ext_vector_type(3)));
typedef float f4 __attribute__((ext_vector_type(4)));
typedef double d2 __attribute__((ext_vector_type(2)));
typedef double d3 __attribute__((ext_vector_type(3)));
typedef double d4 __attribute__((ext_vector_type(4)));
typedef struct { f2 c[2]; } f2x2; typedef struct { f3 c[3]; } f3x3; typedef struct { f4 c[4]; } f4x4;
typedef struct { d2 c[2]; } d2x2; typedef struct { d3 c[3]; } d3x3; typedef struct { d4 c[4]; } d4x4;

// ---- identity matrices: N columns of the N-lane vector (the 3-lane one takes the 4-lane size)
static f2x2 g_id_f2 = { { { 1, 0 }, { 0, 1 } } };
static f3x3 g_id_f3 = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static f4x4 g_id_f4 = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } } };
static d2x2 g_id_d2 = { { { 1, 0 }, { 0, 1 } } };
static d3x3 g_id_d3 = { { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };
static d4x4 g_id_d4 = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } } };
static uint16_t g_id_h2[2][2] = { { 0x3c00, 0 }, { 0, 0x3c00 } }, g_id_h3[3][4] = { { 0x3c00 }, { 0, 0x3c00 }, { 0, 0, 0x3c00 } },
                g_id_h4[4][4] = { { 0x3c00 }, { 0, 0x3c00 }, { 0, 0, 0x3c00 }, { 0, 0, 0, 0x3c00 } };

// ---- inverses. det of an n x n matrix a[row][col] by expansion along the first row, each step rounded (T's precision);
// inverse[col k][row r] = cofactor(k, r) / det, as the lab's
#define INVERSE(T, NAME)                                                                                                  \
  static T NAME##_det(int n, const T *a) {                                                                                \
    if (n == 1) return a[0];                                                                                              \
    if (n == 2) { T x = a[0] * a[3]; T y = a[1] * a[2]; return x - y; }                                                  \
    T s = 0;                                                                                                              \
    for (int j = 0; j < n; j++) {                                                                                         \
      T sub[9]; int k = 0;                                                                                                \
      for (int r = 1; r < n; r++) for (int c = 0; c < n; c++) if (c != j) sub[k++] = a[r * n + c];                       \
      T v = a[j] * NAME##_det(n - 1, sub); T t = (j % 2 ? -1 : 1) * v; s = s + t;                                         \
    }                                                                                                                     \
    return s;                                                                                                             \
  }                                                                                                                       \
  static void NAME##_inv(int n, const T *a, T *out) {   /* a and out row-major [row][col] */                              \
    T det = NAME##_det(n, a); T inv = (T)1 / det;                                                                         \
    for (int k = 0; k < n; k++) for (int r = 0; r < n; r++) {                                                             \
      T sub[9]; int m = 0;                                                                                                \
      for (int i = 0; i < n; i++) if (i != k) for (int j = 0; j < n; j++) if (j != r) sub[m++] = a[i * n + j];          \
      T minor = NAME##_det(n - 1, sub); T cof = ((r + k) % 2 ? -1 : 1) * minor;                                           \
      out[r * n + k] = cof * inv;                                                                                         \
    }                                                                                                                     \
  }
INVERSE(float, fl)
INVERSE(double, db)
#define INVERT_FN(FN, MT, T, PREFIX, N)                                                                                   \
  static MT FN(MT m) {                                                                                                    \
    T a[16], o[16]; MT r; memset(&r, 0, sizeof r);                                                                        \
    for (int c = 0; c < N; c++) for (int w = 0; w < N; w++) a[w * N + c] = m.c[c][w];                                     \
    PREFIX##_inv(N, a, o);                                                                                                \
    for (int c = 0; c < N; c++) for (int w = 0; w < N; w++) r.c[c][w] = o[w * N + c];                                     \
    return r;                                                                                                             \
  }
INVERT_FN(inv_f2, f2x2, float, fl, 2)
INVERT_FN(inv_f3, f3x3, float, fl, 3)
INVERT_FN(inv_f4, f4x4, float, fl, 4)
INVERT_FN(inv_d2, d2x2, double, db, 2)
INVERT_FN(inv_d3, d3x3, double, db, 3)
INVERT_FN(inv_d4, d4x4, double, db, 4)

// ---- vector math: lane by lane
static float dnanf(float v) { return isnan(v) ? __builtin_nanf("") : v; }
static double dnan(double v) { return isnan(v) ? __builtin_nan("") : v; }
static double sinpi_(double x) { double r = fmod(x, 2.0); if (r == 0 || r == 1 || r == -1) return copysign(0.0, x); if (r == 0.5 || r == -1.5) return 1; if (r == -0.5 || r == 1.5) return -1; return sin(M_PI * r); }
static double cospi_(double x) { double r = fmod(fabs(x), 2.0); if (r == 0.5 || r == 1.5) return 0; if (r == 0) return 1; if (r == 1) return -1; return cos(M_PI * r); }
static double tanpi_(double x) { return sinpi_(x) / cospi_(x); }
static float sinpif_(float x) { return (float)sinpi_(x); }
static float cospif_(float x) { return (float)cospi_(x); }
static float tanpif_(float x) { return (float)tanpi_(x); }
static double exp10_(double x) { return pow(10.0, x); }
static float exp10f_(float x) { return powf(10.0f, x); }
#define VEC1(NAME, FF, DF)                                                                                                \
  static f4 NAME##_f4(f4 x) { f4 r; for (int i = 0; i < 4; i++) r[i] = dnanf(FF(x[i])); return r; }                    \
  static d2 NAME##_d2(d2 x) { d2 r; for (int i = 0; i < 2; i++) r[i] = dnan(DF(x[i])); return r; }
#define VEC2(NAME, FF, DF)                                                                                                \
  static f4 NAME##_f4(f4 x, f4 y) { f4 r; for (int i = 0; i < 4; i++) r[i] = dnanf(FF(x[i], y[i])); return r; }         \
  static d2 NAME##_d2(d2 x, d2 y) { d2 r; for (int i = 0; i < 2; i++) r[i] = dnan(DF(x[i], y[i])); return r; }
VEC1(v_acos, acosf, acos) VEC1(v_asin, asinf, asin) VEC1(v_atan, atanf, atan) VEC1(v_cos, cosf, cos) VEC1(v_sin, sinf, sin)
VEC1(v_tan, tanf, tan) VEC1(v_cospi, cospif_, cospi_) VEC1(v_sinpi, sinpif_, sinpi_) VEC1(v_tanpi, tanpif_, tanpi_)
VEC1(v_acosh, acoshf, acosh) VEC1(v_asinh, asinhf, asinh) VEC1(v_atanh, atanhf, atanh) VEC1(v_cosh, coshf, cosh)
VEC1(v_sinh, sinhf, sinh) VEC1(v_tanh, tanhf, tanh) VEC1(v_exp, expf, exp) VEC1(v_exp2, exp2f, exp2) VEC1(v_exp10, exp10f_, exp10_)
VEC1(v_expm1, expm1f, expm1) VEC1(v_log, logf, log) VEC1(v_log2, log2f, log2) VEC1(v_log10, log10f, log10) VEC1(v_log1p, log1pf, log1p)
VEC1(v_cbrt, cbrtf, cbrt) VEC1(v_erf, erff, erf) VEC1(v_erfc, erfcf, erfc) VEC1(v_tgamma, tgammaf, tgamma) VEC1(v_lgamma, lgammaf, lgamma)
VEC1(v_round, roundf, round)
VEC2(v_atan2, atan2f, atan2) VEC2(v_hypot, hypotf, hypot) VEC2(v_pow, powf, pow) VEC2(v_fmod, fmodf, fmod)
VEC2(v_remainder, remainderf, remainder) VEC2(v_nextafter, nextafterf, nextafter)
static f4 v_fma_f4(f4 x, f4 y, f4 z) { f4 r; for (int i = 0; i < 4; i++) r[i] = dnanf(fmaf(x[i], y[i], z[i])); return r; }
static d2 v_fma_d2(d2 x, d2 y, d2 z) { d2 r; for (int i = 0; i < 2; i++) r[i] = dnan(fma(x[i], y[i], z[i])); return r; }
static void v_sincos_f4(f4 x, f4 *s, f4 *c) { for (int i = 0; i < 4; i++) { (*s)[i] = dnanf(sinf(x[i])); (*c)[i] = dnanf(cosf(x[i])); } }
static void v_sincos_d2(d2 x, d2 *s, d2 *c) { for (int i = 0; i < 2; i++) { (*s)[i] = dnan(sin(x[i])); (*c)[i] = dnan(cos(x[i])); } }
static void v_sincospi_f4(f4 x, f4 *s, f4 *c) { for (int i = 0; i < 4; i++) { (*s)[i] = dnanf(sinpif_(x[i])); (*c)[i] = dnanf(cospif_(x[i])); } }
static void v_sincospi_d2(d2 x, d2 *s, d2 *c) { for (int i = 0; i < 2; i++) { (*s)[i] = dnan(sinpi_(x[i])); (*c)[i] = dnan(cospi_(x[i])); } }

#define S(n, f) { n, (void *)f }
#define V(NAME) S("__simd_" #NAME "_f4", v_##NAME##_f4), S("__simd_" #NAME "_d2", v_##NAME##_d2)
const host_sym simd_table[] = {
  S("_matrix_identity_float2x2", &g_id_f2), S("_matrix_identity_float3x3", &g_id_f3), S("_matrix_identity_float4x4", &g_id_f4),
  S("_matrix_identity_double2x2", &g_id_d2), S("_matrix_identity_double3x3", &g_id_d3), S("_matrix_identity_double4x4", &g_id_d4),
  S("_matrix_identity_half2x2", g_id_h2), S("_matrix_identity_half3x3", g_id_h3), S("_matrix_identity_half4x4", g_id_h4),
  S("___invert_f2", inv_f2), S("___invert_f3", inv_f3), S("___invert_f4", inv_f4),
  S("___invert_d2", inv_d2), S("___invert_d3", inv_d3), S("___invert_d4", inv_d4),
  V(acos), V(asin), V(atan), V(cos), V(sin), V(tan), V(cospi), V(sinpi), V(tanpi), V(acosh), V(asinh), V(atanh), V(cosh), V(sinh),
  V(tanh), V(exp), V(exp2), V(exp10), V(expm1), V(log), V(log2), V(log10), V(log1p), V(cbrt), V(erf), V(erfc), V(tgamma), V(lgamma),
  V(round), V(atan2), V(hypot), V(pow), V(fmod), V(remainder), V(nextafter), V(fma), V(sincos), V(sincospi),
  S("___sin_f4", v_sin_f4), S("___cos_f4", v_cos_f4), S("___sin_d2", v_sin_d2), S("___cos_d2", v_cos_d2),
  { NULL, NULL }
};

#include <stdint.h>
#include <wasm_simd128.h>

uint32_t simd_mix(const uint8_t *a, const uint8_t *b, uint8_t *out) {
  v128_t va = wasm_v128_load(a);
  v128_t vb = wasm_v128_load(b);
  v128_t sw = wasm_i8x16_swizzle(va, vb);
  v128_t sat = wasm_i8x16_add_sat(sw, vb);
  v128_t sh = wasm_i8x16_shuffle(sat, va, 0,1,2,3, 16,17,18,19, 8,9,10,11, 24,25,26,27);
  v128_t bit = wasm_v128_bitselect(sh, va, vb);
  v128_t wid = wasm_i16x8_extend_low_i8x16(bit);
  v128_t dot = wasm_i32x4_dot_i16x8(wid, wasm_i16x8_splat(3));
  wasm_v128_store(out, dot);
  return (uint32_t)wasm_i32x4_bitmask(dot) ^ (uint32_t)wasm_v128_any_true(bit);
}

uint32_t simd_more(const uint8_t *p) {
  v128_t v = wasm_i16x8_load8x8(p);
  v128_t av = wasm_u16x8_avgr(v, wasm_i16x8_splat(7));
  v128_t nar = wasm_i8x16_narrow_i16x8(av, v);
  v128_t pop = wasm_i8x16_popcnt(nar);
  v128_t pw = wasm_i16x8_extadd_pairwise_i8x16(pop);
  v128_t em = wasm_i32x4_extmul_low_i16x8(pw, pw);
  v128_t sh = wasm_i32x4_shl(em, 2);
  v128_t cmp = wasm_i32x4_gt(sh, wasm_i32x4_splat(10));
  return (uint32_t)wasm_i32x4_all_true(cmp) ^ (uint32_t)wasm_i8x16_bitmask(pop);
}

float simd_float_relaxed(const float *a, const float *b, const float *c) {
  v128_t va = wasm_v128_load(a);
  v128_t vb = wasm_v128_load(b);
  v128_t vc = wasm_v128_load(c);
  v128_t m = wasm_f32x4_relaxed_madd(va, vb, vc);
  v128_t r = wasm_f32x4_sqrt(wasm_f32x4_abs(m));
  v128_t i = wasm_i32x4_trunc_sat_f32x4(r);
  return wasm_f32x4_extract_lane(r, 0) + (float)wasm_i32x4_extract_lane(i, 1);
}

uint32_t atomic_ops(uint32_t *p, uint32_t v) {
  uint32_t old1 = __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
  uint32_t old2 = __atomic_fetch_xor(p, old1, __ATOMIC_SEQ_CST);
  uint32_t exp = old2;
  __atomic_compare_exchange_n(p, &exp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  uint32_t cur = __atomic_load_n(p, __ATOMIC_SEQ_CST);
  __atomic_store_n(p, cur + 1, __ATOMIC_SEQ_CST);
  return old1 + exp + cur;
}

int64_t trunc64_test(int32_t x) {
  double d = (double)x + 0.75;
  return (int64_t)d;
}

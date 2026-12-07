#include <nmmintrin.h>
#include <wmmintrin.h>

void aesni_encrypt(__m128i *out, const __m128i *in, const __m128i *k1,
                   const __m128i *k2) {
  __m128i state = _mm_loadu_si128(in);
  state = _mm_aesenc_si128(state, _mm_loadu_si128(k1));
  state = _mm_aesenclast_si128(state, _mm_loadu_si128(k2));
  _mm_storeu_si128(out, state);
}

void aesni_decrypt(__m128i *out, const __m128i *in, const __m128i *k1,
                   const __m128i *k2) {
  __m128i state = _mm_loadu_si128(in);
  state = _mm_aesimc_si128(state);
  state = _mm_aesdec_si128(state, _mm_loadu_si128(k1));
  state = _mm_aesdeclast_si128(state, _mm_loadu_si128(k2));
  state = _mm_aeskeygenassist_si128(state, 1);
  _mm_storeu_si128(out, state);
}

int sse42_cmp(const __m128i *a, const __m128i *b) {
  return _mm_cmpistri(_mm_loadu_si128(a), _mm_loadu_si128(b), 0x08);
}

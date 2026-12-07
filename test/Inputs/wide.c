// Pseudo C of 256-bit vector code (ymm permutes and compares as
// _BitInt(256) / lane masks) and of a call through the PLT to a function
// the library defines (its argument count from the callee's summary).
// See test/Service/pseudoc-wide.test.
#include <immintrin.h>

void perm(char *d, const char *s) {
  _mm256_storeu_si256((__m256i *)d, _mm256_permute4x64_epi64(_mm256_loadu_si256((const __m256i *)s), 0x1b));
}

void cmpz(char *d, const char *s) {
  __m256i x = _mm256_loadu_si256((const __m256i *)s);
  _mm256_storeu_si256((__m256i *)d, _mm256_cmpeq_epi8(x, _mm256_setzero_si256()));
}

extern int posix_memalign(void **p, unsigned long align, unsigned long size);
__attribute__((noinline)) void *aligned(unsigned long n) {
  void *p = 0;
  posix_memalign(&p, 16, (n + 15) & ~15ul);
  return p;
}

int caller(unsigned a, unsigned b, char *s) {
  char *q = aligned((a > b * 2 ? a : b * 2) + 1);
  return *s < 0 ? q[1] : q[0] + 1;
}

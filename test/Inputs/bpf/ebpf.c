#include <stdint.h>

struct xdp_md {
  uint32_t data;
  uint32_t data_end;
  uint32_t data_meta;
  uint32_t ingress_ifindex;
  uint32_t rx_queue_index;
  uint32_t egress_ifindex;
};

struct bpf_map_def {
  uint32_t type;
  uint32_t key_size;
  uint32_t value_size;
  uint32_t max_entries;
};

__attribute__((section(".maps"), used))
struct bpf_map_def stats_map = {
  .type = 2,
  .key_size = 4,
  .value_size = 8,
  .max_entries = 64,
};

static void *(*bpf_map_lookup_elem)(void *map, const void *key) = (void *)1;
static long (*bpf_trace_printk)(const char *fmt, uint32_t fmt_size, ...) = (void *)6;

__attribute__((noinline))
uint64_t mix_hash(uint64_t x, uint64_t y) {
  uint64_t h = (x ^ 0x9e3779b97f4a7c15ULL) + (y * 0xbf58476d1ce4e5b9ULL);
  h ^= h >> 30;
  return h / (y | 1ULL);
}

__attribute__((noinline))
uint64_t alu32_zext(uint32_t a, uint32_t b) {
  uint32_t c = (a + b) ^ (a << 3);
  return (uint64_t)(c >> 1);
}

__attribute__((noinline))
int64_t v4_signed_bswap(int64_t a, int64_t b, int16_t *p) {
  int64_t s = (int64_t)*p;
  int64_t q = a / (b | 1);
  int64_t r = a % (b | 1);
  uint64_t bs = __builtin_bswap64((uint64_t)(q + r + s));
  return (int64_t)bs;
}

__attribute__((noinline))
uint64_t atomics_ops(uint64_t *p, uint64_t v) {
  uint64_t old1 = __sync_fetch_and_add(p, v);
  uint64_t old2 = __sync_lock_test_and_set(p, old1 ^ v);
  uint64_t old3 = __sync_val_compare_and_swap(p, old2, v);
  return old1 + old2 + old3;
}

__attribute__((noinline))
uint64_t branch_mix(int64_t a, uint64_t b) {
  uint64_t acc = 0;
  if (a < 0)
    acc += (uint64_t)(-a);
  if (b & 0x10ULL)
    acc ^= b;
  else
    acc += b;
  return acc;
}

__attribute__((noinline))
uint64_t stack_local(uint64_t x, uint64_t y) {
  volatile uint64_t tmp = x + 7;
  return tmp ^ y;
}

__attribute__((noinline))
void bpf_sha256_init(uint32_t *h) {
  h[0] = 0x6a09e667U;
  h[1] = 0xbb67ae85U;
  h[2] = 0x3c6ef372U;
  h[3] = 0xa54ff53aU;
}

__attribute__((noinline))
uint32_t bpf_crc32_step(uint32_t crc, uint8_t b) {
  crc ^= b;
  for (int i = 0; i < 8; ++i)
    crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1U));
  return crc;
}

__attribute__((section("xdp"), used))
int xdp_counter(struct xdp_md *ctx) {
  uint32_t key = ctx->ingress_ifindex;
  uint64_t *val = bpf_map_lookup_elem(&stats_map, &key);
  if (!val)
    return 1;
  uint64_t len = (uint64_t)(ctx->data_end - ctx->data);
  uint64_t h = mix_hash(len, *val);
  __sync_fetch_and_add(val, h);
  static const char fmt[] = "pkt %llu\n";
  bpf_trace_printk(fmt, sizeof(fmt), h);
  return 2;
}

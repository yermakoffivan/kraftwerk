// Exported functions of a shared object call each other through the PLT
// (preemptible symbols): the entries stand for the functions they jump to,
// so the calls are named and typed by those functions' manglings. See
// test/Service/plt-alias.test.

__attribute__((noinline)) unsigned short checksum(const char *p, unsigned n) {
  unsigned short s = 0;
  while (n--)
    s += *p++;
  return s;
}

__attribute__((noinline)) long scale(long v, int k) { return v * k; }

extern "C" int run(const char *p, unsigned n) {
  unsigned short c = checksum(p, n);
  long x = scale(c, 3);
  return c > 7 ? int(x) : c;
}

__attribute__((noinline)) void use(long a, long b) { asm volatile("" ::"r"(a), "r"(b)); }

// A tail jump to a PLT entry: lifted through the stub, then the call of
// the function the slot holds. Values passed to the callees take their
// parameter types (long).
extern "C" void tail(const char *p, unsigned n, long q) {
  long v = q * 7 + n;
  use(v, scale(v, 3));
}

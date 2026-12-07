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

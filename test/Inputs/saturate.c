// Patterns LLVM turns into saturating and bit-count intrinsics
// (llvm.usub.sat, llvm.uadd.sat, llvm.ctlz, llvm.cttz).
unsigned long sat_sub(unsigned long a, unsigned long b) { return a > b ? a - b : 0; }
unsigned long sat_add(unsigned long a, unsigned long b) {
  unsigned long r = a + b;
  return r < a ? ~0UL : r;
}
unsigned long lead(unsigned long x) { return x ? __builtin_clzl(x) : 64; }
unsigned long trail(unsigned long x) { return x ? __builtin_ctzl(x) : 64; }
unsigned lead32(unsigned x) { return x ? __builtin_clz(x) : 32; }

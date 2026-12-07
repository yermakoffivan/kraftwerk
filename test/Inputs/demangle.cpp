// C++ names for Studio's "demangle" option.
namespace ns {
struct Counter {
  long n;
  __attribute__((noinline)) void bump(long by) { n += by; }
};
} // namespace ns

__attribute__((noinline)) long twice(ns::Counter &c, long by) {
  c.bump(by);
  c.bump(by);
  return c.n;
}

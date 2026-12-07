// Optimized code for debug info tests: variables live in registers.
struct item { int key; int weight; struct item *next; };
__attribute__((noinline)) int sum_list(struct item *head, int limit) {
  int total = 0;
  for (struct item *it = head; it && total < limit; it = it->next)
    total += it->key * it->weight;
  return total;
}
int mainCRTStartup(void) { struct item x = {1, 2, 0}; return sum_list(&x, 10); }

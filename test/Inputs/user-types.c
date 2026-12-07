// Code typed by the project's own declarations (define_types, apply_type).
// See test/Service/user-types.test.
struct config {
  int version;
  unsigned flags;
  char name[16];
  struct config *next;
};
struct config g_cfg;

__attribute__((noinline)) void init(struct config *c) { asm volatile("" ::"r"(c) : "memory"); }

// A pointer parameter typed by a user prototype.
int check(struct config *c, int i) { return c->name[i & 15] + c->version + (c->flags & 4); }

// A global typed as a user record.
int use_global(int i) { return g_cfg.name[i & 15] + g_cfg.flags; }

// A stack variable typed as a user record.
int use_local(int i) {
  struct config c;
  init(&c);
  return c.flags + c.name[i & 15];
}

// Debug info (docs/debuginfo-design.md): built with -g into PE + PDB, ELF
// with DWARF in the file or split off, and Mach-O + dSYM. See
// test/Service/debuginfo-*.test.
struct config {
  int version;
  unsigned flags;
  char name[16];
  struct config *next;
};
struct config g_cfg;
int g_count;

__attribute__((noinline)) void init(struct config *c) { asm volatile("" ::"r"(c) : "memory"); }

int check(struct config *c, int i) {
#ifdef VARIANT
  return c->name[i & 7] - c->version;
#else
  return c->name[i & 15] + c->version + (c->flags & 4);
#endif
}

int use_global(int i) { return g_cfg.name[i & 15] + g_cfg.flags + g_count; }

int use_local(int i) {
  struct config local;
  init(&local);
  return local.flags + local.name[i & 15];
}

#ifdef _WIN32
int mainCRTStartup(void) { return check(&g_cfg, 3) + use_global(1) + use_local(2); }
#endif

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

// Stack variables that are not records (their addresses escape: they stay
// in memory).
__attribute__((noinline)) void touch(void *a, void *b) { asm volatile("" ::"r"(a), "r"(b) : "memory"); }
int use_scalars(int i) {
  int n = i;
  char *p = g_cfg.name;
  touch(&n, &p);
  return n + p[1];
}

// Types: a typedef, an enum, bit-fields and an anonymous union.
typedef struct config config_t;
enum mode { MODE_OFF, MODE_ON = 4, MODE_AUTO = -1 };
struct packet {
  unsigned kind : 3;
  unsigned live : 1;
  unsigned len : 12;
  union {
    int i;
    float f;
  };
};

int classify(const config_t *c, enum mode m, struct packet *p) {
  return m == MODE_ON ? c->flags + p->len : p->kind + p->i;
}

#ifdef _WIN32
int mainCRTStartup(void) {
  struct packet p = {1, 1, 20, {7}};
  return check(&g_cfg, 3) + use_global(1) + use_local(2) + use_scalars(3) + classify(&g_cfg, MODE_ON, &p);
}
#endif

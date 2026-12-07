/* Calls whose arguments the disassembly names (test/Service/arg-notes.test).
   Declarations instead of headers: built with -nostdlib. */
typedef unsigned long size_t;
void *mmap(void *addr, size_t len, int prot, int flags, int fd, long offset);
int open(const char *file, int oflag, ...);
int printf(const char *format, ...);

int map_it(void) { return mmap(0, 4096, 3, 0x22, -1, 0) != 0; }
int open_it(void) { return open("/etc/passwd", 0x42); }
int say(int n) { return printf("value %d\n", n); }

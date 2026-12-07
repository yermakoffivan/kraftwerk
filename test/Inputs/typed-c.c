// Calls through an import address table (make-pe-from-elf.py --imports
// KERNEL32.dll:CreateMutexW,GetLastError,VirtualAlloc,MessageBoxW,
// CreateFileW,CloseHandle,GetConsoleScreenBufferInfoEx) whose
// arguments and results the pseudo C names from the Windows type library.
// See test/Service/typed-c.test.

#define MS __attribute__((ms_abi))

void *__kraftwerk_iat[7] = {0};

typedef MS void *(*mutex_fn)(void *, int, const unsigned short *);
typedef MS unsigned (*error_fn)(void);
typedef MS void *(*alloc_fn)(void *, unsigned long long, unsigned, unsigned);
typedef MS void *(*create_fn)(const unsigned short *, unsigned, unsigned, void *,
                              unsigned, unsigned, void *);
typedef MS int (*close_fn)(void *);
typedef MS int (*box_fn)(void *, const unsigned short *, const unsigned short *, unsigned);

static const unsigned short kName[] = {'k', 'w', '-', 'o', 'n', 'c', 'e', 0};

// A flag constant as a result comparison: ERROR_ALREADY_EXISTS.
MS int already_running(void) {
  ((mutex_fn)__kraftwerk_iat[0])(0, 1, kName);
  return ((error_fn)__kraftwerk_iat[1])() == 183;
}

// Flags: MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE.
MS void *rwx(unsigned long long size) {
  return ((alloc_fn)__kraftwerk_iat[2])(0, size, 0x3000, 0x40);
}

// Wide strings and a flag set with a leftover bit.
MS int ask(void) {
  static const unsigned short text[] = {'S', 'u', 'r', 'e', '?', 0};
  return ((box_fn)__kraftwerk_iat[3])(0, text, kName, 0x24);
}

// A HANDLE variable named after the parameter it is passed as (hObject),
// compared with INVALID_HANDLE_VALUE.
MS int touch(const unsigned short *path) {
  void *h = ((create_fn)__kraftwerk_iat[4])(path, 0x40000000u, 0, 0, 4, 0x80, 0);
  if (h == (void *)-1)
    return 0;
  return ((close_fn)__kraftwerk_iat[5])(h);
}

// One variable from two functions (a phi): typed and named once.
MS int either(const unsigned short *a, int which) {
  void *h;
  if (which) {
    h = ((create_fn)__kraftwerk_iat[4])(a, 0x80000000u, 1, 0, 3, 0x80, 0);
  } else {
    h = ((mutex_fn)__kraftwerk_iat[0])(0, 0, a);
    __asm__ volatile("" : "+r"(h)); // keeps clang from merging the calls
  }
  return ((close_fn)__kraftwerk_iat[5])(h);
}

// Named after an API with a struct pointer parameter: fields read twice are
// variables of the field's type, named after the field.
MS int SystemTimeToFileTime(const unsigned short *st, unsigned *ft) {
  unsigned short year = st[0], month = st[1], day = st[3];
  ft[0] = month * 31u + day;
  ft[1] = (month > 6) ^ (day > 15) ^ (year > 2000);
  return month != day && year != 1601;
}

// Nested records and arrays: info->dwCursorPosition.Y, info->ColorTable[3],
// and at a variable index.
struct coord { short x, y; };
struct buffer_info {
  unsigned size;
  struct coord buffer, cursor;
  unsigned short attrs;
  short window[4];
  struct coord max;
  unsigned short popup;
  int fullscreen;
  unsigned colors[16];
};
MS int SetConsoleScreenBufferInfoEx(void *h, struct buffer_info *info) {
  info->colors[3] = 0xff00ff;
  return info->cursor.y + (int)info->colors[5] + (int)info->colors[(unsigned long long)h & 15];
}

// Fields inside array elements of record type:
// NtHeaders->OptionalHeader.DataDirectory[1].Size and [i].VirtualAddress
// (IMAGE_NT_HEADERS64: the data directories at 0x88, 8 bytes each).
MS void *ImageRvaToVa(unsigned char *nt, unsigned char *base, unsigned rva, void *last) {
  unsigned imports = *(unsigned *)(nt + 0x88 + 8 + 4);
  unsigned dir = *(unsigned *)(nt + 0x88 + (unsigned long long)(rva & 15) * 8);
  return base + dir + imports;
}

// Array elements at variable indexes of record objects on the stack and in
// globals (CONSOLE_SCREEN_BUFFER_INFOEX.ColorTable at 0x20, 16 DWORDs).
struct screen_info {
  unsigned size;
  short sx, sy, cx, cy;
  unsigned short attr;
  short l, t, r, b, mx, my;
  unsigned short popup;
  int fullscreen;
  unsigned colors[16];
};
typedef MS int (*screen_fn)(void *, struct screen_info *);
struct screen_info g_screen;

MS unsigned local_color(void *h, unsigned i) {
  struct screen_info info;
  info.size = sizeof info;
  ((screen_fn)__kraftwerk_iat[6])(h, &info);
  return info.colors[i & 15];
}

MS unsigned global_color(void *h, unsigned i) {
  ((screen_fn)__kraftwerk_iat[6])(h, &g_screen);
  return g_screen.colors[i & 15];
}

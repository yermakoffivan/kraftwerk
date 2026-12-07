// The layouts user-types.test expects from the parser, checked by clang
// (x86_64 Linux).
#include <stddef.h>
#include "user-types-layout.h"
_Static_assert(sizeof(struct packed_hdr) == 7, "");
_Static_assert(offsetof(struct packed_hdr, length) == 1, "");
_Static_assert(offsetof(struct packed_hdr, kind) == 5, "");
_Static_assert(offsetof(struct node, id) == 16, "");
_Static_assert(offsetof(struct node, name) == 24, "");
_Static_assert(offsetof(struct node, on_event) == 40, "");
_Static_assert(offsetof(struct node, st) == 48, "");
_Static_assert(offsetof(struct node, hdr) == 52, "");
_Static_assert(sizeof(struct node) == 64, "");
_Static_assert(S_DONE == 5, "");
// count : 20 shares the int at +8 with kind and live (bits 4..23).
_Static_assert(sizeof(struct { unsigned char a : 3, b : 1; unsigned c : 20; }) == 4, "");

// Declarations the user-types parser lays out (user-types.test checks its
// offsets; user-types-layout.c checks the same with clang).
#pragma pack(push, 1)
struct packed_hdr {
  unsigned char tag;
  unsigned int length;
  unsigned short kind;
};
#pragma pack(pop)
#define NAME_LEN (4 * 4)
enum state { S_IDLE, S_RUN = 1 << 2, S_DONE };
typedef int (*handler_t)(void *ctx, const char *msg, ...);
struct node {
  struct node *next;
  unsigned char kind : 3;
  unsigned char live : 1;
  unsigned int count : 20;
  union {
    long long id;
    double weight;
  };
  char name[NAME_LEN];
  handler_t on_event;
  enum state st;
  struct packed_hdr hdr;
};
typedef struct node node_t, *pnode_t;

#include <stdlib.h>

typedef struct { int id; int range_m; } Track;
typedef struct { Track *data; long len; long cap; } Tracks;

static void add(Tracks *t, int id, int range_m) {
  if (t->len == t->cap) {
    Track *grown = realloc(t->data, t->cap * 16);
    if (grown == 0) return;
    t->data = grown;
    t->cap = t->cap * 2;
  }
  t->data[t->len].id = id;
  t->data[t->len].range_m = range_m;
  t->len = t->len + 1;
}

int main(void) {
  Tracks t;
  t.data = malloc(16 * 8);
  if (t.data == 0) return 1;
  t.len = 0;
  t.cap = 16;
  add(&t, 1, 4200);
  Track *lead = &t.data[0];
  for (int i = 0; i < 40; i++) add(&t, i + 2, 9000 - i * 100);
  int r = lead->range_m;
  free(t.data);
  return r;
}

#include <stdlib.h>

static int window(long n) {
  int *w = malloc(n * 4);
  if (w == 0) return 0;
  for (long i = 0; i <= n; i++) w[i] = 1;
  int r = w[0];
  free(w);
  return r;
}

int main(void) {
  return window(100);
}

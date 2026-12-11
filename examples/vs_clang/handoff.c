#include <stdlib.h>

typedef struct { int *samples; } Frame;

int main(void) {
  Frame f;
  f.samples = malloc(64);
  if (f.samples == 0) return 1;
  f.samples[0] = 1;
  int energy = 0;
  for (int n = 0; n < 10; n++) {
    energy = energy + f.samples[0];
    free(f.samples);
    int *next = malloc(64);
    if (next == 0) return 1;
    next[0] = n;
    if (n == 6) free(next);
    f.samples = next;
  }
  free(f.samples);
  return energy;
}

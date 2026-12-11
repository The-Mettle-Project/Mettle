static void clear(int *p, long n) {
  for (long i = 0; i <= n; i++) p[i] = 0;
}

int main(void) {
  int samples[32];
  clear(&samples[0], 32);
  return samples[3];
}

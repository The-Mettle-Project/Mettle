static int level[65];

int main(void) {
  #pragma omp parallel for
  for (int i = 0; i < 64; i++) level[i + 1] = level[i] + 1;
  return level[64];
}

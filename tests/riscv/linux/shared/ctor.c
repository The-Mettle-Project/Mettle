static volatile long long ctor_seed = 5;
long long ctor_value;

__attribute__((constructor)) static void ctor_set(void) {
  ctor_value = ctor_seed;
}

long long ctor_get(void) {
  return ctor_value;
}

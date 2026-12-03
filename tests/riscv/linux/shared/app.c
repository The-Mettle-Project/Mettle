long lib_add(long, long);
long host_value = 3;

long host_scale(long x) {
  return x * 2;
}

long host_twice(long x) {
  return x + x;
}

long app_main(void) {
  return lib_add(1, 2);
}

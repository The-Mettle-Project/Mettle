__thread long long tls_count;

long long tls_next(void) {
  return ++tls_count;
}

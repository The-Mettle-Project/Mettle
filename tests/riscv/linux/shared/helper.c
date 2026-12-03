extern long long host_value;
extern long long host_twice(long long);
long long c_shared_value = 7;
long long *c_shared_ptr = &host_value;
long long (*c_twice_ptr)(long long) = host_twice;

long long c_helper(long long x) {
  return host_twice(x) + host_value + c_shared_value;
}

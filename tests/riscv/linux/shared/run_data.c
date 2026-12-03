extern long long data_total;
extern long long data_table[4];

long long data_c_read(int i) {
  return data_table[i & 3] + data_total;
}

void data_c_bump(long long by) {
  data_total += by;
  data_table[1] += by * 2;
}

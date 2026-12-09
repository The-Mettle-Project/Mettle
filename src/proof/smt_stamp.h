#ifndef METTLE_SMT_STAMP_H
#define METTLE_SMT_STAMP_H

#define SMT_SOURCE_STAMP(name)                                                 \
  const char smt_stamp_##name[] = __DATE__ " " __TIME__

extern const char smt_stamp_term[];
extern const char smt_stamp_bits[];
extern const char smt_stamp_blast[];
extern const char smt_stamp_sat[];
extern const char smt_stamp_drup[];
extern const char smt_stamp_solver[];
extern const char smt_stamp_normalize[];
extern const char smt_stamp_interval[];
extern const char smt_stamp_layout[];
extern const char smt_stamp_fp[];

#endif

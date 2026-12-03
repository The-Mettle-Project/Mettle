#include "codegen/binary/riscv_mir_sel.h"

int rm_e_arrives(RmSel *s, int rd, int rs, const MtlcType *type) {
  int before = s->m->count;
  int is_unsigned = 0;
  int width;
  RmInst *in;
  if (!rm_e_mv(s, rd, rs)) {
    return 0;
  }
  if (s->m->count != before + 1 || !type || rv_type_is_aggregate(type) ||
      rv_type_is_float(type)) {
    return 1;
  }
  in = &s->m->code[before];
  width = rv_scalar_width(type, s->word, &is_unsigned);
  if (in->kind != RM_MV || width >= s->word) {
    return 1;
  }
  in->width = (unsigned char)width;
  in->flags |= RM_F_ARRIVES;
  if (is_unsigned) {
    in->flags |= RM_F_UNSIGNED;
  }
  return 1;
}

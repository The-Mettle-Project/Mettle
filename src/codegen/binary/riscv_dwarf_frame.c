#include "codegen/binary/riscv_dwarf.h"

#include <string.h>

#define RV_CFA_SP 2u
#define RV_CFA_RA 1u
#define RV_CFA_DATA_ALIGN (-4)
#define RV_CFA_MEPC (4096u + 0x341u)

static int rv_cfa_byte(RiscvElfBuffer *b, unsigned value) {
  unsigned char byte = (unsigned char)value;
  return riscv_elf_buffer_put(b, &byte, 1);
}

static int rv_cfa_pad(RiscvElfBuffer *b, size_t start, size_t align) {
  int ok = 1;
  while (ok && (b->size - start) % align != 0) {
    ok = rv_cfa_byte(b, 0);
  }
  return ok;
}

static int rv_cfa_cie(RiscvElfBuffer *frame, size_t address_size,
                      unsigned ret) {
  size_t start = frame->size;
  int ok = rv_dwarf_word(frame, 0, 4) &&
           rv_dwarf_word(frame, 0xffffffffu, 4) && rv_cfa_byte(frame, 3) &&
           rv_cfa_byte(frame, 0) && rv_dwarf_uleb(frame, 1) &&
           rv_dwarf_sleb(frame, RV_CFA_DATA_ALIGN) &&
           rv_dwarf_uleb(frame, ret) && rv_cfa_byte(frame, 0x0c) &&
           rv_dwarf_uleb(frame, RV_CFA_SP) && rv_dwarf_uleb(frame, 0) &&
           (ret == RV_CFA_RA ||
            (rv_cfa_byte(frame, 0x08) && rv_dwarf_uleb(frame, ret))) &&
           rv_cfa_pad(frame, start, address_size);
  if (ok) {
    riscv_elf_write(frame->data + start, frame->size - start - 4, 4);
  }
  return ok;
}

static int rv_cfa_holds(const RvDwarfStep *step, int reg, int64_t slot,
                        int any_slot) {
  int k;
  for (k = 0; step && k < step->count; k++) {
    if (step->reg[k] == reg && (any_slot || step->slot[k] == slot)) {
      return 1;
    }
  }
  return 0;
}

static int rv_cfa_step(RiscvElfBuffer *b, const RvDwarfStep *was,
                       const RvDwarfStep *now, uint64_t *at) {
  int ok = rv_cfa_byte(b, 0x04) && rv_dwarf_word(b, now->at - *at, 4);
  int k;
  *at = now->at;
  if (ok && (!was || was->cfa != now->cfa)) {
    ok = rv_cfa_byte(b, 0x0e) && rv_dwarf_uleb(b, (uint64_t)now->cfa);
  }
  for (k = 0; ok && was && k < was->count; k++) {
    if (!rv_cfa_holds(now, was->reg[k], 0, 1)) {
      ok = rv_cfa_byte(b, 0x06) && rv_dwarf_uleb(b, (uint64_t)was->reg[k]);
    }
  }
  for (k = 0; ok && k < now->count; k++) {
    if (!rv_cfa_holds(was, now->reg[k], now->slot[k], 0)) {
      ok = rv_cfa_byte(b, 0x11) &&
           rv_dwarf_uleb(b, (uint64_t)now->reg[k]) &&
           rv_dwarf_sleb(b, now->slot[k] / RV_CFA_DATA_ALIGN);
    }
  }
  return ok;
}

static int rv_cfa_fde(RiscvElfBuffer *frame, const RvDwarfFunction *f,
                      size_t address_size, uint64_t cie) {
  size_t start = frame->size;
  uint64_t at = f->start;
  size_t k;
  int ok = rv_dwarf_word(frame, 0, 4) && rv_dwarf_word(frame, cie, 4) &&
           rv_dwarf_word(frame, f->start, address_size) &&
           rv_dwarf_word(frame, f->end - f->start, address_size);
  for (k = 0; ok && k < f->step_count; k++) {
    ok = rv_cfa_step(frame, k ? &f->steps[k - 1] : NULL, &f->steps[k], &at);
  }
  ok = ok && rv_cfa_pad(frame, start, address_size);
  if (ok) {
    riscv_elf_write(frame->data + start, frame->size - start - 4, 4);
  }
  return ok;
}

int rv_dwarf_frames(const RvDwarfInput *in, RiscvElfBuffer *frame) {
  size_t address_size = (size_t)in->xlen / 8;
  uint64_t handler_cie;
  size_t i;
  int ok = rv_cfa_cie(frame, address_size, RV_CFA_RA);
  handler_cie = frame->size;
  ok = ok && rv_cfa_cie(frame, address_size, RV_CFA_MEPC);
  for (i = 0; ok && i < in->function_count; i++) {
    ok = rv_cfa_fde(frame, &in->functions[i], address_size,
                    in->functions[i].interrupt ? handler_cie : 0);
  }
  return ok;
}

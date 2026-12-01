#include "codegen/binary/arm64_emit.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void arm64_emit_init(Arm64Emit *e) { memset(e, 0, sizeof(*e)); }

void arm64_emit_free(Arm64Emit *e) {
  free(e->code.data);
  free(e->label_off);
  free(e->label_bound);
  free(e->fixups);
  memset(e, 0, sizeof(*e));
}

void arm64_fail(Arm64Emit *e, const char *fmt, ...) {
  if (!e->error || !e->reason[0]) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->reason, sizeof(e->reason), fmt, ap);
    va_end(ap);
  }
  e->error = 1;
}

const char *arm64_error_reason(const Arm64Emit *e) {
  return e->reason[0] ? e->reason : "an op outside the supported subset";
}

size_t arm64_here(const Arm64Emit *e) { return e->code.len; }

static int buf_reserve(Arm64Buf *b, size_t need) {
  if (b->len + need <= b->cap) {
    return 1;
  }
  size_t cap = b->cap ? b->cap * 2 : 64;
  while (cap < b->len + need) {
    cap *= 2;
  }
  unsigned char *grown = realloc(b->data, cap);
  if (!grown) {
    return 0;
  }
  b->data = grown;
  b->cap = cap;
  return 1;
}

int arm64_emit_word(Arm64Emit *e, uint32_t word) {
  if (e->error || !buf_reserve(&e->code, 4)) {
    arm64_fail(e, "out of memory growing the code buffer");
    return 0;
  }
  memcpy(e->code.data + e->code.len, &word, 4);
  e->code.len += 4;
  return 1;
}

int arm64_emit_mov(Arm64Emit *e, int is64, Arm64Reg rd, Arm64Reg rn) {
  if (rd == ARM64_SP || rn == ARM64_SP) {
    return arm64_emit_word(e, arm64_mov_sp(rd, rn));
  }
  return arm64_emit_word(e, arm64_mov_reg(is64, rd, rn));
}

int arm64_emit_bytes(Arm64Emit *e, const void *data, size_t len) {
  size_t pad = (4 - (len & 3)) & 3;
  if (e->error || !buf_reserve(&e->code, len + pad)) {
    arm64_fail(e, "out of memory growing the code buffer");
    return 0;
  }
  memcpy(e->code.data + e->code.len, data, len);
  e->code.len += len;
  memset(e->code.data + e->code.len, 0, pad);
  e->code.len += pad;
  return 1;
}

int arm64_new_label(Arm64Emit *e) {
  if (e->error) {
    return -1;
  }
  if (e->label_count == e->label_cap) {
    int cap = e->label_cap ? e->label_cap * 2 : 16;
    size_t *off = realloc(e->label_off, (size_t)cap * sizeof(*off));
    int *bound = realloc(e->label_bound, (size_t)cap * sizeof(*bound));
    if (off) e->label_off = off;
    if (bound) e->label_bound = bound;
    if (!off || !bound) {
      arm64_fail(e, "out of memory growing the label table");
      return -1;
    }
    e->label_cap = cap;
  }
  int id = e->label_count++;
  e->label_off[id] = 0;
  e->label_bound[id] = 0;
  return id;
}

void arm64_bind_label(Arm64Emit *e, int label) {
  if (e->error || label < 0 || label >= e->label_count) {
    arm64_fail(e, "internal: bound label %d outside the table (%d labels)",
               label, e->label_count);
    return;
  }
  e->label_off[label] = e->code.len;
  e->label_bound[label] = 1;
}

static int add_fixup(Arm64Emit *e, size_t at, int label, Arm64FixKind kind) {
  if (e->fixup_count == e->fixup_cap) {
    int cap = e->fixup_cap ? e->fixup_cap * 2 : 16;
    Arm64Fixup *f = realloc(e->fixups, (size_t)cap * sizeof(*f));
    if (!f) {
      arm64_fail(e, "out of memory growing the branch-fixup table");
      return 0;
    }
    e->fixups = f;
    e->fixup_cap = cap;
  }
  e->fixups[e->fixup_count].at = at;
  e->fixups[e->fixup_count].label = label;
  e->fixups[e->fixup_count].kind = kind;
  e->fixups[e->fixup_count].addend = 0;
  e->fixups[e->fixup_count].shift = 0;
  e->fixup_count++;
  return 1;
}

int arm64_emit_label_fixup(Arm64Emit *e, size_t at, int label,
                           Arm64FixKind kind, int64_t addend, int shift) {
  if (!add_fixup(e, at, label, kind)) return 0;
  e->fixups[e->fixup_count - 1].addend = addend;
  e->fixups[e->fixup_count - 1].shift = shift;
  return 1;
}

int arm64_patch_address(Arm64Emit *e, size_t at, Arm64FixKind kind, int shift,
                        uint64_t target) {
  uint64_t place = e->code_vaddr + (uint64_t)at;
  uint32_t word;
  if (!e->code_vaddr) {
    arm64_fail(e, "an address in this code needs a fixed load address, which "
                  "only the self-contained executable has");
    return 0;
  }
  if (kind == ARM64_FIX_ABS64) {
    memcpy(e->code.data + at, &target, 8);
    return 1;
  }
  memcpy(&word, e->code.data + at, 4);
  if (kind == ARM64_FIX_PAGE21) {
    int64_t pages = (int64_t)((target & ~(uint64_t)0xFFF) -
                              (place & ~(uint64_t)0xFFF)) >> 12;
    if (pages < -(1LL << 20) || pages >= (1LL << 20)) {
      arm64_fail(e, "ADRP at +0x%lx cannot reach 0x%llx", (unsigned long)at,
                 (unsigned long long)target);
      return 0;
    }
    word = (word & 0x9F00001Fu) | (((uint32_t)pages & 3u) << 29) |
           ((((uint32_t)(pages >> 2)) & 0x7FFFFu) << 5);
  } else if (kind == ARM64_FIX_LO12) {
    uint64_t low = target & 0xFFFu;
    if (low & ((1u << shift) - 1u)) {
      arm64_fail(e, "page offset of 0x%llx is not aligned to %d bytes",
                 (unsigned long long)target, 1 << shift);
      return 0;
    }
    word = (word & ~(0xFFFu << 10)) | ((uint32_t)(low >> shift) << 10);
  } else {
    int64_t disp = (int64_t)target - (int64_t)place;
    int64_t words = disp >> 2;
    if (disp & 3 || words < -(1LL << 25) || words >= (1LL << 25)) {
      arm64_fail(e, "branch at +0x%lx cannot reach 0x%llx", (unsigned long)at,
                 (unsigned long long)target);
      return 0;
    }
    word = (word & ~0x03FFFFFFu) | ((uint32_t)words & 0x03FFFFFFu);
  }
  memcpy(e->code.data + at, &word, 4);
  return 1;
}

int arm64_emit_b(Arm64Emit *e, int label) {
  size_t at = e->code.len;
  return arm64_emit_word(e, arm64_b(0)) && add_fixup(e, at, label, ARM64_FIX_B26);
}
int arm64_emit_bl(Arm64Emit *e, int label) {
  size_t at = e->code.len;
  return arm64_emit_word(e, arm64_bl(0)) &&
         add_fixup(e, at, label, ARM64_FIX_B26);
}
int arm64_emit_bcond(Arm64Emit *e, Arm64Cond cond, int label) {
  size_t at = e->code.len;
  return arm64_emit_word(e, arm64_bcond(cond, 0)) &&
         add_fixup(e, at, label, ARM64_FIX_IMM19);
}
int arm64_emit_cbz(Arm64Emit *e, int is64, Arm64Reg rt, int label) {
  size_t at = e->code.len;
  return arm64_emit_word(e, arm64_cbz(is64, rt, 0)) &&
         add_fixup(e, at, label, ARM64_FIX_IMM19);
}
int arm64_emit_cbnz(Arm64Emit *e, int is64, Arm64Reg rt, int label) {
  size_t at = e->code.len;
  return arm64_emit_word(e, arm64_cbnz(is64, rt, 0)) &&
         add_fixup(e, at, label, ARM64_FIX_IMM19);
}

int arm64_emit_label_address(Arm64Emit *e, Arm64Reg rd, int label) {
  if (!e->code_vaddr) {
    arm64_fail(e, "taking a function's address needs a fixed load address, "
                  "which only the self-contained executable has");
    return 0;
  }
  size_t at = e->code.len;
  int ok = arm64_emit_word(e, arm64_movz(1, rd, 0, 0)) &&
           arm64_emit_word(e, arm64_movk(1, rd, 0, 1)) &&
           arm64_emit_word(e, arm64_movk(1, rd, 0, 2)) &&
           arm64_emit_word(e, arm64_movk(1, rd, 0, 3));
  return ok && add_fixup(e, at, label, ARM64_FIX_ABS64_MOV);
}

int arm64_emit_finalize(Arm64Emit *e) {
  if (e->error) {
    return 0;
  }
  for (int i = 0; i < e->fixup_count; i++) {
    Arm64Fixup *f = &e->fixups[i];
    if (f->label < 0 || f->label >= e->label_count || !e->label_bound[f->label]) {
      arm64_fail(e, "branch at +0x%lx targets a label that was never bound",
                 (unsigned long)f->at);
      return 0;
    }
    if (f->kind == ARM64_FIX_PAGE21 || f->kind == ARM64_FIX_LO12 ||
        f->kind == ARM64_FIX_ABS64) {
      if (!arm64_patch_address(e, f->at, f->kind, f->shift,
                               e->code_vaddr +
                                   (uint64_t)e->label_off[f->label] +
                                   (uint64_t)f->addend)) {
        return 0;
      }
      continue;
    }
    if (f->kind == ARM64_FIX_ABS64_MOV) {
      uint64_t address = e->code_vaddr + (uint64_t)e->label_off[f->label];
      for (int part = 0; part < 4; part++) {
        uint32_t word;
        memcpy(&word, e->code.data + f->at + (size_t)part * 4, 4);
        word = (word & ~(0xFFFFu << 5)) |
               ((uint32_t)((address >> (16 * part)) & 0xFFFF) << 5);
        memcpy(e->code.data + f->at + (size_t)part * 4, &word, 4);
      }
      continue;
    }
    long disp = (long)e->label_off[f->label] + (long)f->addend - (long)f->at;
    long words = disp >> 2;
    uint32_t word;
    memcpy(&word, e->code.data + f->at, 4);
    if (f->kind == ARM64_FIX_B26) {
      if (words < -(1L << 25) || words >= (1L << 25)) {
        arm64_fail(e, "B/BL displacement %ld bytes exceeds the +/-128MB range",
                   disp);
        return 0;
      }
      word = (word & ~0x03FFFFFFu) | ((uint32_t)words & 0x03FFFFFFu);
    } else {
      if (words < -(1L << 18) || words >= (1L << 18)) {
        arm64_fail(e,
                   "conditional branch displacement %ld bytes exceeds the "
                   "+/-1MB range",
                   disp);
        return 0;
      }
      word = (word & ~(0x7FFFFu << 5)) | (((uint32_t)words & 0x7FFFFu) << 5);
    }
    memcpy(e->code.data + f->at, &word, 4);
  }
  return 1;
}

int arm64_emit_prologue(Arm64Emit *e, int frame_bytes, const Arm64Reg *saved,
                        int n_saved) {
  if (frame_bytes < 0 || (frame_bytes & 15) != 0) {
    arm64_fail(e, "frame size %d is negative or not 16-byte aligned",
               frame_bytes);
    return 0;
  }
  int ok = arm64_emit_word(e, arm64_stp_pre(1, ARM64_X29, ARM64_X30, ARM64_SP,
                                            -16)) &&
           arm64_emit_word(e, arm64_mov_sp(ARM64_X29, ARM64_SP));
  if (ok && frame_bytes > 0 && frame_bytes <= 4095) {
    ok = arm64_emit_word(e, arm64_sub_imm(1, ARM64_SP, ARM64_SP,
                                          (uint32_t)frame_bytes, 0));
  } else if (ok && frame_bytes > 4095) {
    uint32_t v = (uint32_t)frame_bytes;
    if (v > 0xFFFFFF) {
      arm64_fail(e, "frame of %d bytes exceeds the 16MB prologue reach",
                 frame_bytes);
      return 0;
    }
    ok = arm64_emit_word(e, arm64_sub_imm(1, ARM64_SP, ARM64_SP, v & 0xFFF,
                                          0)) &&
         arm64_emit_word(e, arm64_sub_imm(1, ARM64_SP, ARM64_SP, v >> 12, 1));
  }
  for (int i = 0; ok && i < n_saved; i++) {
    ok = arm64_emit_word(e, arm64_str_imm(1, saved[i], ARM64_SP, 8 * i));
  }
  if (!ok) {
    e->error = 1;
  }
  return ok;
}

int arm64_emit_epilogue(Arm64Emit *e, int frame_bytes, const Arm64Reg *saved,
                        int n_saved) {
  (void)frame_bytes;
  int ok = 1;
  for (int i = 0; ok && i < n_saved; i++) {
    ok = arm64_emit_word(e, arm64_ldr_imm(1, saved[i], ARM64_SP, 8 * i));
  }
  ok = ok && arm64_emit_word(e, arm64_mov_sp(ARM64_SP, ARM64_X29)) &&
       arm64_emit_word(e, arm64_ldp_post(1, ARM64_X29, ARM64_X30, ARM64_SP,
                                         16)) &&
       arm64_emit_word(e, arm64_ret(ARM64_X30));
  if (!ok) {
    e->error = 1;
  }
  return ok;
}

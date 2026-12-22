#include "isa/isa.h"

#include <inttypes.h>
#include <string.h>

static uint64_t emu_mask(int width) {
  return width >= 64 ? ~0ull : ((1ull << width) - 1);
}

static int first_width_used(const IsaDesc *d, int bits) {
  for (size_t i = 0; i < d->insn_count; i++) {
    if (d->insns[i].word_bits[0] == bits) {
      return 1;
    }
  }
  return 0;
}

static const char *bool_word(int value) { return value ? "true" : "false"; }

static int word_read(const IsaInsn *insn, int word) {
  for (size_t o = 0; o < insn->operand_count; o++) {
    for (size_t s = 0; s < insn->operands[o].slice_count; s++) {
      if (insn->operands[o].slices[s].word == word) {
        return 1;
      }
    }
  }
  return 0;
}

static void emit_operand(FILE *out, const IsaDesc *d, const IsaInsn *insn,
                         size_t index) {
  const IsaOperand *op = &insn->operands[index];
  fprintf(out, "    var raw%zu: uint64 = 0", index);
  for (size_t s = 0; s < op->slice_count; s++) {
    const IsaSlice *slice = &op->slices[s];
    fprintf(out, " | (((w%d >> %d) & 0x%" PRIx64 ") << %d)", slice->word,
            slice->word_lo, emu_mask(slice->width), slice->value_lo);
  }
  fprintf(out, ";\n");
  if (op->is_signed && op->value_bits < 64) {
    fprintf(out,
            "    raw%zu = (uint64)(((int64)(raw%zu << %d)) >> %d);\n", index,
            index, 64 - op->value_bits, 64 - op->value_bits);
  }
  if (op->kind == ISA_OPERAND_PCREL) {
    fprintf(out, "    raw%zu = at + raw%zu;\n", index, index);
  }
  if (op->kind == ISA_OPERAND_REG || op->kind == ISA_OPERAND_NAMED) {
    int count = op->kind == ISA_OPERAND_REG ? d->classes[op->reg_class].count
                                            : d->named[op->named].count;
    if (op->value_bits >= 63 || (1ll << op->value_bits) > count) {
      fprintf(out,
              "    if (raw%zu >= %d) { isa_fault(4, at); return -1; }\n",
              index, count);
    }
  }
  if (op->kind == ISA_OPERAND_IMM && op->is_signed) {
    fprintf(out, "    var v%zu: %s = (%s)(int64)raw%zu;\n", index,
            op->type_name, op->type_name, index);
  } else if (op->kind == ISA_OPERAND_IMM && op->type_bits == 1) {
    fprintf(out, "    var v%zu: %s = raw%zu != 0;\n", index, op->type_name,
            index);
  } else {
    fprintf(out, "    var v%zu: %s = (%s)raw%zu;\n", index, op->type_name,
            op->type_name, index);
  }
}

static void emit_insn(FILE *out, const IsaDesc *d, const IsaInsn *insn) {
  int big = d->big_endian;
  fprintf(out, "  if ((f%d & 0x%" PRIx64 ") == 0x%" PRIx64 ") {\n",
          insn->word_bits[0], insn->mask[0], insn->value[0]);
  fprintf(out, "    if (!mem.inside(at, %zu)) { isa_fault(3, at); return -1; }\n",
          insn->length);
  if (word_read(insn, 0)) {
    fprintf(out, "    var w0: uint64 = f%d;\n", insn->word_bits[0]);
  }
  {
    size_t offset = (size_t)insn->word_bits[0] / 8;
    for (int w = 1; w < insn->word_count; w++) {
      if (!word_read(insn, w) && !insn->mask[w]) {
        offset += (size_t)insn->word_bits[w] / 8;
        continue;
      }
      fprintf(out, "    var w%d: uint64 = mem.peek(at + %zu, %d, %s);\n", w,
              offset, insn->word_bits[w] / 8, bool_word(big));
      if (insn->mask[w]) {
        fprintf(out,
                "    if ((w%d & 0x%" PRIx64 ") != 0x%" PRIx64
                ") { isa_fault(4, at); return -1; }\n",
                w, insn->mask[w], insn->value[w]);
      }
      offset += (size_t)insn->word_bits[w] / 8;
    }
  }
  for (size_t o = 0; o < insn->operand_count; o++) {
    emit_operand(out, d, insn, o);
  }
  fprintf(out, "    m->%s = (uint%d)(at + %zu);\n", d->pc_field, d->pc_bits,
          insn->length);
  if (insn->delay > 0) {
    fprintf(out,
            "    if (__isa_pending > 0) { isa_fault(4, at); return -1; }\n");
  }
  fprintf(out, "    %s(m", insn->function);
  for (size_t o = 0; o < insn->operand_count; o++) {
    fprintf(out, ", v%zu", o);
  }
  fprintf(out, ");\n");
  if (insn->delay > 0) {
    fprintf(out,
            "    if ((uint64)m->%s != at + %zu) {\n"
            "      __isa_target = (uint64)m->%s;\n"
            "      __isa_pending = %d;\n"
            "      m->%s = (uint%d)(at + %zu);\n"
            "    }\n",
            d->pc_field, insn->length, d->pc_field, insn->delay, d->pc_field,
            d->pc_bits, insn->length);
  }
  fprintf(out, "    return %lld;\n  }\n", insn->cycles);
}

int isa_emulator_source(const IsaDesc *d, const char *isa_path, FILE *out) {
  static const int widths[] = {8, 16, 24, 32, 40, 48, 56, 64};
  fprintf(out, "import \"");
  for (const char *p = isa_path; *p; p++) {
    fputc(*p == '\\' ? '/' : *p, out);
  }
  fprintf(out, "\";\nimport \"std/isa\";\nimport \"std/io\";\n\n");
  fprintf(out, "fn __isa_bus(address: uint64, width: int64, value: uint64, "
               "store: bool) -> uint64 {\n");
  for (size_t k = 0; k < d->device_count; k++) {
    const IsaDevice *dev = &d->devices[k];
    fprintf(out,
            "  if (address >= 0x%" PRIx64 " && address - 0x%" PRIx64
            " < 0x%" PRIx64 ") {\n    return %s(address - 0x%" PRIx64
            ", width, value, store);\n  }\n",
            dev->base, dev->base, dev->size, dev->function, dev->base);
  }
  fprintf(out, "  isa_fault(if (store) 2 else 1, address);\n  return 0;\n}\n\n");
  fprintf(out, "var __isa_pending: int64 = 0;\nvar __isa_target: uint64 = 0;\n\n");
  fprintf(out, "fn __isa_step(m: %s*) -> int64 {\n", d->state);
  fprintf(out, "  var mem: Memory = m->%s;\n", d->memory_field);
  fprintf(out, "  var at: uint64 = (uint64)m->%s;\n", d->pc_field);
  fprintf(out, "  if (!mem.inside(at, 1)) { isa_fault(3, at); return -1; }\n");
  for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
    if (first_width_used(d, widths[i])) {
      fprintf(out, "  var f%d: uint64 = mem.peek(at, %d, %s);\n", widths[i],
              widths[i] / 8, bool_word(d->big_endian));
    }
  }
  for (size_t i = 0; i < d->insn_count; i++) {
    emit_insn(out, d, &d->insns[i]);
  }
  fprintf(out, "  isa_fault(4, at);\n  return -1;\n}\n\n");
  fprintf(out,
          "fn __isa_same(a: cstring, b: string) -> bool {\n"
          "  var p: uint8* = (uint8*)a;\n"
          "  for i: int64 in 0..b.length {\n"
          "    if (p[i] != (uint8)b[i]) { return false; }\n"
          "  }\n"
          "  return p[b.length] == 0;\n"
          "}\n\n"
          "fn __isa_number(a: cstring) -> int64 {\n"
          "  var p: uint8* = (uint8*)a;\n"
          "  var out: int64 = 0;\n"
          "  var i: int64 = 0;\n"
          "  while (p[i] >= 48 && p[i] <= 57) {\n"
          "    out = out * 10 + (int64)(p[i] - 48);\n"
          "    i = i + 1;\n"
          "  }\n"
          "  return out;\n"
          "}\n\n");
  fprintf(out,
          "fn main(argc: int32, argv: cstring*) -> int32 {\n"
          "  if (argc < 2) {\n"
          "    println_err(\"usage: emulator <image> [--stats] [--steps N]\");\n"
          "    return 2;\n"
          "  }\n"
          "  var stats: bool = false;\n"
          "  var limit: int64 = 4000000000;\n"
          "  var k: int32 = 2;\n"
          "  while (k < argc) {\n"
          "    if (__isa_same(argv[k], \"--stats\")) { stats = true; }\n"
          "    if (__isa_same(argv[k], \"--steps\") && k + 1 < argc) {\n"
          "      limit = __isa_number(argv[k + 1]);\n"
          "      k = k + 1;\n"
          "    }\n"
          "    k = k + 1;\n"
          "  }\n");
  fprintf(out, "  var m: %s;\n", d->state);
  fprintf(out,
          "  m.%s = isa_memory(0x%" PRIx64 ", 0x%" PRIx64 ");\n"
          "  var entry: uint64 = 0x%" PRIx64 ";\n"
          "  var loaded: int64 = isa_load(m.%s, argv[1], 0x%" PRIx64
          ", &entry);\n"
          "  if (loaded < 0) {\n"
          "    println_err(\"%s: cannot load the image ({loaded})\");\n"
          "    return 2;\n"
          "  }\n"
          "  m.%s = (uint%d)entry;\n",
          d->memory_field, d->ram_base, d->ram_bytes, d->reset,
          d->memory_field, d->load_address, d->name, d->pc_field, d->pc_bits);
  fprintf(out, "  isa_set_bus(__isa_bus);\n");
  fprintf(out,
          "  var steps: int64 = 0;\n"
          "  var cycles: int64 = 0;\n"
          "  while (!isa_halted()) {\n"
          "    var was: int64 = __isa_pending;\n"
          "    var spent: int64 = __isa_step(&m);\n"
          "    if (spent < 0) { break; }\n"
          "    if (was > 0) {\n"
          "      __isa_pending = was - 1;\n"
          "      if (__isa_pending == 0) { m.%s = (uint%d)__isa_target; }\n"
          "    }\n"
          "    cycles = cycles + spent;\n"
          "    steps = steps + 1;\n"
          "    if (steps >= limit) {\n"
          "      println_err(\"%s: still running after {steps} instructions\");\n"
          "      return 125;\n"
          "    }\n"
          "  }\n"
          "  if (stats) {\n"
          "    println_err(\"{steps} instructions, {cycles} cycles\");\n"
          "  }\n"
          "  if (isa_fault_of() != 0) {\n"
          "    var kind: int64 = isa_fault_of();\n"
          "    var what: string = \"an illegal instruction\";\n"
          "    if (kind == 1) { what = \"a load from unmapped memory\"; }\n"
          "    if (kind == 2) { what = \"a store to unmapped memory\"; }\n"
          "    if (kind == 3) { what = \"a fetch from unmapped memory\"; }\n"
          "    if (kind == 5) {\n"
          "      println_err(\"%s: trap with cause {isa_fault_at()} before pc "
          "0x{isa_hex((uint64)m.%s)}, after {steps} instructions\");\n"
          "      return 124;\n"
          "    }\n"
          "    println_err(\"%s: {what} at 0x{isa_hex(isa_fault_at())}, pc "
          "0x{isa_hex((uint64)m.%s)}, after {steps} instructions\");\n"
          "    return 124;\n"
          "  }\n"
          "  return (int32)(isa_exit_code() & 255);\n"
          "}\n",
          d->pc_field, d->pc_bits, d->name, d->name, d->pc_field, d->name,
          d->pc_field);
  return !ferror(out);
}

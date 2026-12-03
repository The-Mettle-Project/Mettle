#include "codegen/binary/riscv.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UF2_MAGIC_START0 0x0A324655u
#define UF2_MAGIC_START1 0x9E5D5157u
#define UF2_MAGIC_END 0x0AB16F30u
#define UF2_FLAG_FAMILY_ID_PRESENT 0x00002000u
#define UF2_BLOCK 512u
#define UF2_DATA_BYTES 476u
#define UF2_PAYLOAD 256u

#define WRAP_BASE 0x80000000u
#define WRAP_READ 0x84000000u
#define WRAP_RAM 0x87000000u
#define WRAP_RAM_END 0x88000000u
#define WRAP_MARK0 0x7474656Du
#define WRAP_MARK3 0x6C61746Du
#define WRAP_FAMILY 0x4D455454u

static int g_pass = 0;
static int g_fail = 0;

static void check(int ok, const char *fmt, ...) {
  va_list ap;
  if (ok) {
    g_pass++;
    return;
  }
  g_fail++;
  printf("FAIL: ");
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
}

typedef struct {
  unsigned char *bytes;
  size_t size;
} Blob;

static int read_blob(const char *path, Blob *blob) {
  FILE *file = fopen(path, "rb");
  long size;
  blob->bytes = NULL;
  blob->size = 0;
  if (!file) {
    return 0;
  }
  if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  blob->bytes = (unsigned char *)malloc(size ? (size_t)size : 1);
  if (!blob->bytes ||
      fread(blob->bytes, 1, (size_t)size, file) != (size_t)size) {
    fclose(file);
    return 0;
  }
  blob->size = (size_t)size;
  fclose(file);
  return 1;
}

static int write_blob(const char *path, const unsigned char *bytes,
                      size_t size) {
  FILE *file = fopen(path, "wb");
  int ok;
  if (!file) {
    return 0;
  }
  ok = fwrite(bytes, 1, size, file) == size;
  return fclose(file) == 0 && ok;
}

static uint32_t word_at(const Blob *blob, size_t offset) {
  const unsigned char *p = blob->bytes + offset;
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint32_t pair_value(uint32_t pc, const RiscvInst *hi,
                           const RiscvInst *lo) {
  return pc + (uint32_t)(hi->imm << 12) + (uint32_t)lo->imm;
}

static uint32_t stack_setup(const Blob *blob, size_t offset, uint32_t pc,
                            int xlen) {
  RiscvInst hi;
  RiscvInst lo;
  RiscvInst first;
  if (offset + 4 <= blob->size &&
      riscv_decode(xlen, word_at(blob, offset), &first) &&
      first.op == RISCV_OP_CSRRCI && first.rd == 0 && first.csr == 0x300) {
    offset += 4;
    pc += 4;
  }
  if (offset + 8 > blob->size ||
      !riscv_decode(xlen, word_at(blob, offset), &hi) ||
      !riscv_decode(xlen, word_at(blob, offset + 4), &lo) ||
      hi.op != RISCV_OP_AUIPC || hi.rd != RISCV_SP ||
      lo.op != RISCV_OP_ADDI || lo.rd != RISCV_SP || lo.rs1 != RISCV_SP) {
    return 0;
  }
  return pair_value(pc, &hi, &lo);
}

typedef struct {
  const char *name;
  int xlen;
  uint32_t exec_base;
  uint32_t read_base;
  uint32_t ram_base;
  uint32_t ram_end;
  size_t code_start;
} Mapping;

typedef struct {
  size_t code_end;
  size_t calls;
  size_t loads;
  size_t addresses;
  size_t read_refs;
} ScanResult;

typedef enum { REF_JUMP = 0, REF_ACCESS, REF_ADDRESS } RefKind;

static int is_access(RiscvOp op) {
  switch (op) {
  case RISCV_OP_LB:
  case RISCV_OP_LH:
  case RISCV_OP_LW:
  case RISCV_OP_LBU:
  case RISCV_OP_LHU:
  case RISCV_OP_SB:
  case RISCV_OP_SH:
  case RISCV_OP_SW:
  case RISCV_OP_LWU:
  case RISCV_OP_LD:
  case RISCV_OP_SD:
    return 1;
  default:
    return 0;
  }
}

static int in_range(uint32_t value, uint32_t from, size_t length) {
  return value >= from && value - from < length;
}

static int in_ram(const Mapping *map, uint32_t value) {
  return value >= map->ram_base && value <= map->ram_end;
}

static size_t read_offset(const Mapping *map, const Blob *blob,
                          uint32_t value) {
  if (in_range(value, map->read_base, blob->size)) {
    return value - map->read_base;
  }
  return (size_t)-1;
}

static void judge(const Mapping *map, const Blob *blob, size_t code_end,
                  size_t at, RefKind kind, uint32_t value, uint32_t align) {
  int code = in_range(value, map->exec_base + (uint32_t)map->code_start,
                      code_end - map->code_start) &&
             value % align == 0;
  int data = in_range(value, map->read_base + (uint32_t)code_end,
                      blob->size - code_end) ||
             in_ram(map, value);
  if (kind == REF_JUMP) {
    check(code, "%s: the jump at offset 0x%zx goes to 0x%08x, outside the "
                "code at 0x%08x + [0x%zx, 0x%zx)",
          map->name, at, value, map->exec_base, map->code_start, code_end);
  } else if (kind == REF_ACCESS) {
    check(data, "%s: the load or store at offset 0x%zx reaches 0x%08x, "
                "which is neither RAM nor stored data through 0x%08x",
          map->name, at, value, map->read_base);
  } else {
    data |= value == map->read_base + (uint32_t)blob->size;
    check(code || data, "%s: the address taken at offset 0x%zx, 0x%08x, is "
                        "in neither mapping where it belongs",
          map->name, at, value);
  }
}

typedef struct {
  size_t at;
  RefKind kind;
  uint32_t value;
} Ref;

static RefKind pair_kind(const RiscvInst *lo) {
  if (lo->op == RISCV_OP_JALR) {
    return REF_JUMP;
  }
  return is_access(lo->op) ? REF_ACCESS : REF_ADDRESS;
}

static int decode_at(const Mapping *map, const Blob *blob, size_t offset,
                     size_t limit, RiscvInst *inst, size_t *length) {
  RiscvIsa isa;
  uint32_t half;
  isa.xlen = map->xlen;
  isa.extensions = RISCV_EXT_I | RISCV_EXT_M | RISCV_EXT_C | RISCV_EXT_ZBA |
                   RISCV_EXT_ZBB | RISCV_EXT_ZBS | RISCV_EXT_ZICOND |
                   RISCV_EXT_ZCB | RISCV_EXT_ZCMP | RISCV_EXT_ZICSR |
                   RISCV_EXT_ZIFENCEI;
  *length = 0;
  if (offset + 2 > limit) {
    return 0;
  }
  half =
      (uint32_t)blob->bytes[offset] | ((uint32_t)blob->bytes[offset + 1] << 8);
  if (riscv_instruction_length(half) == 2) {
    *length = 2;
    return riscv_decode16(&isa, (uint16_t)half, inst);
  }
  *length = 4;
  return offset + 4 <= limit &&
         riscv_decode(map->xlen, word_at(blob, offset), inst);
}

static size_t collect(const Mapping *map, const Blob *blob, Ref *refs,
                      size_t *count, size_t *bound, int *compressed) {
  size_t offset = map->code_start;
  size_t length = 0;
  *count = 0;
  *bound = blob->size;
  *compressed = 0;
  while (offset + 2 <= *bound) {
    RiscvInst inst;
    RiscvInst next;
    uint32_t pc = map->exec_base + (uint32_t)offset;
    if (!decode_at(map, blob, offset, *bound, &inst, &length)) {
      break;
    }
    *compressed |= length == 2;
    if (inst.op == RISCV_OP_JAL) {
      refs[*count].at = offset;
      refs[*count].kind = REF_JUMP;
      refs[(*count)++].value = pc + (uint32_t)inst.imm;
    } else if (length == 4 && inst.op == RISCV_OP_AUIPC &&
               offset + 8 <= blob->size &&
               riscv_decode(map->xlen, word_at(blob, offset + 4), &next) &&
               next.rs1 == inst.rd && next.op != RISCV_OP_LUI &&
               next.op != RISCV_OP_AUIPC && next.op != RISCV_OP_JAL) {
      uint32_t value = pair_value(pc, &inst, &next);
      size_t stored = read_offset(map, blob, value);
      RefKind kind = pair_kind(&next);
      if (stored < *bound && stored >= map->code_start) {
        *bound = stored;
      }
      refs[*count].at = offset;
      refs[*count].kind = kind;
      refs[(*count)++].value = value;
    }
    offset += length;
  }
  return offset < *bound ? offset : *bound;
}

static ScanResult scan(const Mapping *map, const Blob *blob) {
  ScanResult result;
  size_t capacity = blob->size / 2 + 1;
  Ref *refs = (Ref *)calloc(capacity, sizeof(Ref));
  size_t count = 0;
  size_t bound = 0;
  size_t i;
  int compressed = 0;
  memset(&result, 0, sizeof(result));
  if (!refs) {
    check(0, "%s: out of memory", map->name);
    return result;
  }
  result.code_end = collect(map, blob, refs, &count, &bound, &compressed);
  check(result.code_end > map->code_start + 8,
        "%s: the code after the header is only %zu bytes", map->name,
        result.code_end - map->code_start);
  for (i = 0; i < count; i++) {
    judge(map, blob, result.code_end, refs[i].at, refs[i].kind,
          refs[i].value, compressed ? 2u : 4u);
    result.calls += refs[i].kind == REF_JUMP;
    result.loads += refs[i].kind == REF_ACCESS;
    result.addresses += refs[i].kind == REF_ADDRESS;
    result.read_refs +=
        refs[i].kind != REF_JUMP &&
        in_range(refs[i].value, map->read_base + (uint32_t)result.code_end,
                 blob->size - result.code_end);
  }
  free(refs);
  printf("%s: code is file offsets 0x%zx to 0x%zx; %zu jumps, %zu loads and "
         "stores, %zu addresses taken, %zu of them to stored data through "
         "0x%08x\n",
         map->name, map->code_start, result.code_end, result.calls,
         result.loads, result.addresses, result.read_refs, map->read_base);
  return result;
}

static int check_uf2(const char *name, const Blob *uf2, const Blob *raw,
                     uint32_t base, uint32_t family, unsigned char *unpacked) {
  size_t count = uf2->size / UF2_BLOCK;
  size_t i;
  size_t j;
  int failed = g_fail;
  check(uf2->size % UF2_BLOCK == 0 && count > 0,
        "%s: the UF2 file is %zu bytes, not whole 512-byte blocks", name,
        uf2->size);
  check(raw->size == count * UF2_PAYLOAD,
        "%s: %zu blocks of 256 bytes do not make the %zu-byte raw image",
        name, count, raw->size);
  for (i = 0; i < count && raw->size == count * UF2_PAYLOAD; i++) {
    size_t at = i * UF2_BLOCK;
    int padding = 1;
    check(word_at(uf2, at) == UF2_MAGIC_START0 &&
              word_at(uf2, at + 4) == UF2_MAGIC_START1 &&
              word_at(uf2, at + 508) == UF2_MAGIC_END,
          "%s: block %zu has the wrong magic numbers", name, i);
    check(word_at(uf2, at + 8) == UF2_FLAG_FAMILY_ID_PRESENT,
          "%s: block %zu has flags 0x%08x, not the family-id flag alone",
          name, i, word_at(uf2, at + 8));
    check(word_at(uf2, at + 12) == base + (uint32_t)(i * UF2_PAYLOAD),
          "%s: block %zu targets 0x%08x", name, i, word_at(uf2, at + 12));
    check(word_at(uf2, at + 16) == UF2_PAYLOAD,
          "%s: block %zu carries %u bytes", name, i, word_at(uf2, at + 16));
    check(word_at(uf2, at + 20) == (uint32_t)i &&
              word_at(uf2, at + 24) == (uint32_t)count,
          "%s: block %zu is numbered %u of %u", name, i,
          word_at(uf2, at + 20), word_at(uf2, at + 24));
    check(word_at(uf2, at + 28) == family,
          "%s: block %zu names family 0x%08x, not 0x%08x", name, i,
          word_at(uf2, at + 28), family);
    for (j = UF2_PAYLOAD; j < UF2_DATA_BYTES; j++) {
      padding &= uf2->bytes[at + 32 + j] == 0;
    }
    check(padding, "%s: block %zu's data past its payload is not zero",
          name, i);
    memcpy(unpacked + i * UF2_PAYLOAD, uf2->bytes + at + 32, UF2_PAYLOAD);
  }
  check(raw->size == count * UF2_PAYLOAD &&
            memcmp(unpacked, raw->bytes, raw->size) == 0,
        "%s: the UF2 payloads put together differ from the raw image", name);
  printf("%s: %zu UF2 blocks at 0x%08x, family 0x%08x\n", name, count, base,
         family);
  return g_fail == failed;
}

static void write_wrapped(const char *outdir, const unsigned char *unpacked,
                          size_t size, size_t code_end) {
  char path[1024];
  snprintf(path, sizeof(path), "%s/unpacked.bin", outdir);
  check(write_blob(path, unpacked, size), "wrapped: could not write %s",
        path);
  snprintf(path, sizeof(path), "%s/code.bin", outdir);
  check(write_blob(path, unpacked, code_end), "wrapped: could not write %s",
        path);
}

static void check_wrapped(int xlen, const char *raw_path,
                          const char *uf2_path, const char *outdir) {
  Blob raw;
  Blob uf2;
  Mapping map;
  ScanResult result;
  unsigned char *unpacked;
  uint32_t entry = WRAP_BASE + 16u;
  if (!read_blob(raw_path, &raw) || !read_blob(uf2_path, &uf2) ||
      raw.size < 64) {
    check(0, "wrapped: could not read %s and %s", raw_path, uf2_path);
    return;
  }
  check(word_at(&raw, 0) == WRAP_MARK0 && word_at(&raw, 4) == entry &&
            word_at(&raw, 8) == WRAP_RAM_END && word_at(&raw, 12) == WRAP_MARK3,
        "wrapped: header is %08x %08x %08x %08x", word_at(&raw, 0),
        word_at(&raw, 4), word_at(&raw, 8), word_at(&raw, 12));
  check(stack_setup(&raw, 16, entry, xlen) == WRAP_RAM_END,
        "wrapped: the instruction at offset 16 is not `la sp` to 0x%08x",
        WRAP_RAM_END);
  memset(&map, 0, sizeof(map));
  map.name = raw_path;
  map.xlen = xlen;
  map.exec_base = WRAP_BASE;
  map.read_base = WRAP_READ;
  map.ram_base = WRAP_RAM;
  map.ram_end = WRAP_RAM_END;
  map.code_start = 16;
  result = scan(&map, &raw);
  check(result.read_refs > 0, "wrapped: nothing is read through 0x%08x",
        WRAP_READ);
  unpacked = (unsigned char *)calloc(uf2.size / 2 + 1, 1);
  if (unpacked &&
      check_uf2("wrapped", &uf2, &raw, WRAP_BASE, WRAP_FAMILY, unpacked)) {
    write_wrapped(outdir, unpacked, raw.size, result.code_end);
  }
  free(unpacked);
  free(raw.bytes);
  free(uf2.bytes);
}

int main(int argc, char **argv) {
  if (argc == 6 && strcmp(argv[1], "wrapped") == 0 &&
      (strcmp(argv[2], "32") == 0 || strcmp(argv[2], "64") == 0)) {
    check_wrapped(atoi(argv[2]), argv[3], argv[4], argv[5]);
  } else {
    fprintf(stderr,
            "usage: %s wrapped <32|64> <image.bin> <image.uf2> <outdir>\n",
            argv[0]);
    return 2;
  }
  printf("%d passed, %d failed\n", g_pass, g_fail);
  printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
  return g_fail ? 1 : 0;
}

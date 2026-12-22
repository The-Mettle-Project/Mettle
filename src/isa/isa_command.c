#include "isa/isa.h"
#include "runtime/owned.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define ISA_SEPARATOR '\\'
#else
#define ISA_SEPARATOR '/'
#endif

static char *read_whole(const char *path, size_t *length) {
  FILE *f = fopen(path, "rb");
  char *data;
  long size;
  if (!f) {
    return NULL;
  }
  if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
      fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    return NULL;
  }
  data = malloc((size_t)size + 1);
  if (!data) {
    fclose(f);
    return NULL;
  }
  if (fread(data, 1, (size_t)size, f) != (size_t)size) {
    fclose(f);
    free(data);
    return NULL;
  }
  fclose(f);
  data[size] = '\0';
  if (length) {
    *length = (size_t)size;
  }
  return data;
}

static int write_whole(const char *path, const void *data, size_t length) {
  FILE *f = fopen(path, "wb");
  int ok;
  if (!f) {
    return 0;
  }
  ok = fwrite(data, 1, length, f) == length;
  ok = fclose(f) == 0 && ok;
  return ok;
}

static void report(const IsaError *error) {
  if (error->where.filename && error->where.line) {
    fprintf(stderr, "%s:%zu:%zu: error[%s]: %s\n", error->where.filename,
            error->where.line, error->where.column ? error->where.column : 1,
            error->code[0] ? error->code : "N0101", error->message);
  } else {
    fprintf(stderr, "error[%s]: %s\n", error->code[0] ? error->code : "N0101",
            error->message);
  }
}

static const char *option_value(int argc, char **argv, const char *name) {
  for (int i = 0; i + 1 < argc; i++) {
    if (strcmp(argv[i], name) == 0) {
      return argv[i + 1];
    }
  }
  return NULL;
}

static int has_flag(int argc, char **argv, const char *name) {
  for (int i = 0; i < argc; i++) {
    if (strcmp(argv[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

static const char *positional(int argc, char **argv, int index) {
  int seen = 0;
  for (int i = 0; i < argc; i++) {
    if (argv[i][0] == '-' && argv[i][1]) {
      if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--base") == 0 ||
          strcmp(argv[i], "--count") == 0 || strcmp(argv[i], "--steps") == 0 ||
          strcmp(argv[i], "--origin") == 0) {
        i++;
      }
      continue;
    }
    if (seen++ == index) {
      return argv[i];
    }
  }
  return NULL;
}

static void put16(unsigned char *p, uint64_t v, int big) {
  for (int k = 0; k < 2; k++) {
    p[k] = (unsigned char)(v >> (big ? 8 * (1 - k) : 8 * k));
  }
}

static void put32(unsigned char *p, uint64_t v, int big) {
  for (int k = 0; k < 4; k++) {
    p[k] = (unsigned char)(v >> (big ? 8 * (3 - k) : 8 * k));
  }
}

static void put64(unsigned char *p, uint64_t v, int big) {
  for (int k = 0; k < 8; k++) {
    p[k] = (unsigned char)(v >> (big ? 8 * (7 - k) : 8 * k));
  }
}

int isa_write_elf(const IsaDesc *desc, const IsaImage *image, const char *path,
                  char *error, size_t error_size) {
  int wide = desc->word_bits > 32 || image->origin > 0xFFFFFFFFull;
  size_t header = wide ? 64 : 52;
  size_t phdr = wide ? 56 : 32;
  size_t offset = 0x1000;
  size_t total = offset + image->length;
  unsigned char *out = calloc(total, 1);
  int big = desc->big_endian;
  int ok;
  if (!out) {
    snprintf(error, error_size, "out of memory");
    return 0;
  }
  out[0] = 0x7F;
  out[1] = 'E';
  out[2] = 'L';
  out[3] = 'F';
  out[4] = (unsigned char)(wide ? 2 : 1);
  out[5] = (unsigned char)(big ? 2 : 1);
  out[6] = 1;
  put16(out + 16, 2, big);
  put16(out + 18, (uint64_t)desc->elf_machine, big);
  put32(out + 20, 1, big);
  if (wide) {
    put64(out + 24, image->origin, big);
    put64(out + 32, header, big);
    put64(out + 40, 0, big);
    put32(out + 48, 0, big);
    put16(out + 52, header, big);
    put16(out + 54, phdr, big);
    put16(out + 56, 1, big);
    put16(out + 58, 0, big);
    put32(out + header, 1, big);
    put32(out + header + 4, 7, big);
    put64(out + header + 8, offset, big);
    put64(out + header + 16, image->origin, big);
    put64(out + header + 24, image->origin, big);
    put64(out + header + 32, image->length, big);
    put64(out + header + 40, image->length, big);
    put64(out + header + 48, 0x1000, big);
  } else {
    put32(out + 24, image->origin, big);
    put32(out + 28, header, big);
    put32(out + 32, 0, big);
    put32(out + 36, 0, big);
    put16(out + 40, header, big);
    put16(out + 42, phdr, big);
    put16(out + 44, 1, big);
    put16(out + 46, 0, big);
    put32(out + header, 1, big);
    put32(out + header + 4, offset, big);
    put32(out + header + 8, image->origin, big);
    put32(out + header + 12, image->origin, big);
    put32(out + header + 16, image->length, big);
    put32(out + header + 20, image->length, big);
    put32(out + header + 24, 7, big);
    put32(out + header + 28, 0x1000, big);
  }
  memcpy(out + offset, image->bytes, image->length);
  ok = write_whole(path, out, total);
  free(out);
  if (!ok) {
    snprintf(error, error_size, "cannot write '%s'", path);
  }
  return ok;
}

static int verb_check(IsaDesc *desc, IRProgram *ir_program,
                      const char *isa_path) {
  IsaError error;
  isa_desc_print(stdout, desc);
  if (!isa_effects(desc, ir_program, &error)) {
    if (!error.where.filename) {
      error.where.filename = isa_path;
    }
    report(&error);
    return 1;
  }
  printf("effects, from the solver over every encodable operand:\n");
  isa_effects_print(stdout, desc);
  printf("checks: every encoding decodes back to its instruction and "
         "operands, no two encodings overlap, every instruction is defined "
         "for every operand it can encode, the calling convention names "
         "registers the machine has, and the machine loads, stores, branches "
         "and jumps\n");
  return 0;
}

static uint64_t parse_address(const char *text, uint64_t fallback) {
  char *stop = NULL;
  uint64_t v;
  if (!text) {
    return fallback;
  }
  v = strtoull(text, &stop, 0);
  return stop && !*stop ? v : fallback;
}

static int verb_asm(const IsaDesc *desc, int argc, char **argv) {
  const char *source = positional(argc, argv, 0);
  const char *output = option_value(argc, argv, "-o");
  uint64_t origin =
      parse_address(option_value(argc, argv, "--origin"), desc->load_address);
  IsaImage image;
  IsaError error;
  char *text;
  size_t length = 0;
  int ok;
  if (!source || !output) {
    fprintf(stderr, "usage: mettle isa asm <isa.mettle> <program.asm> -o "
                    "<image> [--elf] [--origin ADDR]\n");
    return 2;
  }
  text = read_whole(source, &length);
  if (!text) {
    fprintf(stderr, "error: cannot read '%s'\n", source);
    return 1;
  }
  ok = isa_assemble(desc, source, text, origin, &image, &error);
  free(text);
  if (!ok) {
    report(&error);
    return 1;
  }
  {
    size_t out_length = strlen(output);
    int elf = has_flag(argc, argv, "--elf") ||
              (out_length > 4 && strcmp(output + out_length - 4, ".elf") == 0);
    char message[256];
    if (elf) {
      ok = isa_write_elf(desc, &image, output, message, sizeof(message));
      if (!ok) {
        fprintf(stderr, "error: %s\n", message);
      }
    } else {
      ok = write_whole(output, image.bytes ? (const void *)image.bytes : "",
                       image.length);
      if (!ok) {
        fprintf(stderr, "error: cannot write '%s'\n", output);
      }
    }
  }
  isa_image_free(&image);
  return ok ? 0 : 1;
}

static void print_bytes_hex(FILE *out, const IsaDesc *desc,
                            const IsaInsn *insn, const unsigned char *bytes) {
  size_t at = 0;
  for (int w = 0; w < insn->word_count; w++) {
    int count = insn->word_bits[w] / 8;
    uint64_t word = 0;
    for (int k = 0; k < count; k++) {
      int shift = desc->big_endian ? 8 * (count - 1 - k) : 8 * k;
      word |= (uint64_t)bytes[at + (size_t)k] << shift;
    }
    fprintf(out, "%0*" PRIx64, count * 2, word);
    at += (size_t)count;
  }
}

static int verb_disasm(const IsaDesc *desc, int argc, char **argv) {
  const char *path = positional(argc, argv, 0);
  uint64_t base =
      parse_address(option_value(argc, argv, "--base"), desc->load_address);
  int aliases = !has_flag(argc, argv, "--raw");
  size_t length = 0;
  unsigned char *bytes;
  size_t at = 0;
  if (!path) {
    fprintf(stderr, "usage: mettle isa disasm <isa.mettle> <image> [--base "
                    "ADDR] [--raw]\n");
    return 2;
  }
  bytes = (unsigned char *)read_whole(path, &length);
  if (!bytes) {
    fprintf(stderr, "error: cannot read '%s'\n", path);
    return 1;
  }
  while (at < length) {
    const IsaInsn *insn = NULL;
    int64_t values[ISA_MAX_OPERANDS];
    char text[256];
    if (!isa_decode(desc, bytes + at, length - at, base + at, &insn, values)) {
      printf("0x%08" PRIx64 ":  %02x  .byte 0x%02x\n", base + at, bytes[at],
             bytes[at]);
      at++;
      continue;
    }
    if (isa_format(desc, insn, values, base + at, aliases, text,
                   sizeof(text)) < 0) {
      snprintf(text, sizeof(text), "%s ?", insn->name);
    }
    printf("0x%08" PRIx64 ":  ", base + at);
    print_bytes_hex(stdout, desc, insn, bytes + at);
    printf("  %s\n", text);
    at += insn->length;
  }
  free(bytes);
  return 0;
}

static uint64_t next_random(uint64_t *state) {
  uint64_t x = *state;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  *state = x;
  return x;
}

static int64_t sample_operand(const IsaDesc *desc, const IsaOperand *op,
                              int sample, uint64_t *state) {
  if (op->kind == ISA_OPERAND_REG) {
    int count = desc->classes[op->reg_class].count;
    if (sample == 0) {
      return 0;
    }
    if (sample == 1) {
      return count - 1;
    }
    return (int64_t)(next_random(state) % (uint64_t)count);
  }
  if (op->kind == ISA_OPERAND_NAMED) {
    const IsaNamed *named = &desc->named[op->named];
    for (int tries = 0; tries < 256; tries++) {
      int pick = (int)(next_random(state) % (uint64_t)named->count);
      if (named->names[pick][0]) {
        return pick;
      }
    }
    return 0;
  }
  {
    int64_t lo = isa_operand_min(op);
    int64_t hi = isa_operand_max(op);
    uint64_t step_mask = op->low_zero ? ((1ull << op->low_zero) - 1) : 0;
    int64_t v;
    switch (sample) {
    case 0:
      v = 0;
      break;
    case 1:
      v = lo;
      break;
    case 2:
      v = hi;
      break;
    case 3:
      v = op->is_signed ? -(int64_t)(step_mask + 1) : (int64_t)(step_mask + 1);
      break;
    case 4:
      v = (int64_t)(step_mask + 1);
      break;
    default: {
      uint64_t span = (uint64_t)hi - (uint64_t)lo;
      uint64_t r = next_random(state);
      v = span == UINT64_MAX ? (int64_t)r : lo + (int64_t)(r % (span + 1));
      break;
    }
    }
    v = (int64_t)((uint64_t)v & ~step_mask);
    if (v < lo) {
      v = lo;
    }
    if (v > hi) {
      v = (int64_t)((uint64_t)hi & ~step_mask);
    }
    return v;
  }
}

static int verb_corpus(const IsaDesc *desc, int argc, char **argv) {
  const char *dir = option_value(argc, argv, "-o");
  long count = strtol(option_value(argc, argv, "--count")
                          ? option_value(argc, argv, "--count")
                          : "48",
                      NULL, 10);
  uint64_t base =
      parse_address(option_value(argc, argv, "--base"), desc->load_address);
  char bin_path[4096];
  char txt_path[4096];
  FILE *bin;
  FILE *txt;
  uint64_t state = 0x9E3779B97F4A7C15ull;
  uint64_t address = base;
  size_t written = 0;
  int failed = 0;
  if (!dir || count < 1) {
    fprintf(stderr, "usage: mettle isa corpus <isa.mettle> -o <dir> [--count "
                    "N] [--base ADDR]\n");
    return 2;
  }
  (void)mettle_make_directory(dir);
  snprintf(bin_path, sizeof(bin_path), "%s%ccorpus.bin", dir, ISA_SEPARATOR);
  snprintf(txt_path, sizeof(txt_path), "%s%ccorpus.txt", dir, ISA_SEPARATOR);
  bin = fopen(bin_path, "wb");
  txt = fopen(txt_path, "wb");
  if (!bin || !txt) {
    fprintf(stderr, "error: cannot write the corpus in '%s'\n", dir);
    if (bin) {
      fclose(bin);
    }
    if (txt) {
      fclose(txt);
    }
    return 1;
  }
  for (size_t i = 0; i < desc->insn_count && !failed; i++) {
    const IsaInsn *insn = &desc->insns[i];
    for (long s = 0; s < count && !failed; s++) {
      int64_t values[ISA_MAX_OPERANDS];
      int64_t back[ISA_MAX_OPERANDS];
      unsigned char bytes[ISA_MAX_WORDS * 8];
      char text[256];
      char error[256];
      const IsaInsn *decoded = NULL;
      IsaImage image;
      IsaError asm_error;
      for (size_t o = 0; o < insn->operand_count; o++) {
        values[o] = sample_operand(desc, &insn->operands[o], (int)s, &state);
        if (insn->operands[o].kind == ISA_OPERAND_PCREL) {
          values[o] = (int64_t)(address + (uint64_t)values[o]);
        }
      }
      if (!isa_encode(desc, insn, values, address, bytes, error,
                      sizeof(error))) {
        fprintf(stderr, "error[N0108]: the corpus could not encode '%s': %s\n",
                insn->name, error);
        failed = 1;
        break;
      }
      if (!isa_decode(desc, bytes, insn->length, address, &decoded, back) ||
          decoded != insn ||
          memcmp(values, back, insn->operand_count * sizeof(int64_t)) != 0) {
        fprintf(stderr,
                "error[N0108]: '%s' encoded at 0x%" PRIx64
                " does not decode back to itself\n",
                insn->name, address);
        failed = 1;
        break;
      }
      if (isa_format(desc, insn, values, address, 1, text, sizeof(text)) < 0) {
        fprintf(stderr, "error[N0108]: '%s' cannot be printed\n", insn->name);
        failed = 1;
        break;
      }
      {
        char line[300];
        snprintf(line, sizeof(line), ".org 0x%" PRIx64 "\n%s\n", address,
                 text);
        if (!isa_assemble(desc, "corpus", line, address, &image, &asm_error)) {
          fprintf(stderr,
                  "error[N0108]: '%s' prints as '%s', and the assembler "
                  "refuses that: %s\n",
                  insn->name, text, asm_error.message);
          failed = 1;
          break;
        }
        if (image.length != insn->length ||
            memcmp(image.bytes, bytes, insn->length) != 0) {
          fprintf(stderr,
                  "error[N0108]: '%s' prints as '%s', which assembles to "
                  "different bytes\n",
                  insn->name, text);
          isa_image_free(&image);
          failed = 1;
          break;
        }
        isa_image_free(&image);
      }
      fwrite(bytes, 1, insn->length, bin);
      print_bytes_hex(txt, desc, insn, bytes);
      fprintf(txt, " %s\n", text);
      address += insn->length;
      written++;
    }
  }
  fclose(bin);
  fclose(txt);
  if (failed) {
    return 1;
  }
  printf("corpus: %zu instructions of '%s' in %s; each decodes back to "
         "itself and prints as text that assembles to the same bytes\n",
         written, desc->name, dir);
  return 0;
}

static uint64_t hash_bytes(uint64_t h, const void *data, size_t length) {
  const unsigned char *p = (const unsigned char *)data;
  for (size_t i = 0; i < length; i++) {
    h ^= p[i];
    h *= 0x100000001B3ull;
  }
  return h;
}

static char *directory_of(const char *path) {
  const char *slash = NULL;
  char *out;
  for (const char *p = path; *p; p++) {
    if (*p == '/' || *p == '\\') {
      slash = p;
    }
  }
  if (!slash) {
    out = malloc(2);
    if (out) {
      strcpy(out, ".");
    }
    return out;
  }
  out = malloc((size_t)(slash - path) + 1);
  if (out) {
    memcpy(out, path, (size_t)(slash - path));
    out[slash - path] = '\0';
  }
  return out;
}

static int build_emulator(const IsaDesc *desc, const char *isa_path,
                          const char *self_path, const char *exe_wanted,
                          char *exe_out, size_t exe_size) {
  char *text = NULL;
  size_t length = 0;
  char *isa_text;
  size_t isa_length = 0;
  uint64_t h = 0xCBF29CE484222325ull;
  char *dir;
  char cache[4096];
  char draft[4096];
  char source[4096];
  char resolved[4096];
  const char *absolute;
  const char *build_argv[8];
  FILE *f;
  int status;
  dir = directory_of(isa_path);
  if (!dir) {
    return 0;
  }
  snprintf(cache, sizeof(cache), "%s%c.mettle", dir, ISA_SEPARATOR);
  (void)mettle_make_directory(cache);
  snprintf(cache, sizeof(cache), "%s%c.mettle%cisa", dir, ISA_SEPARATOR,
           ISA_SEPARATOR);
  (void)mettle_make_directory(cache);
  free(dir);
  snprintf(draft, sizeof(draft), "%s%c%s.draft.mettle", cache, ISA_SEPARATOR,
           desc->name);
  absolute = mettle_realpath(isa_path, resolved) ? resolved : isa_path;
  f = fopen(draft, "wb");
  if (!f) {
    fprintf(stderr, "error: cannot write '%s'\n", draft);
    return 0;
  }
  if (!isa_emulator_source(desc, absolute, f)) {
    fclose(f);
    fprintf(stderr, "error: cannot write '%s'\n", draft);
    return 0;
  }
  fclose(f);
  text = read_whole(draft, &length);
  if (!text) {
    fprintf(stderr, "error: cannot read '%s'\n", draft);
    return 0;
  }
  isa_text = read_whole(isa_path, &isa_length);
  h = hash_bytes(h, text, length);
  if (isa_text) {
    h = hash_bytes(h, isa_text, isa_length);
    free(isa_text);
  }
  {
    FILE *self = fopen(self_path, "rb");
    if (self) {
      unsigned char block[65536];
      size_t got;
      while ((got = fread(block, 1, sizeof(block), self)) > 0) {
        h = hash_bytes(h, block, got);
      }
      fclose(self);
    }
  }
  {
    char *self_dir = directory_of(self_path);
    if (self_dir) {
      char std_path[4096];
      char *std_text;
      size_t std_length = 0;
      snprintf(std_path, sizeof(std_path), "%s%cstdlib%cstd%cisa.mettle",
               self_dir, ISA_SEPARATOR, ISA_SEPARATOR, ISA_SEPARATOR);
      std_text = read_whole(std_path, &std_length);
      if (std_text) {
        h = hash_bytes(h, std_text, std_length);
        free(std_text);
      }
      free(self_dir);
    }
  }
  remove(draft);
  snprintf(source, sizeof(source), "%s%c%s-%016" PRIx64 ".mettle", cache,
           ISA_SEPARATOR, desc->name, h);
  if (exe_wanted) {
    snprintf(exe_out, exe_size, "%s", exe_wanted);
  } else {
    snprintf(exe_out, exe_size, "%s%c%s-%016" PRIx64 ".exe", cache,
             ISA_SEPARATOR, desc->name, h);
    if (mettle_path_exists(exe_out)) {
      free(text);
      return 1;
    }
  }
  if (!write_whole(source, text, length)) {
    fprintf(stderr, "error: cannot write '%s'\n", source);
    free(text);
    return 0;
  }
  free(text);
  build_argv[0] = self_path;
  build_argv[1] = "--build";
  build_argv[2] = "--quiet";
  build_argv[3] = "--release";
  build_argv[4] = source;
  build_argv[5] = "-o";
  build_argv[6] = exe_out;
  build_argv[7] = NULL;
  status = mettle_run_process(self_path, build_argv);
  if (status != 0) {
    fprintf(stderr, "error: the emulator for '%s' did not build (%s)\n",
            desc->name, source);
    return 0;
  }
  return 1;
}

static int verb_emulator(const IsaDesc *desc, const char *isa_path,
                         const char *self_path, int argc, char **argv) {
  const char *output = option_value(argc, argv, "-o");
  char exe[4096];
  if (!output) {
    char resolved[4096];
    const char *absolute =
        mettle_realpath(isa_path, resolved) ? resolved : isa_path;
    return isa_emulator_source(desc, absolute, stdout) ? 0 : 1;
  }
  return build_emulator(desc, isa_path, self_path, output, exe, sizeof(exe))
             ? 0
             : 1;
}

static int verb_emulate(const IsaDesc *desc, const char *isa_path,
                        const char *self_path, int argc, char **argv) {
  const char *image = positional(argc, argv, 0);
  char exe[4096];
  const char *run_argv[16];
  int used = 0;
  if (!image) {
    fprintf(stderr, "usage: mettle emulate <isa.mettle> <image> [--stats] "
                    "[--steps N]\n");
    return 2;
  }
  if (!build_emulator(desc, isa_path, self_path, NULL, exe, sizeof(exe))) {
    return 1;
  }
  run_argv[used++] = exe;
  run_argv[used++] = image;
  for (int i = 0; i < argc && used < 14; i++) {
    if (argv[i] == image) {
      continue;
    }
    run_argv[used++] = argv[i];
  }
  run_argv[used] = NULL;
  fflush(stdout);
  fflush(stderr);
  return mettle_run_process(exe, run_argv);
}

int isa_command_run(const char *verb, int argc, char **argv,
                    const ASTNode *program, IRProgram *ir_program,
                    const char *isa_path, const char *self_path) {
  static IsaDesc desc;
  IsaError error;
  if (!isa_desc_read(program, &desc, &error)) {
    if (!error.where.filename) {
      error.where.filename = isa_path;
    }
    report(&error);
    return 1;
  }
  if (strcmp(verb, "check") == 0) {
    return verb_check(&desc, ir_program, isa_path);
  }
  if (strcmp(verb, "asm") == 0) {
    return verb_asm(&desc, argc, argv);
  }
  if (strcmp(verb, "disasm") == 0) {
    return verb_disasm(&desc, argc, argv);
  }
  if (strcmp(verb, "corpus") == 0) {
    return verb_corpus(&desc, argc, argv);
  }
  if (strcmp(verb, "emulator") == 0) {
    return verb_emulator(&desc, isa_path, self_path, argc, argv);
  }
  if (strcmp(verb, "emulate") == 0) {
    return verb_emulate(&desc, isa_path, self_path, argc, argv);
  }
  fprintf(stderr, "error: 'mettle isa %s' is not a command; the commands are "
                  "check, asm, disasm, corpus, emulator and emulate\n",
          verb);
  return 2;
}

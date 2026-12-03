#include "linker/riscv_archive.h"

#include <stdlib.h>
#include <string.h>

#define RA_MAGIC "!<arch>\n"
#define RA_MAGIC_SIZE 8u
#define RA_HEADER 60u

int riscv_archive_is(const unsigned char *data, size_t size) {
  return data && size >= RA_MAGIC_SIZE &&
         memcmp(data, RA_MAGIC, RA_MAGIC_SIZE) == 0;
}

static int ra_header(const RiscvArchive *a, uint64_t at, const char **name,
                     uint64_t *size) {
  const char *field;
  uint64_t value = 0;
  size_t i;
  if (at > a->size || a->size - at < RA_HEADER) {
    return 0;
  }
  field = (const char *)a->data + at;
  if (field[58] != '`' || field[59] != '\n') {
    return 0;
  }
  for (i = 48; i < 58 && field[i] >= '0' && field[i] <= '9'; i++) {
    value = value * 10 + (uint64_t)(field[i] - '0');
  }
  if (value > a->size - at - RA_HEADER) {
    return 0;
  }
  *name = field;
  *size = value;
  return 1;
}

static uint64_t ra_big_endian(const unsigned char *bytes, size_t width) {
  uint64_t value = 0;
  size_t i;
  for (i = 0; i < width; i++) {
    value = (value << 8) | bytes[i];
  }
  return value;
}

static int ra_symbols(RiscvArchive *a, const unsigned char *body,
                      uint64_t size, size_t width) {
  uint64_t count;
  const char *names;
  size_t names_size;
  size_t at = 0;
  size_t i;
  if (size < width) {
    return 0;
  }
  count = ra_big_endian(body, width);
  if (count > (size - width) / width) {
    return 0;
  }
  names = (const char *)body + width + count * width;
  names_size = (size_t)(size - width - count * width);
  a->symbol_names = calloc((size_t)count + 1, sizeof(*a->symbol_names));
  a->symbol_members = calloc((size_t)count + 1, sizeof(*a->symbol_members));
  if (!a->symbol_names || !a->symbol_members) {
    return 0;
  }
  for (i = 0; i < count; i++) {
    const char *end =
        at < names_size ? memchr(names + at, '\0', names_size - at) : NULL;
    if (!end) {
      return 0;
    }
    a->symbol_names[i] = names + at;
    a->symbol_members[i] = ra_big_endian(body + width + i * width, width);
    at = (size_t)(end - names) + 1;
  }
  a->symbol_count = (size_t)count;
  return 1;
}

static int ra_special(RiscvArchive *a, const char *name, uint64_t at,
                      uint64_t size, int *found) {
  const unsigned char *body = a->data + at + RA_HEADER;
  if (memcmp(name, "/               ", 16) == 0) {
    *found = 1;
    return ra_symbols(a, body, size, 4);
  }
  if (memcmp(name, "/SYM64/         ", 16) == 0) {
    *found = 1;
    return ra_symbols(a, body, size, 8);
  }
  if (memcmp(name, "//              ", 16) == 0) {
    a->long_names = (const char *)body;
    a->long_names_size = (size_t)size;
  }
  return 1;
}

int riscv_archive_open(RiscvArchive *archive, const unsigned char *data,
                       size_t size, const char **problem) {
  uint64_t at = RA_MAGIC_SIZE;
  int found = 0;
  memset(archive, 0, sizeof(*archive));
  archive->data = data;
  archive->size = size;
  *problem = "is not an ar archive";
  if (!riscv_archive_is(data, size)) {
    return 0;
  }
  *problem = "has a damaged member header or symbol table";
  while (at < size) {
    const char *name;
    uint64_t length;
    if (!ra_header(archive, at, &name, &length)) {
      return 0;
    }
    if (name[0] != '/') {
      break;
    }
    if (!ra_special(archive, name, at, length, &found)) {
      return 0;
    }
    at += RA_HEADER + length + (length & 1u);
  }
  *problem = "has no symbol table (make it with `ar s` or ranlib)";
  return found || at >= size;
}

static void ra_copy_name(const char *from, size_t limit, char *name,
                         size_t capacity) {
  size_t i;
  for (i = 0; i < limit && i + 1 < capacity; i++) {
    if (from[i] == '/' || from[i] == '\n' || from[i] == '\0') {
      break;
    }
    name[i] = from[i];
  }
  name[i] = '\0';
}

static void ra_member_name(const RiscvArchive *a, const char *field,
                           char *name, size_t capacity) {
  uint64_t index = 0;
  size_t i;
  if (!capacity) {
    return;
  }
  if (field[0] != '/' || field[1] < '0' || field[1] > '9') {
    ra_copy_name(field, 16, name, capacity);
    return;
  }
  for (i = 1; i < 16 && field[i] >= '0' && field[i] <= '9'; i++) {
    index = index * 10 + (uint64_t)(field[i] - '0');
  }
  if (!a->long_names || index >= a->long_names_size) {
    ra_copy_name("?", 1, name, capacity);
    return;
  }
  ra_copy_name(a->long_names + index, a->long_names_size - (size_t)index,
               name, capacity);
}

int riscv_archive_member(const RiscvArchive *archive, uint64_t offset,
                         const unsigned char **bytes, size_t *size,
                         char *name, size_t name_capacity) {
  const char *field;
  uint64_t length;
  if (!ra_header(archive, offset, &field, &length)) {
    return 0;
  }
  ra_member_name(archive, field, name, name_capacity);
  *bytes = archive->data + offset + RA_HEADER;
  *size = (size_t)length;
  return 1;
}

void riscv_archive_close(RiscvArchive *archive) {
  free(archive->symbol_names);
  free(archive->symbol_members);
  archive->symbol_names = NULL;
  archive->symbol_members = NULL;
  archive->symbol_count = 0;
}

#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *read_file(const char *path, size_t *size) {
  FILE *file = fopen(path, "rb");
  unsigned char *data = NULL;
  long length;
  if (!file) return NULL;
  if (fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return NULL;
  }
  data = malloc((size_t)length ? (size_t)length : 1u);
  if (data && fread(data, 1, (size_t)length, file) != (size_t)length) {
    free(data);
    data = NULL;
  }
  fclose(file);
  *size = (size_t)length;
  return data;
}

int main(int argc, char **argv) {
  size_t size = 0;
  unsigned char *data;
  struct mach_header_64 header;
  size_t offset;
  uint32_t i;
  unsigned weakened = 0;
  FILE *out;
  if (argc != 2) {
    fprintf(stderr, "usage: macho_weaken <object.o>\n");
    return 2;
  }
  data = read_file(argv[1], &size);
  if (!data || size < sizeof(header)) {
    fprintf(stderr, "macho_weaken: cannot read '%s'\n", argv[1]);
    return 1;
  }
  memcpy(&header, data, sizeof(header));
  if (header.magic != MH_MAGIC_64 || header.filetype != MH_OBJECT) {
    fprintf(stderr, "macho_weaken: '%s' is not a 64-bit Mach-O object\n", argv[1]);
    return 1;
  }
  offset = sizeof(header);
  for (i = 0; i < header.ncmds; i++) {
    struct load_command command;
    if (offset + sizeof(command) > size) break;
    memcpy(&command, data + offset, sizeof(command));
    if (command.cmd == LC_SYMTAB) {
      struct symtab_command symtab;
      uint32_t s;
      memcpy(&symtab, data + offset, sizeof(symtab));
      if ((size_t)symtab.symoff + (size_t)symtab.nsyms * sizeof(struct nlist_64) > size) {
        fprintf(stderr, "macho_weaken: '%s' has a truncated symbol table\n", argv[1]);
        return 1;
      }
      for (s = 0; s < symtab.nsyms; s++) {
        struct nlist_64 entry;
        unsigned char *at = data + symtab.symoff + (size_t)s * sizeof(entry);
        memcpy(&entry, at, sizeof(entry));
        if ((entry.n_type & N_STAB) == 0 && (entry.n_type & N_EXT) != 0 &&
            (entry.n_type & N_TYPE) == N_SECT) {
          entry.n_desc |= N_WEAK_DEF;
          memcpy(at, &entry, sizeof(entry));
          weakened++;
        }
      }
    }
    if (command.cmdsize == 0) break;
    offset += command.cmdsize;
  }
  out = fopen(argv[1], "wb");
  if (!out || fwrite(data, 1, size, out) != size || fclose(out) != 0) {
    fprintf(stderr, "macho_weaken: cannot write '%s'\n", argv[1]);
    return 1;
  }
  free(data);
  return weakened ? 0 : 1;
}

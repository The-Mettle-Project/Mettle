#ifndef METTLE_AARCH64_RELOC_H
#define METTLE_AARCH64_RELOC_H

#include <stddef.h>
#include <stdint.h>

#define R_AARCH64_ABS64 257u
#define R_AARCH64_COPY 1024u
#define R_AARCH64_GLOB_DAT 1025u
#define R_AARCH64_JUMP_SLOT 1026u
#define R_AARCH64_RELATIVE 1027u

#define LINK_AARCH64_TCB_SIZE 16u

size_t link_aarch64_reloc_width(uint32_t type);
int link_aarch64_reloc_is_tls(uint32_t type);
int link_aarch64_reloc_apply(unsigned char *patch, uint32_t type,
                             int64_t value, uint64_t place,
                             const char *symbol_name,
                             char **error_message_out);
void link_aarch64_write_plt_entry(unsigned char *code, uint64_t entry_address,
                                  uint64_t slot_address);

#endif

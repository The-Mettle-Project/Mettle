#ifndef COMPILER_STACK_H
#define COMPILER_STACK_H

#include <stddef.h>

#define METTLE_COMPILER_STACK_BYTES ((size_t)1 << 30)
#define METTLE_COMPILER_MAIN_STACK_BYTES ((size_t)64 << 20)

typedef int (*MettleCompilerBody)(int argc, char *argv[]);

int mettle_compiler_run_on_stack(MettleCompilerBody body, int argc,
                                 char *argv[], size_t bytes);
size_t mettle_compiler_stack_bytes(void);

#endif

#ifndef CODEGEN_BINARY_RISCV_MIR_OBJECTIVE_H
#define CODEGEN_BINARY_RISCV_MIR_OBJECTIVE_H

enum { RM_OBJECTIVE_BALANCED = 0, RM_OBJECTIVE_SIZE, RM_OBJECTIVE_SPEED };

void rm_set_objective(int objective);
void rm_set_release(int on);
int rm_release(void);
int rm_objective(void);
void rm_set_rival(int on);
int rm_rival(void);
int rm_objective_from_name(const char *name);
void rm_set_core(int core);
int rm_core(void);
int rm_core_from_name(const char *name);
long rm_core_cost(int which);

#endif

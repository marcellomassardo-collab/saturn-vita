/* Saturn: the RAX sound board (batmanfr only) left out */
#include "rstv_rax.h"
int rstv_rax_active, rstv_rax_act_on, rstv_rax_jit_chain, rstv_rax_jit_entry, rstv_rax_jit_on, rstv_rax_lag, rstv_rax_late_ev;
int rstv_rax_thread_cpu, rstv_rax_thread_prio, rstv_raxnl_prof;
u64 rstv_rax_us, rstv_rax_cpu_us;
unsigned rstv_rax_insns, rstv_rax_jit_calls, rstv_rax_nl_runs, rstv_rax_jit_gens, rstv_rax_jit_insns, rstv_rax_jit_blocks, rstv_rax_nl_insns;
volatile int rstv_rax_act;
void rstv_rax_bench(void) {}
void rstv_rax_jit_install(void) {}
void rstv_rax_quiesce(void) {}
void rstv_rax_init(const u8 *rom, u32 size) { (void)rom; (void)size; }
void rstv_rax_shutdown(void) {}
void rstv_rax_reset(void) {}
void rstv_rax_data_w(u16 d) { (void)d; }
void rstv_rax_frame_end(void) {}
void rstv_rax_mix(s32 *l, s32 *r, int n) { (void)l; (void)r; (void)n; }
int rstv_rax_state(FILE *fp, int save) { (void)fp; (void)save; return 0; }

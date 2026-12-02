/* Minimal runtime for the differential-test DLL. Translated functions under test are leaf
 * functions, so the call/trap hooks only record that they were reached. */
#include "bdr_cpu.h"

uint64_t bdr_image_base;
volatile uint64_t bdr_trap_pc;
volatile const char *bdr_trap_what;

typedef struct { uint64_t addr; bdr_fn fn; } bdr_entry;
extern const unsigned bdr_function_count;
extern const bdr_entry bdr_function_table[];

static void trap(uint64_t pc, const char *what) {
    if (!bdr_trap_pc) { bdr_trap_pc = pc; bdr_trap_what = what; }
}
void bdr_call_indirect(CPU *c, uint64_t target) {
    uint64_t a = target - bdr_image_base;
    unsigned lo = 0, hi = bdr_function_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (bdr_function_table[mid].addr < a) lo = mid + 1; else hi = mid;
    }
    if (lo < bdr_function_count && bdr_function_table[lo].addr == a) {
        bdr_function_table[lo].fn(c);
        return;
    }
    trap(target, "call_indirect to unknown address");
}
void bdr_brk(CPU *c, uint32_t imm, uint64_t pc) { (void)c; (void)imm; trap(pc, "brk"); }
void bdr_fell_off(CPU *c, uint64_t pc) { (void)c; trap(pc, "fell_off"); }
void bdr_unhandled(CPU *c, uint64_t pc, const char *what) { (void)c; trap(pc, what); }
uint64_t bdr_read_sysreg(CPU *c, uint32_t key) { (void)c; trap(key, "mrs"); return 0; }
void bdr_write_sysreg(CPU *c, uint32_t key, uint64_t v) { (void)c; (void)v; trap(key, "msr"); }
void bdr_hook_cxa_throw(CPU *c) { (void)c; }
void bdr_hook_give_achievement(CPU *c) { (void)c; }
void bdr_hook_level_change(CPU *c) { (void)c; }
void bdr_hook_level_complete(CPU *c) { (void)c; }
void bdr_hook_map_islands(CPU *c) { (void)c; }
int bdr_hook_can_unlock_island(CPU *c) { (void)c; return 0; }
int bdr_hook_skip(CPU *c) { (void)c; return 0; }
void bdr_hook_map_zoom(CPU *c) { (void)c; }
void bdr_hook_achievements_pending(CPU *c) { (void)c; }
static BdrEhFrame *eh_top;
BdrEhFrame **bdr_eh_top(void) { return &eh_top; }
_Noreturn void bdr_eh_resume(CPU *c) { trap(c->x[30], "eh_resume"); for (;;) {} }
static bdr_jmp_buf sj_dummy;
int bdr_gsetjmp(CPU *c) { trap(0, "setjmp"); return 0; }
bdr_jmp_buf *bdr_gsetjmp_buf(int slot) { return &sj_dummy; }
uint64_t bdr_gsetjmp_value(int slot) { return 0; }

/* Freestanding code may still emit these. */
void *memcpy(void *d, const void *s, unsigned long long n) {
    unsigned char *dd = d; const unsigned char *ss = s;
    while (n--) *dd++ = *ss++;
    return d;
}
void *memset(void *d, int v, unsigned long long n) {
    unsigned char *dd = d;
    while (n--) *dd++ = (unsigned char)v;
    return d;
}
int _fltused = 1;

__declspec(dllexport) void bdr_set_base(uint64_t base) { bdr_image_base = base; }
__declspec(dllexport) unsigned bdr_count(void) { return bdr_function_count; }
__declspec(dllexport) uint64_t bdr_addr(unsigned i) { return bdr_function_table[i].addr; }
__declspec(dllexport) const char *bdr_run(unsigned i, CPU *c, uint64_t *trap_pc) {
    bdr_trap_pc = 0; bdr_trap_what = 0;
    bdr_function_table[i].fn(c);
    *trap_pc = bdr_trap_pc;
    return (const char *)bdr_trap_what;
}

/* Bean Dreams Recomp: guest CPU state and helpers used by translated code.
 *
 * Translated functions have the signature  void f_<addr>(CPU *c)
 * Guest pointers are host pointers. Addresses inside the game image are formed as
 * bdr_image_base + <link-time address>  (see G()).
 *
 * This header is freestanding: it uses only compiler builtins, so generated code can be
 * compiled without a C library.
 */
#ifndef BDR_CPU_H
#define BDR_CPU_H

#include <stdint.h>

typedef union V128 {
    uint8_t b[16];
    uint16_t h[8];
    uint32_t s[4];
    uint64_t d[2];
    int8_t sb[16];
    int16_t sh[8];
    int32_t ss[4];
    int64_t sd[2];
    float f[4];
    double fd[2];
} V128;

typedef struct CPU {
    uint64_t x[31];    /* x0..x30 */
    uint64_t sp;
    V128 v[32];
    uint64_t tpidr;    /* TPIDR_EL0 */
    uint64_t fpcr, fpsr;
    uint64_t excl_addr, excl_val; /* exclusive monitor for ldxr/stxr */
} CPU;

typedef struct Flags {
    uint8_t n, z, c, v;
} Flags;

typedef void (*bdr_fn)(CPU *c);

extern uint64_t bdr_image_base;

/* Provided by the runtime. */
void bdr_call_indirect(CPU *c, uint64_t target);
void bdr_brk(CPU *c, uint32_t imm, uint64_t guest_pc);
void bdr_fell_off(CPU *c, uint64_t guest_pc);
void bdr_unhandled(CPU *c, uint64_t guest_pc, const char *what);
uint64_t bdr_read_sysreg(CPU *c, uint32_t key);
void bdr_hook_cxa_throw(CPU *c);   /* entry hook: guest __cxa_throw(obj, type_info, dtor) */
/* entry hooks into game functions (runtime/src/features.c) */
void bdr_hook_give_achievement(CPU *c);   /* App::BeanGameManager::GiveAchievement(const std::string &) */
void bdr_hook_level_change(CPU *c);       /* App::ProjectRuntime::DoChangeLevelByFilePath(path, ...) */
void bdr_hook_achievements_pending(CPU *c);  /* ZAchievement::AndroidAchievementManager::SetPending(ids, scores) */
void bdr_hook_level_complete(CPU *c);
int bdr_hook_can_unlock_island(CPU *c);  /* App::LevelSelectController::CanUnlockIsland(island, opening): 1 = answered */
void bdr_hook_map_islands(CPU *c);
int bdr_hook_skip(CPU *c);              /* return hook: the guest function does nothing */
void bdr_hook_map_zoom(CPU *c);           /* App::LevelSelectCameraController::SetZoomLevel(type, animate) */     /* App::BeanGameManager::OnLevelComplete(...) */
void bdr_write_sysreg(CPU *c, uint32_t key, uint64_t v);

#define BDR_INLINE static inline __attribute__((always_inline))
#define G(a) (bdr_image_base + (uint64_t)(a))

/* ---- C++ exceptions ----
 * Each active translated function that has landing pads keeps a frame record on a per-thread list.
 * When the guest unwinder jumps to a landing pad (bdr_eh_resume), the runtime finds the record for
 * the function containing the pad whose activation matches the target stack pointer, drops the
 * records above it and __builtin_longjmp()s back into that function, which then jumps to the pad. */
/* Clang's __builtin_setjmp/longjmp do not work on 64-bit Windows; the C library's setjmp/longjmp
 * unwind through Windows' unwind tables and restore every register. Freestanding builds (the
 * differential test) have no C library and never resume, so they get a stand-in. */
#ifdef BDR_FREESTANDING
typedef unsigned char bdr_jmp_buf[256] __attribute__((aligned(16)));
#define bdr_setjmp(b) 0
#else
#include <setjmp.h>
typedef jmp_buf bdr_jmp_buf;
#define bdr_setjmp(b) setjmp(b)
#endif

typedef struct BdrEhFrame {
    bdr_jmp_buf jb;
    struct BdrEhFrame *prev;
    uint64_t start, end;         /* function range (link-time addresses) */
    uint64_t entry_sp;           /* guest sp on entry */
    uint64_t target;             /* landing pad to resume at (link-time address) */
} BdrEhFrame;

BdrEhFrame **bdr_eh_top(void);
_Noreturn void bdr_eh_resume(CPU *c);

BDR_INLINE void bdr_eh_push(BdrEhFrame *fr, CPU *c, uint64_t start, uint64_t end) {
    BdrEhFrame **top = bdr_eh_top();
    fr->prev = *top; fr->start = start; fr->end = end; fr->entry_sp = c->sp; fr->target = 0;
    *top = fr;
}
BDR_INLINE void bdr_eh_pop(BdrEhFrame *fr) { *bdr_eh_top() = fr->prev; }

/* ---- guest setjmp/longjmp ----
 * A guest `bl setjmp` is translated in place as:
 *   slot = bdr_gsetjmp(c);  if (bdr_setjmp(*bdr_gsetjmp_buf(slot))) x0 = longjmp value; else x0 = 0;
 * bdr_gsetjmp saves the guest callee-saved state for the guest jmp_buf in x0; guest longjmp
 * restores it and longjmps to the host buffer of the matching slot. */
int bdr_gsetjmp(CPU *c);
bdr_jmp_buf *bdr_gsetjmp_buf(int slot);
uint64_t bdr_gsetjmp_value(int slot);

/* ---- memory ---- */
BDR_INLINE uint8_t  L8(uint64_t a)  { return *(volatile const uint8_t *)a; }
BDR_INLINE uint16_t L16(uint64_t a) { uint16_t v; __builtin_memcpy(&v, (const void *)a, 2); return v; }
BDR_INLINE uint32_t L32(uint64_t a) { uint32_t v; __builtin_memcpy(&v, (const void *)a, 4); return v; }
BDR_INLINE uint64_t L64(uint64_t a) { uint64_t v; __builtin_memcpy(&v, (const void *)a, 8); return v; }
BDR_INLINE V128     L128(uint64_t a) { V128 v; __builtin_memcpy(&v, (const void *)a, 16); return v; }
BDR_INLINE void S8(uint64_t a, uint8_t v)   { *(volatile uint8_t *)a = v; }
BDR_INLINE void S16(uint64_t a, uint16_t v) { __builtin_memcpy((void *)a, &v, 2); }
BDR_INLINE void S32(uint64_t a, uint32_t v) { __builtin_memcpy((void *)a, &v, 4); }
BDR_INLINE void S64(uint64_t a, uint64_t v) { __builtin_memcpy((void *)a, &v, 8); }
BDR_INLINE void S128(uint64_t a, V128 v)    { __builtin_memcpy((void *)a, &v, 16); }

/* ---- integer helpers ---- */
BDR_INLINE uint64_t add64f(uint64_t a, uint64_t b, unsigned cin, Flags *f) {
    uint64_t r = a + b + cin;
    f->n = (int64_t)r < 0;
    f->z = r == 0;
    f->c = cin ? (r <= a) : (r < a);
    f->v = (int64_t)((a ^ r) & (b ^ r)) < 0;
    return r;
}
BDR_INLINE uint32_t add32f(uint32_t a, uint32_t b, unsigned cin, Flags *f) {
    uint32_t r = a + b + cin;
    f->n = (int32_t)r < 0;
    f->z = r == 0;
    f->c = cin ? (r <= a) : (r < a);
    f->v = (int32_t)((a ^ r) & (b ^ r)) < 0;
    return r;
}
/* a - b = a + ~b + 1 */
BDR_INLINE uint64_t sub64f(uint64_t a, uint64_t b, Flags *f) { return add64f(a, ~b, 1, f); }
BDR_INLINE uint32_t sub32f(uint32_t a, uint32_t b, Flags *f) { return add32f(a, ~b, 1, f); }

BDR_INLINE void logic64f(uint64_t r, Flags *f) { f->n = (int64_t)r < 0; f->z = r == 0; f->c = 0; f->v = 0; }
BDR_INLINE void logic32f(uint32_t r, Flags *f) { f->n = (int32_t)r < 0; f->z = r == 0; f->c = 0; f->v = 0; }
BDR_INLINE void setnzcv(Flags *f, unsigned nzcv) {
    f->n = (nzcv >> 3) & 1; f->z = (nzcv >> 2) & 1; f->c = (nzcv >> 1) & 1; f->v = nzcv & 1;
}

BDR_INLINE uint64_t ror64(uint64_t v, unsigned s) { s &= 63; return s ? (v >> s) | (v << (64 - s)) : v; }
BDR_INLINE uint32_t ror32(uint32_t v, unsigned s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }

BDR_INLINE uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
BDR_INLINE uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
BDR_INLINE int64_t sdiv64(int64_t a, int64_t b) {
    if (b == 0) return 0;
    if (a == INT64_MIN && b == -1) return INT64_MIN;
    return a / b;
}
BDR_INLINE int32_t sdiv32(int32_t a, int32_t b) {
    if (b == 0) return 0;
    if (a == INT32_MIN && b == -1) return INT32_MIN;
    return a / b;
}
BDR_INLINE uint64_t clz64(uint64_t v) { return v ? (uint64_t)__builtin_clzll(v) : 64; }
BDR_INLINE uint32_t clz32(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32; }
BDR_INLINE uint64_t rbit64(uint64_t v) { return __builtin_bitreverse64(v); }
BDR_INLINE uint32_t rbit32(uint32_t v) { return __builtin_bitreverse32(v); }
BDR_INLINE uint32_t rev16_32(uint32_t v) { return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }
BDR_INLINE uint64_t rev16_64(uint64_t v) { return ((v & 0x00ff00ff00ff00ffull) << 8) | ((v >> 8) & 0x00ff00ff00ff00ffull); }
BDR_INLINE uint64_t rev32_64(uint64_t v) {
    return ((uint64_t)__builtin_bswap32((uint32_t)v)) | ((uint64_t)__builtin_bswap32((uint32_t)(v >> 32)) << 32);
}
BDR_INLINE uint64_t smulh64(int64_t a, int64_t b) { return (uint64_t)(((__int128)a * b) >> 64); }
BDR_INLINE uint64_t umulh64(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }

/* ---- exclusive / ordered memory ---- */
BDR_INLINE uint64_t ldx64(CPU *c, uint64_t a) { uint64_t v = __atomic_load_n((uint64_t *)a, __ATOMIC_ACQUIRE); c->excl_addr = a; c->excl_val = v; return v; }
BDR_INLINE uint32_t ldx32(CPU *c, uint64_t a) { uint32_t v = __atomic_load_n((uint32_t *)a, __ATOMIC_ACQUIRE); c->excl_addr = a; c->excl_val = v; return v; }
BDR_INLINE uint16_t ldx16(CPU *c, uint64_t a) { uint16_t v = __atomic_load_n((uint16_t *)a, __ATOMIC_ACQUIRE); c->excl_addr = a; c->excl_val = v; return v; }
BDR_INLINE uint8_t  ldx8(CPU *c, uint64_t a)  { uint8_t v = __atomic_load_n((uint8_t *)a, __ATOMIC_ACQUIRE); c->excl_addr = a; c->excl_val = v; return v; }
/* Store-exclusive emulated with compare-and-swap against the value seen by the load. Returns 0 on success. */
#define BDR_STX(T, NAME) \
    BDR_INLINE uint32_t NAME(CPU *c, uint64_t a, T v) { \
        if (c->excl_addr != a) return 1; \
        c->excl_addr = ~0ull; \
        T expected = (T)c->excl_val; \
        return __atomic_compare_exchange_n((T *)a, &expected, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1; \
    }
BDR_STX(uint64_t, stx64)
BDR_STX(uint32_t, stx32)
BDR_STX(uint16_t, stx16)
BDR_STX(uint8_t, stx8)
#undef BDR_STX

/* ---- floating point ---- */
BDR_INLINE float  getS(CPU *c, int n) { return c->v[n].f[0]; }
BDR_INLINE double getD(CPU *c, int n) { return c->v[n].fd[0]; }
BDR_INLINE void setS(CPU *c, int n, float x)  { V128 t = {{0}}; t.f[0] = x;  c->v[n] = t; }
BDR_INLINE void setD(CPU *c, int n, double x) { V128 t = {{0}}; t.fd[0] = x; c->v[n] = t; }
BDR_INLINE void setV64(CPU *c, int n, uint64_t x) { V128 t = {{0}}; t.d[0] = x; c->v[n] = t; }

BDR_INLINE int isnanf_(float x) { return __builtin_isnan(x); }
BDR_INLINE float fmax_s(float a, float b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return a + b;
    if (a == 0 && b == 0) return __builtin_signbit(a) ? b : a;
    return a > b ? a : b;
}
BDR_INLINE float fmin_s(float a, float b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return a + b;
    if (a == 0 && b == 0) return __builtin_signbit(a) ? a : b;
    return a < b ? a : b;
}
BDR_INLINE double fmax_d(double a, double b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return a + b;
    if (a == 0 && b == 0) return __builtin_signbit(a) ? b : a;
    return a > b ? a : b;
}
BDR_INLINE double fmin_d(double a, double b) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) return a + b;
    if (a == 0 && b == 0) return __builtin_signbit(a) ? a : b;
    return a < b ? a : b;
}

BDR_INLINE void fcmp_d(double a, double b, Flags *f) {
    if (__builtin_isnan(a) || __builtin_isnan(b)) setnzcv(f, 0x3);
    else if (a == b) setnzcv(f, 0x6);
    else if (a < b) setnzcv(f, 0x8);
    else setnzcv(f, 0x2);
}

/* Float -> integer conversions with ARM saturation semantics (NaN -> 0). */
BDR_INLINE int64_t cvt_s64(double x) {
    if (__builtin_isnan(x)) return 0;
    if (x >= 9223372036854775808.0) return INT64_MAX;
    if (x < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)x;
}
BDR_INLINE int32_t cvt_s32(double x) {
    if (__builtin_isnan(x)) return 0;
    if (x >= 2147483648.0) return INT32_MAX;
    if (x < -2147483648.0) return INT32_MIN;
    return (int32_t)x;
}
BDR_INLINE uint64_t cvt_u64(double x) {
    if (__builtin_isnan(x) || x <= -1.0) return 0;
    if (x >= 18446744073709551616.0) return UINT64_MAX;
    return x < 0 ? 0 : (uint64_t)x;
}
BDR_INLINE uint32_t cvt_u32(double x) {
    if (__builtin_isnan(x) || x <= -1.0) return 0;
    if (x >= 4294967296.0) return UINT32_MAX;
    return x < 0 ? 0 : (uint32_t)x;
}
/* Rounding for fcvt{n,p,m,z,a} */
BDR_INLINE double rnd_n(double x) { return __builtin_roundeven(x); }
BDR_INLINE double rnd_p(double x) { return __builtin_ceil(x); }
BDR_INLINE double rnd_m(double x) { return __builtin_floor(x); }
BDR_INLINE double rnd_z(double x) { return __builtin_trunc(x); }
BDR_INLINE double rnd_a(double x) { return __builtin_round(x); }

/* ---- conditions ---- */
#define C_EQ(F) ((F).z)
#define C_NE(F) (!(F).z)
#define C_HS(F) ((F).c)
#define C_LO(F) (!(F).c)
#define C_MI(F) ((F).n)
#define C_PL(F) (!(F).n)
#define C_VS(F) ((F).v)
#define C_VC(F) (!(F).v)
#define C_HI(F) ((F).c && !(F).z)
#define C_LS(F) (!((F).c && !(F).z))
#define C_GE(F) ((F).n == (F).v)
#define C_LT(F) ((F).n != (F).v)
#define C_GT(F) (!(F).z && (F).n == (F).v)
#define C_LE(F) (!(!(F).z && (F).n == (F).v))
#define C_AL(F) (1)
#define C_NV(F) (1)

#endif

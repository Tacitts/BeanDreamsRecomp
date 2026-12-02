/* Runtime core: logging, ELF loader, thunks, guest threads, guest calls, argument readers. */
#include "rt.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "os.h"
#ifdef _WIN32
#include <windows.h>
#endif

unsigned bdr_function_count;
const bdr_entry *bdr_function_table;
static void (*game_set_image_base)(uint64_t);

/* The translated game lives in a DLL built on the player's PC; it exports its function table and a
 * setter for the image base used by its address computations (G() in bdr_cpu.h). */
void rt_load_game_dll(const char *path) {
    SDL_SharedObject *h = SDL_LoadObject(path);
    if (!h) rt_fatal("cannot load the game code %s (%s)", path, SDL_GetError());
    const unsigned *count = (const unsigned *)(void *)SDL_LoadFunction(h, "bdr_function_count");
    bdr_function_table = (const bdr_entry *)(void *)SDL_LoadFunction(h, "bdr_function_table");
    game_set_image_base = (void (*)(uint64_t))SDL_LoadFunction(h, "bdr_set_image_base");
    if (!count || !bdr_function_table || !game_set_image_base) rt_fatal("%s is not a Bean Dreams Recomp game build", path);
    bdr_function_count = *count;
}
RtImage rt_img;
int rt_verbose;

/* ------------------------------------------------------------------ logging */

static FILE *log_file;
static char log_path[OS_PATH] = "bdr_runtime.log";
int rt_interactive;   /* show fatal errors in a message box (installed game) */

void rt_log_set_path(const char *path) { snprintf(log_path, sizeof log_path, "%s", path); }

static void log_open(void) {
    if (!log_file) log_file = os_fopen(log_path, "w");
}

void rt_log(const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_open();
    fprintf(stderr, "%s\n", buf);
    if (log_file) { fprintf(log_file, "%s\n", buf); fflush(log_file); }
}

_Noreturn void rt_fatal(const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    fflush(stderr);
    if (rt_interactive) {
        char msg[4600];
        snprintf(msg, sizeof msg, "Bean Dreams stopped because of an error:\n\n%s\n\nDetails are in game" OS_SEP "bdr_runtime.log.", buf);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Bean Dreams Recomp", msg, NULL);
    }
    _Exit(3);
}

/* ------------------------------------------------------------------ ELF loader */

typedef struct { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; } Elf64Sym;
typedef struct { uint64_t offset, info; int64_t addend; } Elf64Rela;

static uint8_t *so_data;
static size_t so_size;
static const Elf64Sym *dynsym;
static size_t dynsym_count;
static const char *dynstr;

typedef struct { uint64_t addr; const char *name; } SymAddr;
static SymAddr *func_syms;
static size_t func_sym_count;

static int symaddr_cmp(const void *a, const void *b) {
    uint64_t x = ((const SymAddr *)a)->addr, y = ((const SymAddr *)b)->addr;
    return x < y ? -1 : x > y;
}

extern uint8_t rt_sF[];  /* bionic FILE array (stdio.c) */

static uint64_t resolve_import(const char *name) {
    if (!strcmp(name, "__sF")) return (uint64_t)(uintptr_t)rt_sF;
    uint64_t a = rt_import_addr(name);
    if (!a) rt_log("loader: no import named %s", name);
    return a;
}

static void apply_relocs(uint64_t addr, uint64_t size) {
    const Elf64Rela *r = (const Elf64Rela *)(uintptr_t)(rt_img.base + addr);
    size_t n = size / sizeof *r, imports = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t type = (uint32_t)r[i].info, symi = (uint32_t)(r[i].info >> 32);
        uint64_t *slot = (uint64_t *)(uintptr_t)(rt_img.base + r[i].offset);
        const Elf64Sym *s = &dynsym[symi];
        switch (type) {
        case 1027: /* RELATIVE */
            *slot = rt_img.base + r[i].addend;
            break;
        case 257: case 1025: case 1026: { /* ABS64, GLOB_DAT, JUMP_SLOT */
            uint64_t v;
            if (s->shndx) v = rt_img.base + s->value;
            else { v = resolve_import(dynstr + s->name); imports++; }
            *slot = v + (type == 1026 ? 0 : r[i].addend);
            break;
        }
        default:
            rt_fatal("loader: unsupported relocation type %u at %#llx", type, (unsigned long long)r[i].offset);
        }
    }
    if (rt_verbose) rt_log("loader: %zu relocations (%zu to imports)", n, imports);
}

void rt_load_image(const char *so_path) {
    FILE *f = os_fopen(so_path, "rb");
    if (!f) rt_fatal("cannot open %s", so_path);
    fseek(f, 0, SEEK_END);
    so_size = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    so_data = malloc(so_size);
    if (fread(so_data, 1, so_size, f) != so_size) rt_fatal("cannot read %s", so_path);
    fclose(f);
    if (memcmp(so_data, "\x7f" "ELF", 4) || so_data[4] != 2) rt_fatal("%s is not a 64-bit ELF file", so_path);

    uint64_t phoff = *(uint64_t *)(so_data + 0x20), shoff = *(uint64_t *)(so_data + 0x28);
    uint16_t phentsize = *(uint16_t *)(so_data + 0x36), phnum = *(uint16_t *)(so_data + 0x38);
    uint16_t shentsize = *(uint16_t *)(so_data + 0x3a), shnum = *(uint16_t *)(so_data + 0x3c);

    uint64_t max = 0, dyn = 0;
    for (int i = 0; i < phnum; i++) {
        uint8_t *ph = so_data + phoff + (size_t)i * phentsize;
        uint32_t type = *(uint32_t *)ph;
        uint64_t vaddr = *(uint64_t *)(ph + 16), memsz = *(uint64_t *)(ph + 40);
        if (type == 1 && vaddr + memsz > max) max = vaddr + memsz;
        if (type == 2) dyn = vaddr;
    }
    rt_img.size = (max + 0xFFFF) & ~0xFFFFull;
    void *mem = os_alloc_pages(rt_img.size);
    if (!mem) rt_fatal("cannot allocate %llu bytes for the game image", (unsigned long long)rt_img.size);
    rt_img.base = (uint64_t)(uintptr_t)mem;
    if (game_set_image_base) game_set_image_base(rt_img.base);

    for (int i = 0; i < phnum; i++) {
        uint8_t *ph = so_data + phoff + (size_t)i * phentsize;
        if (*(uint32_t *)ph != 1) continue;
        uint64_t off = *(uint64_t *)(ph + 8), vaddr = *(uint64_t *)(ph + 16), filesz = *(uint64_t *)(ph + 32);
        memcpy((uint8_t *)mem + vaddr, so_data + off, filesz);   /* bss stays zero */
    }

    /* dynamic symbols from section headers */
    for (int i = 0; i < shnum; i++) {
        uint8_t *sh = so_data + shoff + (size_t)i * shentsize;
        uint32_t type = *(uint32_t *)(sh + 4);
        if (type == 11) { /* SHT_DYNSYM */
            uint64_t off = *(uint64_t *)(sh + 24), size = *(uint64_t *)(sh + 32);
            uint32_t link = *(uint32_t *)(sh + 40);
            uint8_t *strsh = so_data + shoff + (size_t)link * shentsize;
            dynsym = (const Elf64Sym *)(so_data + off);
            dynsym_count = size / sizeof(Elf64Sym);
            dynstr = (const char *)(so_data + *(uint64_t *)(strsh + 24));
        }
    }
    if (!dynsym) rt_fatal("no dynamic symbol table");

    uint64_t rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0;
    for (const int64_t *d = (const int64_t *)((uint8_t *)mem + dyn); d[0]; d += 2) {
        switch (d[0]) {
        case 7: rela = (uint64_t)d[1]; break;
        case 8: relasz = (uint64_t)d[1]; break;
        case 23: jmprel = (uint64_t)d[1]; break;
        case 2: pltrelsz = (uint64_t)d[1]; break;
        case 25: rt_img.init_array = (uint64_t)d[1]; break;
        case 27: rt_img.init_count = (uint64_t)d[1] / 8; break;
        case 26: rt_img.fini_array = (uint64_t)d[1]; break;
        case 28: rt_img.fini_count = (uint64_t)d[1] / 8; break;
        }
    }
    if (rela) apply_relocs(rela, relasz);
    if (jmprel) apply_relocs(jmprel, pltrelsz);

    func_syms = calloc(dynsym_count, sizeof *func_syms);
    for (size_t i = 0; i < dynsym_count; i++) {
        if (dynsym[i].shndx && (dynsym[i].info & 0xF) == 2) {
            func_syms[func_sym_count].addr = dynsym[i].value;
            func_syms[func_sym_count].name = dynstr + dynsym[i].name;
            func_sym_count++;
        }
    }
    qsort(func_syms, func_sym_count, sizeof *func_syms, symaddr_cmp);
    rt_log("loaded %s at %p (%llu KB), %u translated functions", so_path, mem,
           (unsigned long long)(rt_img.size >> 10), bdr_function_count);
}

uint64_t rt_symbol(const char *name) {
    for (size_t i = 0; i < dynsym_count; i++)
        if (dynsym[i].shndx && !strcmp(dynstr + dynsym[i].name, name)) return rt_img.base + dynsym[i].value;
    return 0;
}

const char *rt_symbol_name(uint64_t addr) {
    static char buf[512];
    uint64_t a = addr - rt_img.base;
    if (addr < rt_img.base || a >= rt_img.size) {
        snprintf(buf, sizeof buf, "%#llx (outside image)", (unsigned long long)addr);
        return buf;
    }
    size_t lo = 0, hi = func_sym_count;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (func_syms[m].addr <= a) lo = m + 1; else hi = m; }
    if (lo == 0) snprintf(buf, sizeof buf, "%#llx", (unsigned long long)a);
    else snprintf(buf, sizeof buf, "%s+%#llx (%#llx)", func_syms[lo - 1].name,
                  (unsigned long long)(a - func_syms[lo - 1].addr), (unsigned long long)a);
    return buf;
}

/* ------------------------------------------------------------------ thunks */

#define MAX_THUNKS 8192
static uint8_t *thunk_base;
static struct { bdr_fn fn; const char *name; } thunks[MAX_THUNKS];
static volatile long thunk_count;

static void thunks_init(void) {
    if (!thunk_base) {
        thunk_base = os_alloc_pages(MAX_THUNKS * 16);
        if (!thunk_base) rt_fatal("cannot allocate thunk region");
    }
}

uint64_t rt_thunk(bdr_fn fn, const char *name) {
    thunks_init();
    long i = __atomic_add_fetch(&thunk_count, 1, __ATOMIC_SEQ_CST) - 1;
    if (i >= MAX_THUNKS) rt_fatal("too many thunks");
    thunks[i].fn = fn;
    thunks[i].name = name;
    return (uint64_t)(uintptr_t)(thunk_base + (size_t)i * 16);
}

static uint64_t *import_addrs;

uint64_t rt_import_addr(const char *name) {
    if (!import_addrs) {
        import_addrs = calloc(rt_import_count, sizeof *import_addrs);
        for (unsigned i = 0; i < rt_import_count; i++) import_addrs[i] = rt_thunk(rt_imports[i].fn, rt_imports[i].name);
    }
    for (unsigned i = 0; i < rt_import_count; i++)
        if (!strcmp(rt_imports[i].name, name)) return import_addrs[i];
    return 0;
}

bdr_fn rt_lookup(uint64_t addr) {
    if (addr >= rt_img.base && addr < rt_img.base + rt_img.size) {
        uint64_t a = addr - rt_img.base;
        unsigned lo = 0, hi = bdr_function_count;
        while (lo < hi) {
            unsigned m = (lo + hi) / 2;
            if (bdr_function_table[m].addr < a) lo = m + 1; else hi = m;
        }
        if (lo < bdr_function_count && bdr_function_table[lo].addr == a) return bdr_function_table[lo].fn;
        return NULL;
    }
    if (thunk_base && addr >= (uint64_t)(uintptr_t)thunk_base && addr < (uint64_t)(uintptr_t)thunk_base + MAX_THUNKS * 16) {
        uint64_t i = (addr - (uint64_t)(uintptr_t)thunk_base) / 16;
        if (i < (uint64_t)thunk_count && (addr & 15) == 0) return thunks[i].fn;
    }
    return NULL;
}

/* ------------------------------------------------------------------ hooks used by translated code */

void bdr_call_indirect(CPU *c, uint64_t target) {
    bdr_fn fn = rt_lookup(target);
    if (!fn) rt_fatal("indirect call to unknown address %s (lr %s)", rt_symbol_name(target), rt_symbol_name(c->x[30]));
    fn(c);
}

void bdr_brk(CPU *c, uint32_t imm, uint64_t pc) {
    rt_fatal("guest trap (brk #%#x) at %s, lr %s", imm, rt_symbol_name(pc), rt_symbol_name(c->x[30]));
}

void bdr_fell_off(CPU *c, uint64_t pc) {
    rt_fatal("guest code ran past the end of a function at %s, lr %s", rt_symbol_name(pc), rt_symbol_name(c->x[30]));
}

void bdr_unhandled(CPU *c, uint64_t pc, const char *what) {
    rt_fatal("unhandled guest operation '%s' at %s, lr %s", what, rt_symbol_name(pc), rt_symbol_name(c->x[30]));
}

uint64_t bdr_read_sysreg(CPU *c, uint32_t key) {
    (void)c;
    rt_log("read of unknown system register %#x", key);
    return 0;
}

void bdr_write_sysreg(CPU *c, uint32_t key, uint64_t v) {
    (void)c;
    rt_log("write of unknown system register %#x = %#llx", key, (unsigned long long)v);
}

/* ------------------------------------------------------------------ C++ exceptions */

static __thread BdrEhFrame *eh_top;

BdrEhFrame **bdr_eh_top(void) { return &eh_top; }

/* Called when a libgcc unwinder entry point "returns" to a landing pad: x30 = pad, sp = the
 * target frame's stack pointer, other registers already restored by the unwinder. */
_Noreturn void bdr_eh_resume(CPU *c) {
    uint64_t pc = c->x[30] - rt_img.base, sp = c->sp;
    for (BdrEhFrame *fr = eh_top; fr; fr = fr->prev) {
        if (pc >= fr->start && pc < fr->end && fr->entry_sp > sp) {
            if (rt_verbose) rt_log("exception: resuming at %s", rt_symbol_name(c->x[30]));
            eh_top = fr;
            fr->target = pc;
            longjmp(fr->jb, 1);
        }
    }
    rt_fatal("exception: no active frame for landing pad %s (sp %#llx)", rt_symbol_name(c->x[30]), (unsigned long long)sp);
}

/* ------------------------------------------------------------------ guest setjmp/longjmp */

#define SJ_SLOTS 64
typedef struct {
    uint64_t guest_buf;              /* guest jmp_buf address (0 = free) */
    uint64_t x[11];                  /* x19..x29 */
    uint64_t lr, sp;
    uint64_t d[8];                   /* d8..d15 (low halves of v8..v15) */
    BdrEhFrame *eh_top;
    uint64_t value;
    bdr_jmp_buf jb;
} SjSlot;

static __thread SjSlot *sj_slots;
static __thread int sj_next;

static SjSlot *sj_table(void) {
    if (!sj_slots) sj_slots = calloc(SJ_SLOTS, sizeof *sj_slots);
    return sj_slots;
}

int bdr_gsetjmp(CPU *c) {
    SjSlot *t = sj_table();
    int slot = -1;
    for (int i = 0; i < SJ_SLOTS; i++) if (t[i].guest_buf == c->x[0]) { slot = i; break; }
    if (slot < 0) { slot = sj_next; sj_next = (sj_next + 1) % SJ_SLOTS; }
    SjSlot *s = &t[slot];
    s->guest_buf = c->x[0];
    memcpy(s->x, &c->x[19], sizeof s->x);
    s->lr = c->x[30];
    s->sp = c->sp;
    for (int i = 0; i < 8; i++) s->d[i] = c->v[8 + i].d[0];
    s->eh_top = eh_top;
    return slot;
}

bdr_jmp_buf *bdr_gsetjmp_buf(int slot) { return &sj_table()[slot].jb; }
uint64_t bdr_gsetjmp_value(int slot) { return sj_table()[slot].value; }

IMPORT(longjmp) {
    SjSlot *t = sj_table();
    for (int i = 0; i < SJ_SLOTS; i++) {
        SjSlot *s = &t[i];
        if (s->guest_buf != c->x[0]) continue;
        memcpy(&c->x[19], s->x, sizeof s->x);
        c->x[30] = s->lr;
        c->sp = s->sp;
        for (int k = 0; k < 8; k++) { V128 v = {0}; v.d[0] = s->d[k]; c->v[8 + k] = v; }
        eh_top = s->eh_top;
        s->value = (uint32_t)c->x[1] ? (uint32_t)c->x[1] : 1;
        longjmp(s->jb, 1);
    }
    rt_fatal("longjmp to an unknown jmp_buf %#llx (lr %s)", (unsigned long long)c->x[0], rt_symbol_name(c->x[30]));
}

IMPORT(setjmp) { rt_fatal("setjmp called through a function pointer is not supported (lr %s)", rt_symbol_name(c->x[30])); }

/* ------------------------------------------------------------------ diagnostics */

void bdr_hook_cxa_throw(CPU *c) {
    /* __cxa_throw(void *obj, std::type_info *type, void (*dtor)(void*)); type_info: {vtable, const char *name} */
    const char *type = c->x[1] ? (const char *)PTR(*(uint64_t *)PTR(c->x[1] + 8)) : "?";
    rt_log("C++ exception thrown: %s, from %s", type, rt_symbol_name(c->x[30]));
}

typedef struct { uintptr_t host; uint64_t guest; } HostFn;
static HostFn *host_fns;

static int hostfn_cmp(const void *a, const void *b) {
    uintptr_t x = ((const HostFn *)a)->host, y = ((const HostFn *)b)->host;
    return x < y ? -1 : x > y;
}

static uint64_t guest_function_at_host(uintptr_t rip) {
    if (!host_fns) {
        host_fns = malloc(sizeof *host_fns * bdr_function_count);
        for (unsigned i = 0; i < bdr_function_count; i++) {
            host_fns[i].host = (uintptr_t)bdr_function_table[i].fn;
            host_fns[i].guest = bdr_function_table[i].addr;
        }
        qsort(host_fns, bdr_function_count, sizeof *host_fns, hostfn_cmp);
    }
    unsigned lo = 0, hi = bdr_function_count;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (host_fns[m].host <= rip) lo = m + 1; else hi = m; }
    return lo ? host_fns[lo - 1].guest : ~0ull;
}

#ifdef _WIN32
static LONG WINAPI crash_handler(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_PRIV_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
    uint64_t g = guest_function_at_host(rip);
    rt_log("CRASH: exception %#lx at host %p, fault address %#llx", code, (void *)rip,
           (unsigned long long)(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));
    if (g != ~0ull) rt_log("  in translated function %s", rt_symbol_name(rt_img.base + g));
    CPU *c = &rt_thread_current()->cpu;
    rt_log("  guest lr %s", rt_symbol_name(c->x[30]));
    rt_log("  guest sp %#llx  x0 %#llx  x1 %#llx  x2 %#llx  x19 %#llx  x20 %#llx", (unsigned long long)c->sp,
           (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
           (unsigned long long)c->x[19], (unsigned long long)c->x[20]);
    fflush(stderr);
    _Exit(4);
}

void rt_install_crash_handler(void) { AddVectoredExceptionHandler(1, crash_handler); }
#else
#include <signal.h>
#if (defined(__linux__) && defined(__x86_64__)) || (defined(__APPLE__) && defined(__aarch64__))
#ifdef __APPLE__
#include <sys/ucontext.h>   /* <ucontext.h> is the deprecated API, an error without _XOPEN_SOURCE */
#else
#include <ucontext.h>
#endif
#define HAVE_CRASH_PC 1
#endif
static void crash_signal(int sig, siginfo_t *info, void *uc) {
    rt_log("CRASH: signal %d, fault address %p", sig, info ? info->si_addr : NULL);
#ifdef HAVE_CRASH_PC
#ifdef __APPLE__
    uintptr_t rip = (uintptr_t)((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
#else
    uintptr_t rip = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    uint64_t g = guest_function_at_host(rip);
    rt_log("  at host %p", (void *)rip);
    if (g != ~0ull) rt_log("  in translated function %s", rt_symbol_name(rt_img.base + g));
#else
    (void)uc;
#endif
    CPU *c = &rt_thread_current()->cpu;
    rt_log("  guest lr %s", rt_symbol_name(c->x[30]));
    fflush(stderr);
    _Exit(4);
}

void rt_install_crash_handler(void) {
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_signal;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}
#endif

/* ------------------------------------------------------------------ guest threads */

static __thread RtThread *cur_thread;
static volatile long thread_ids = 1000;

RtThread *rt_thread_current(void) {
    RtThread *t = cur_thread;
    if (t) return t;
    t = calloc(1, sizeof *t);
    t->stack_size = 8u << 20;
    t->stack = os_alloc_pages(t->stack_size);
    t->tls = os_alloc_pages(0x1000);
    if (!t->stack || !t->tls) rt_fatal("cannot allocate guest thread state");
    t->tls[0] = (uint64_t)(uintptr_t)t->tls;              /* TLS_SLOT_SELF */
    t->tls[1] = (uint64_t)__atomic_add_fetch(&thread_ids, 1, __ATOMIC_SEQ_CST); /* TLS_SLOT_THREAD_ID */
    t->tls[5] = 0x2F8DD23A5E1C3B71ull;                     /* TLS_SLOT_STACK_GUARD (read at [tp, #0x28]) */
    t->cpu.sp = ((uint64_t)(uintptr_t)t->stack + t->stack_size - 64) & ~15ull;
    t->cpu.tpidr = (uint64_t)(uintptr_t)t->tls;
    t->cpu.excl_addr = ~0ull;
    cur_thread = t;
    return t;
}

void rt_call_cpu(CPU *c, uint64_t fn) {
    bdr_fn f = rt_lookup(fn);
    if (!f) rt_fatal("call to unknown guest address %s", rt_symbol_name(fn));
    uint64_t saved_lr = c->x[30];
    c->x[30] = 0;
    f(c);
    c->x[30] = saved_lr;
}

uint64_t rt_call(uint64_t fn, int n, ...) {
    CPU *c = rt_cpu();
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n && i < 8; i++) c->x[i] = va_arg(ap, uint64_t);
    va_end(ap);
    rt_call_cpu(c, fn);
    return c->x[0];
}

/* ------------------------------------------------------------------ errno */

int *rt_errno_ptr(void) { return &rt_thread_current()->guest_errno; }

/* Host errno values (MSVCRT/UCRT) mostly match Linux for the common ones (ENOENT=2, EACCES=13,
 * EEXIST=17, EINVAL=22...). Map the few that differ. */
void rt_set_errno(int e) {
    int g = e;
    switch (e) {
    case ENOTEMPTY: g = 39; break;
    case ENAMETOOLONG: g = 36; break;
    case ENOSYS: g = 38; break;
    default: break;
    }
    *rt_errno_ptr() = g;
}

/* ------------------------------------------------------------------ AAPCS64 argument readers */

void rt_args_regs(RtArgs *a, CPU *c, int first_gr, int first_vr) {
    a->c = c; a->gr = first_gr; a->vr = first_vr; a->stack = c->sp; a->va = 0;
}

/* struct va_list { void *stack; void *gr_top; void *vr_top; int gr_offs; int vr_offs; } */
void rt_args_valist(RtArgs *a, CPU *c, uint64_t va) {
    a->c = c; a->va = va;
}

uint64_t rt_arg_int(RtArgs *a) {
    if (a->va) {
        uint8_t *v = PTR(a->va);
        int32_t *gr_offs = (int32_t *)(v + 24);
        uint64_t addr;
        if (*gr_offs < 0) {
            addr = *(uint64_t *)(v + 8) + (int64_t)*gr_offs;
            *gr_offs += 8;
        } else {
            addr = *(uint64_t *)v;
            *(uint64_t *)v = addr + 8;
        }
        return *(uint64_t *)PTR(addr);
    }
    if (a->gr < 8) return a->c->x[a->gr++];
    uint64_t v = *(uint64_t *)PTR(a->stack);
    a->stack += 8;
    return v;
}

double rt_arg_double(RtArgs *a) {
    if (a->va) {
        uint8_t *v = PTR(a->va);
        int32_t *vr_offs = (int32_t *)(v + 28);
        uint64_t addr;
        if (*vr_offs < 0) {
            addr = *(uint64_t *)(v + 16) + (int64_t)*vr_offs;
            *vr_offs += 16;
        } else {
            addr = *(uint64_t *)v;
            *(uint64_t *)v = addr + 8;
        }
        return *(double *)PTR(addr);
    }
    if (a->vr < 8) return a->c->v[a->vr++].fd[0];
    double d = *(double *)PTR(a->stack);
    a->stack += 8;
    return d;
}

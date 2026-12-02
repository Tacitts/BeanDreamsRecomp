/* bionic libc stand-ins: memory, strings, conversions, ctype, wide chars, locale, math, misc.
 * Guest ABI: LP64 (long = 64-bit), wchar_t = 32-bit, long double = IEEE binary128. */
#include "rt.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* ------------------------------------------------------------ memory
 * Every block carries a 16-byte header {raw pointer, size} just below the returned pointer, so
 * malloc/posix_memalign/realloc/free all interoperate. */

static void *g_alloc(size_t n, size_t align) {
    if (align < 16) align = 16;
    uint8_t *raw = malloc(n + align + 16);
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + 16 + align - 1) & ~(uintptr_t)(align - 1);
    ((void **)p)[-2] = raw;
    ((size_t *)p)[-1] = n;
    return (void *)p;
}

static void g_free(void *p) {
    if (p) free(((void **)p)[-2]);
}

IMPORT(malloc) { RET(g_alloc(ARG(0), 16)); }
IMPORT(calloc) {
    size_t n = ARG(0) * ARG(1);
    void *p = g_alloc(n, 16);
    if (p) memset(p, 0, n);
    RET(p);
}
IMPORT(free) { g_free(PTR(ARG(0))); }
IMPORT(realloc) {
    void *old = PTR(ARG(0));
    size_t n = ARG(1);
    if (!old) { RET(g_alloc(n, 16)); return; }
    if (!n) { g_free(old); RET(0); return; }
    size_t on = ((size_t *)old)[-1];
    void *p = g_alloc(n, 16);
    if (p) { memcpy(p, old, on < n ? on : n); g_free(old); }
    RET(p);
}
IMPORT(posix_memalign) {
    void *p = g_alloc(ARG(2), ARG(1));
    if (!p) { RET(12); return; }
    *(void **)PTR(ARG(0)) = p;
    RET(0);
}

/* ------------------------------------------------------------ mem / str */

IMPORT(memcpy) { memcpy(PTR(ARG(0)), PTR(ARG(1)), ARG(2)); }
IMPORT(memmove) { memmove(PTR(ARG(0)), PTR(ARG(1)), ARG(2)); }
IMPORT(memset) { memset(PTR(ARG(0)), (int)ARG(1), ARG(2)); }
IMPORT(memcmp) { RET((int64_t)memcmp(PTR(ARG(0)), PTR(ARG(1)), ARG(2))); }
IMPORT(memchr) { RET(memchr(PTR(ARG(0)), (int)ARG(1), ARG(2))); }
IMPORT(strlen) { RET(strlen(PTR(ARG(0)))); }
IMPORT(strcmp) { RET((int64_t)strcmp(PTR(ARG(0)), PTR(ARG(1)))); }
IMPORT(strncmp) { RET((int64_t)strncmp(PTR(ARG(0)), PTR(ARG(1)), ARG(2))); }
IMPORT(strcpy) { strcpy(PTR(ARG(0)), PTR(ARG(1))); }
IMPORT(strncpy) { strncpy(PTR(ARG(0)), PTR(ARG(1)), ARG(2)); }
IMPORT(strcat) { strcat(PTR(ARG(0)), PTR(ARG(1))); }
IMPORT(strrchr) { RET(strrchr(PTR(ARG(0)), (int)ARG(1))); }
IMPORT(strstr) { RET(strstr(PTR(ARG(0)), PTR(ARG(1)))); }
IMPORT(strcoll) { RET((int64_t)strcmp(PTR(ARG(0)), PTR(ARG(1)))); }
IMPORT(strxfrm) {
    const char *s = PTR(ARG(1));
    size_t n = strlen(s), cap = ARG(2);
    if (cap) { strncpy(PTR(ARG(0)), s, cap); }
    RET(n);
}
IMPORT(strerror) { RET(strerror((int)ARG(0))); }
IMPORT(strerror_r) {
    strncpy(PTR(ARG(1)), strerror((int)ARG(0)), ARG(2));
    if (ARG(2)) ((char *)PTR(ARG(1)))[ARG(2) - 1] = 0;
    RET(0);
}

/* ------------------------------------------------------------ wide (32-bit wchar_t) */

typedef uint32_t gwchar;

IMPORT(wcslen) { const gwchar *s = PTR(ARG(0)); size_t n = 0; while (s[n]) n++; RET(n); }
IMPORT(wmemcpy) { memcpy(PTR(ARG(0)), PTR(ARG(1)), ARG(2) * 4); }
IMPORT(wmemmove) { memmove(PTR(ARG(0)), PTR(ARG(1)), ARG(2) * 4); }
IMPORT(wmemset) { gwchar *d = PTR(ARG(0)); for (size_t i = 0; i < ARG(2); i++) d[i] = (gwchar)ARG(1); }
IMPORT(wmemcmp) {
    const gwchar *a = PTR(ARG(0)), *b = PTR(ARG(1));
    int64_t r = 0;
    for (size_t i = 0; i < ARG(2); i++) if (a[i] != b[i]) { r = a[i] < b[i] ? -1 : 1; break; }
    RET(r);
}
IMPORT(wmemchr) {
    gwchar *s = PTR(ARG(0));
    for (size_t i = 0; i < ARG(2); i++) if (s[i] == (gwchar)ARG(1)) { RET(s + i); return; }
    RET(0);
}
IMPORT(wcscoll) {
    const gwchar *a = PTR(ARG(0)), *b = PTR(ARG(1));
    while (*a && *a == *b) { a++; b++; }
    RET((int64_t)(*a < *b ? -1 : *a > *b));
}
IMPORT(wcsxfrm) {
    const gwchar *s = PTR(ARG(1));
    size_t n = 0; while (s[n]) n++;
    if (ARG(2)) { gwchar *d = PTR(ARG(0)); size_t k = n < ARG(2) - 1 ? n : ARG(2) - 1; memcpy(d, s, k * 4); d[k] = 0; }
    RET(n);
}

/* UTF-8 <-> UTF-32 (the runtime's only locale is C.UTF-8) */
static int utf8_decode(const uint8_t *s, size_t n, gwchar *out) {
    if (!n) return -2;
    uint8_t c = s[0];
    int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : -1;
    if (len < 0) return -1;
    if ((size_t)len > n) return -2;
    gwchar w = len == 1 ? c : c & (0x7F >> len);
    for (int i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) return -1;
        w = (w << 6) | (s[i] & 0x3F);
    }
    *out = w;
    return len;
}

static int utf8_encode(gwchar w, char *out) {
    if (w < 0x80) { out[0] = (char)w; return 1; }
    if (w < 0x800) { out[0] = (char)(0xC0 | w >> 6); out[1] = (char)(0x80 | (w & 63)); return 2; }
    if (w < 0x10000) { out[0] = (char)(0xE0 | w >> 12); out[1] = (char)(0x80 | ((w >> 6) & 63)); out[2] = (char)(0x80 | (w & 63)); return 3; }
    if (w < 0x110000) {
        out[0] = (char)(0xF0 | w >> 18); out[1] = (char)(0x80 | ((w >> 12) & 63));
        out[2] = (char)(0x80 | ((w >> 6) & 63)); out[3] = (char)(0x80 | (w & 63)); return 4;
    }
    return -1;
}

IMPORT(__ctype_get_mb_cur_max) { RET(4); }
IMPORT(btowc) { int64_t b = (int32_t)ARG(0); RET(b >= 0 && b < 0x80 ? (uint64_t)b : (uint64_t)0xFFFFFFFFu); }
IMPORT(wctob) { uint32_t w = (uint32_t)ARG(0); RET(w < 0x80 ? (int64_t)w : -1); }
IMPORT(mbtowc) {
    if (!ARG(1)) { RET(0); return; }
    gwchar w;
    int r = utf8_decode(PTR(ARG(1)), ARG(2), &w);
    if (r < 0) { rt_set_errno(EILSEQ); RET(-1); return; }
    if (ARG(0)) *(gwchar *)PTR(ARG(0)) = w;
    RET(w ? r : 0);
}
IMPORT(mbrtowc) {
    if (!ARG(1)) { RET(0); return; }
    gwchar w;
    int r = utf8_decode(PTR(ARG(1)), ARG(2), &w);
    if (r == -1) { rt_set_errno(EILSEQ); RET((uint64_t)-1); return; }
    if (r == -2) { RET((uint64_t)-2); return; }
    if (ARG(0)) *(gwchar *)PTR(ARG(0)) = w;
    RET(w ? (uint64_t)r : 0);
}
IMPORT(mbrlen) {
    gwchar w;
    int r = utf8_decode(PTR(ARG(0)), ARG(1), &w);
    RET(r == -1 ? (uint64_t)-1 : r == -2 ? (uint64_t)-2 : (w ? (uint64_t)r : 0));
}
IMPORT(wcrtomb) {
    char tmp[4];
    char *d = ARG(0) ? PTR(ARG(0)) : tmp;
    int r = utf8_encode((gwchar)ARG(1), d);
    if (r < 0) { rt_set_errno(EILSEQ); RET((uint64_t)-1); return; }
    RET(r);
}
/* mbsnrtowcs(dst, const char **src, nms, len, ps) */
static uint64_t mbs_to_wcs(gwchar *dst, const char **srcp, size_t nms, size_t len) {
    const uint8_t *s = (const uint8_t *)*srcp, *end = s + nms;
    size_t n = 0;
    while (!dst || n < len) {
        gwchar w;
        int r = utf8_decode(s, (size_t)(end - s), &w);
        if (r == -2) break;
        if (r == -1) { rt_set_errno(EILSEQ); if (dst) *srcp = (const char *)s; return (uint64_t)-1; }
        if (dst) dst[n] = w;
        if (!w) { if (dst) *srcp = NULL; return n; }
        s += r; n++;
    }
    if (dst) *srcp = (const char *)s;
    return n;
}
IMPORT(mbsnrtowcs) {
    const char **src = PTR(ARG(1));
    const char *tmp = *src;
    RET(mbs_to_wcs(ARG(0) ? PTR(ARG(0)) : NULL, ARG(0) ? src : &tmp, ARG(2), ARG(3)));
}
IMPORT(mbsrtowcs) {
    const char **src = PTR(ARG(1));
    const char *tmp = *src;
    RET(mbs_to_wcs(ARG(0) ? PTR(ARG(0)) : NULL, ARG(0) ? src : &tmp, (size_t)-1 / 2, ARG(2)));
}
/* wcsnrtombs(dst, const wchar_t **src, nwc, len, ps) */
IMPORT(wcsnrtombs) {
    char *dst = PTR(ARG(0));
    const gwchar **srcp = PTR(ARG(1));
    const gwchar *s = *srcp;
    size_t nwc = ARG(2), len = ARG(3), n = 0;
    for (size_t i = 0; i < nwc; i++) {
        char b[4];
        int r = utf8_encode(s[i], b);
        if (r < 0) { rt_set_errno(EILSEQ); RET((uint64_t)-1); return; }
        if (dst && n + (size_t)r > len) { if (dst) *srcp = s + i; RET(n); return; }
        if (dst) memcpy(dst + n, b, (size_t)r);
        if (!s[i]) { if (dst) *srcp = NULL; RET(n); return; }
        n += (size_t)r;
    }
    if (dst) *srcp = s + nwc;
    RET(n);
}

/* ------------------------------------------------------------ ctype (C locale) */

IMPORT(isspace) { RET(isspace((int)ARG(0) & 0xFF) != 0 && (int)ARG(0) >= 0 && (int)ARG(0) < 256); }
IMPORT(islower) { int ch = (int)ARG(0); RET(ch >= 'a' && ch <= 'z'); }
IMPORT(isupper) { int ch = (int)ARG(0); RET(ch >= 'A' && ch <= 'Z'); }
IMPORT(isxdigit) { int ch = (int)ARG(0); RET((ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'f')); }
IMPORT(tolower) { int ch = (int)ARG(0); RET((int64_t)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch)); }
IMPORT(toupper) { int ch = (int)ARG(0); RET((int64_t)(ch >= 'a' && ch <= 'z' ? ch - 32 : ch)); }
#define WCLASS(name, expr) IMPORT(name) { uint32_t w = (uint32_t)ARG(0); RET(w < 128 ? (expr) != 0 : 0); }
WCLASS(iswalpha, isalpha((int)w))
WCLASS(iswblank, w == ' ' || w == '\t')
WCLASS(iswcntrl, iscntrl((int)w))
WCLASS(iswdigit, isdigit((int)w))
WCLASS(iswlower, islower((int)w))
WCLASS(iswprint, isprint((int)w))
WCLASS(iswpunct, ispunct((int)w))
WCLASS(iswspace, isspace((int)w))
WCLASS(iswupper, isupper((int)w))
WCLASS(iswxdigit, isxdigit((int)w))
IMPORT(towlower) { uint32_t w = (uint32_t)ARG(0); RET(w >= 'A' && w <= 'Z' ? w + 32 : w); }
IMPORT(towupper) { uint32_t w = (uint32_t)ARG(0); RET(w >= 'a' && w <= 'z' ? w - 32 : w); }

/* ------------------------------------------------------------ locale (only "C") */

static uint8_t g_locale_obj[64];
IMPORT(setlocale) { static char c_name[] = "C"; RET(c_name); }
IMPORT(newlocale) { RET(g_locale_obj); }
IMPORT(freelocale) { (void)c; }
IMPORT(uselocale) { RET(g_locale_obj); }
IMPORT(localeconv) {
    /* bionic struct lconv: 10 char* then 14 char fields */
    static char dot[] = ".", empty[] = "";
    static struct { char *p[10]; char ch[14]; } lc;
    for (int i = 0; i < 10; i++) lc.p[i] = empty;
    lc.p[0] = dot;
    memset(lc.ch, 127, sizeof lc.ch);
    RET(&lc);
}

/* ------------------------------------------------------------ number conversions (LP64) */

static void set_endptr(CPU *c, int idx, const void *base, const void *end) {
    if (ARG(idx)) *(uint64_t *)PTR(ARG(idx)) = ARG(0) + (uint64_t)((const char *)end - (const char *)base);
}

IMPORT(strtol) { char *e; long long v = strtoll(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtoll) { char *e; long long v = strtoll(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtoll_l) { char *e; long long v = strtoll(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtoul) { char *e; unsigned long long v = strtoull(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtoull) { char *e; unsigned long long v = strtoull(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtoull_l) { char *e; unsigned long long v = strtoull(PTR(ARG(0)), &e, (int)ARG(2)); set_endptr(c, 1, PTR(ARG(0)), e); RET(v); }
IMPORT(strtod) { char *e; double v = strtod(PTR(ARG(0)), &e); set_endptr(c, 1, PTR(ARG(0)), e); RETD(v); }
IMPORT(strtof) { char *e; float v = strtof(PTR(ARG(0)), &e); set_endptr(c, 1, PTR(ARG(0)), e); RETF(v); }

/* long double (binary128) results go in q0 */
static V128 double_to_quad(double d) {
    uint64_t b; memcpy(&b, &d, 8);
    uint64_t sign = b >> 63, m = b & 0xFFFFFFFFFFFFFull;
    int e = (int)((b >> 52) & 0x7FF);
    V128 q = {0};
    uint64_t qe;
    if (e == 0 && m == 0) qe = 0;
    else if (e == 0x7FF) qe = 0x7FFF;
    else if (e == 0) { /* subnormal double: normalise */
        int shift = 0;
        while (!(m & (1ull << 52))) { m <<= 1; shift++; }
        m &= 0xFFFFFFFFFFFFFull;
        qe = (uint64_t)(1 - 1023 - shift + 16383);
    } else qe = (uint64_t)(e - 1023 + 16383);
    q.d[1] = (sign << 63) | (qe << 48) | (m >> 4);
    q.d[0] = m << 60;
    return q;
}
IMPORT(strtold) { char *e; double v = strtod(PTR(ARG(0)), &e); set_endptr(c, 1, PTR(ARG(0)), e); c->v[0] = double_to_quad(v); }
IMPORT(strtold_l) { char *e; double v = strtod(PTR(ARG(0)), &e); set_endptr(c, 1, PTR(ARG(0)), e); c->v[0] = double_to_quad(v); }

/* wide versions: convert to UTF-8, parse, map the end pointer back (ASCII digits only) */
static size_t w2a(const gwchar *w, char *out, size_t cap) {
    size_t i = 0;
    for (; w[i] && i + 1 < cap; i++) out[i] = w[i] < 128 ? (char)w[i] : '?';
    out[i] = 0;
    return i;
}
static void set_wend(CPU *c, int idx, const char *buf, const char *end) {
    if (ARG(idx)) *(uint64_t *)PTR(ARG(idx)) = ARG(0) + (uint64_t)(end - buf) * 4;
}
#define WCONV_INT(name, fn, T) IMPORT(name) { char b[256]; w2a(PTR(ARG(0)), b, sizeof b); char *e; T v = fn(b, &e, (int)ARG(2)); set_wend(c, 1, b, e); RET(v); }
WCONV_INT(wcstol, strtoll, long long)
WCONV_INT(wcstoll, strtoll, long long)
WCONV_INT(wcstoul, strtoull, unsigned long long)
WCONV_INT(wcstoull, strtoull, unsigned long long)
IMPORT(wcstod) { char b[256]; w2a(PTR(ARG(0)), b, sizeof b); char *e; double v = strtod(b, &e); set_wend(c, 1, b, e); RETD(v); }
IMPORT(wcstof) { char b[256]; w2a(PTR(ARG(0)), b, sizeof b); char *e; float v = strtof(b, &e); set_wend(c, 1, b, e); RETF(v); }
IMPORT(wcstold) { char b[256]; w2a(PTR(ARG(0)), b, sizeof b); char *e; double v = strtod(b, &e); set_wend(c, 1, b, e); c->v[0] = double_to_quad(v); }

/* ------------------------------------------------------------ formatted output / input */

IMPORT(snprintf) { RtArgs a; rt_args_regs(&a, c, 3, 0); RET((int64_t)rt_vformat(PTR(ARG(0)), ARG(1), PTR(ARG(2)), &a)); }
IMPORT(vsnprintf) { RtArgs a; rt_args_valist(&a, c, ARG(3)); RET((int64_t)rt_vformat(PTR(ARG(0)), ARG(1), PTR(ARG(2)), &a)); }
IMPORT(sprintf) { RtArgs a; rt_args_regs(&a, c, 2, 0); RET((int64_t)rt_vformat(PTR(ARG(0)), (size_t)1 << 30, PTR(ARG(1)), &a)); }
IMPORT(vasprintf) {
    RtArgs a, b;
    rt_args_valist(&a, c, ARG(2));
    uint8_t saved[32];
    memcpy(saved, PTR(ARG(2)), 32);
    int n = rt_vformat(NULL, 0, PTR(ARG(1)), &a);
    memcpy(PTR(ARG(2)), saved, 32);
    char *out = g_alloc((size_t)n + 1, 16);
    rt_args_valist(&b, c, ARG(2));
    rt_vformat(out, (size_t)n + 1, PTR(ARG(1)), &b);
    *(uint64_t *)PTR(ARG(0)) = (uint64_t)(uintptr_t)out;
    RET(n);
}
IMPORT(sscanf) { RtArgs a; rt_args_regs(&a, c, 2, 0); RET((int64_t)rt_vscan(PTR(ARG(0)), PTR(ARG(1)), &a)); }
IMPORT(vsscanf) { RtArgs a; rt_args_valist(&a, c, ARG(2)); RET((int64_t)rt_vscan(PTR(ARG(0)), PTR(ARG(1)), &a)); }
IMPORT(swprintf) {
    /* swprintf(wchar_t *buf, size_t n, const wchar_t *fmt, ...): convert format to UTF-8 and back */
    char fmt[1024], out[2048];
    w2a(PTR(ARG(2)), fmt, sizeof fmt);
    RtArgs a; rt_args_regs(&a, c, 3, 0);
    int n = rt_vformat(out, sizeof out, fmt, &a);
    gwchar *d = PTR(ARG(0));
    size_t cap = ARG(1);
    if (!cap) { RET(-1); return; }
    size_t i = 0;
    for (; out[i] && i + 1 < cap; i++) d[i] = (uint8_t)out[i];
    d[i] = 0;
    RET((size_t)n < cap ? (int64_t)n : -1);
}

/* ------------------------------------------------------------ math (floats in v registers) */

IMPORT(acosf) { RETF(acosf(FARG(0))); }
IMPORT(asinf) { RETF(asinf(FARG(0))); }
IMPORT(atan2f) { RETF(atan2f(FARG(0), FARG(1))); }
IMPORT(cosf) { RETF(cosf(FARG(0))); }
IMPORT(sinf) { RETF(sinf(FARG(0))); }
IMPORT(expf) { RETF(expf(FARG(0))); }
IMPORT(logf) { RETF(logf(FARG(0))); }
IMPORT(log10f) { RETF(log10f(FARG(0))); }
IMPORT(powf) { RETF(powf(FARG(0), FARG(1))); }
IMPORT(fmodf) { RETF(fmodf(FARG(0), FARG(1))); }
IMPORT(fmod) { RETD(fmod(DARG(0), DARG(1))); }
IMPORT(log10) { RETD(log10(DARG(0))); }
IMPORT(modf) { double ip; double f = modf(DARG(0), &ip); *(double *)PTR(ARG(0)) = ip; RETD(f); }
IMPORT(modff) { float ip; float f = modff(FARG(0), &ip); *(float *)PTR(ARG(0)) = ip; RETF(f); }
IMPORT(sincosf) { float x = FARG(0); *(float *)PTR(ARG(0)) = sinf(x); *(float *)PTR(ARG(1)) = cosf(x); }

/* ------------------------------------------------------------ misc */

static uint64_t rand_state = 1;
IMPORT(rand) { rand_state = rand_state * 6364136223846793005ull + 1442695040888963407ull; RET((rand_state >> 33) & 0x7FFFFFFF); }

static __thread uint64_t qsort_cmp;
static int qsort_trampoline(const void *a, const void *b) {
    return (int)rt_call(qsort_cmp, 2, (uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)b);
}
IMPORT(qsort) {
    uint64_t saved = qsort_cmp;
    uint64_t sp = c->sp;
    qsort_cmp = ARG(3);
    qsort(PTR(ARG(0)), ARG(1), ARG(2), qsort_trampoline);
    qsort_cmp = saved;
    c->sp = sp;
}

IMPORT(__errno) { RET(rt_errno_ptr()); }
IMPORT(__stack_chk_fail) { rt_fatal("stack protector check failed (guest stack corruption), lr %s", rt_symbol_name(c->x[30])); }
IMPORT(abort) { rt_fatal("guest called abort(), lr %s", rt_symbol_name(c->x[30])); }
IMPORT(android_set_abort_message) { rt_log("abort message: %s", (const char *)PTR(ARG(0))); }

IMPORT(__android_log_write) {
    static const char *pri[] = {"?", "?", "V", "D", "I", "W", "E", "F", "S"};
    int p = (int)ARG(0);
    rt_log("[%s/%s] %s", p >= 0 && p < 9 ? pri[p] : "?", ARG(1) ? (const char *)PTR(ARG(1)) : "", (const char *)PTR(ARG(2)));
    RET(1);
}
IMPORT(__android_log_print) {
    static const char *pri[] = {"?", "?", "V", "D", "I", "W", "E", "F", "S"};
    char buf[4096];
    RtArgs a; rt_args_regs(&a, c, 3, 0);
    rt_vformat(buf, sizeof buf, PTR(ARG(2)), &a);
    int p = (int)ARG(0);
    rt_log("[%s/%s] %s", p >= 0 && p < 9 ? pri[p] : "?", ARG(1) ? (const char *)PTR(ARG(1)) : "", buf);
    RET(1);
}
IMPORT(openlog) { (void)c; }
IMPORT(closelog) { (void)c; }
IMPORT(syslog) {
    char buf[4096];
    RtArgs a; rt_args_regs(&a, c, 2, 0);
    rt_vformat(buf, sizeof buf, PTR(ARG(1)), &a);
    rt_log("[syslog] %s", buf);
}

/* atexit handlers run at exit in reverse order */
static struct { uint64_t fn, arg; } atexits[4096];
static int n_atexit;
IMPORT(__cxa_atexit) {
    if (n_atexit < 4096) { atexits[n_atexit].fn = ARG(0); atexits[n_atexit].arg = ARG(1); n_atexit++; }
    RET(0);
}
IMPORT(__cxa_finalize) { (void)c; }

IMPORT(getenv) { RET(0); (void)ARG(0); }
IMPORT(getpid) { RET(GetCurrentProcessId()); }
IMPORT(geteuid) { RET(10123); }
IMPORT(sysconf) {
    switch ((int)ARG(0)) {
    case 0x27: RET(4096); break;                 /* _SC_PAGESIZE */
    case 0x60: case 0x61: {                      /* _SC_NPROCESSORS_CONF / ONLN */
        SYSTEM_INFO si; GetSystemInfo(&si); RET(si.dwNumberOfProcessors); break;
    }
    case 0x6: RET(100); break;                   /* _SC_CLK_TCK */
    default: rt_log("sysconf(%d) not implemented", (int)ARG(0)); RET(-1); break;
    }
}
IMPORT(sched_yield) { SwitchToThread(); RET(0); }

/* printf/scanf engines reading arguments the AArch64 (Android) way. */
#include "rt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *out; size_t cap, len; } Sink;

static void put(Sink *s, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s->len + 1 < s->cap) s->out[s->len] = p[i];
        s->len++;
    }
}

static void pad(Sink *s, char ch, int n) {
    while (n-- > 0) put(s, &ch, 1);
}

static size_t utf32_to_utf8(const uint32_t *w, int max, char *out, size_t cap) {
    size_t n = 0;
    for (int i = 0; (max < 0 || i < max) && w[i]; i++) {
        uint32_t c = w[i];
        char b[4]; int k;
        if (c < 0x80) { b[0] = (char)c; k = 1; }
        else if (c < 0x800) { b[0] = (char)(0xC0 | c >> 6); b[1] = (char)(0x80 | (c & 63)); k = 2; }
        else if (c < 0x10000) { b[0] = (char)(0xE0 | c >> 12); b[1] = (char)(0x80 | ((c >> 6) & 63)); b[2] = (char)(0x80 | (c & 63)); k = 3; }
        else { b[0] = (char)(0xF0 | c >> 18); b[1] = (char)(0x80 | ((c >> 12) & 63)); b[2] = (char)(0x80 | ((c >> 6) & 63)); b[3] = (char)(0x80 | (c & 63)); k = 4; }
        for (int j = 0; j < k; j++) { if (n + 1 < cap) out[n] = b[j]; n++; }
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return n;
}

int rt_vformat(char *out, size_t cap, const char *fmt, RtArgs *a) {
    Sink s = {out, cap, 0};
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { put(&s, p, 1); continue; }
        const char *spec = p++;
        if (*p == '%') { put(&s, "%", 1); continue; }
        char flags[8] = {0}; int nf = 0;
        while (*p && strchr("-+ #0'", *p)) { if (nf < 7) flags[nf++] = *p; p++; }
        int width = -1, prec = -1;
        if (*p == '*') { width = (int)rt_arg_int(a); p++; if (width < 0) { if (nf < 7) flags[nf++] = '-'; width = -width; } }
        else if (isdigit((unsigned char)*p)) { width = 0; while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0'); }
        if (*p == '.') {
            p++; prec = 0;
            if (*p == '*') { prec = (int)rt_arg_int(a); p++; }
            else while (isdigit((unsigned char)*p)) prec = prec * 10 + (*p++ - '0');
        }
        int len = 0; /* 0 int, 1 h, 2 hh, 3 l, 4 ll/j/z/t/q, 5 L */
        for (;;) {
            if (*p == 'h') { len = len == 1 ? 2 : 1; p++; }
            else if (*p == 'l') { len = len == 3 ? 4 : 3; p++; }
            else if (*p == 'L') { len = 5; p++; }
            else if (strchr("jztq", *p) && *p) { len = 4; p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        char hf[48], tmp[512];
        int n = 0;
        /* rebuild a host format for one value with explicit width/precision */
        char base[24];
        snprintf(base, sizeof base, "%%%s%s%s", flags,
                 width >= 0 ? "*" : "", prec >= 0 ? ".*" : "");
        switch (conv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)rt_arg_int(a);
            if (len == 0) v = (int32_t)v; else if (len == 1) v = (int16_t)v; else if (len == 2) v = (int8_t)v;
            snprintf(hf, sizeof hf, "%slld", base);
            goto emit_int_signed;
        emit_int_signed:
            if (width >= 0 && prec >= 0) n = snprintf(tmp, sizeof tmp, hf, width, prec, (long long)v);
            else if (width >= 0) n = snprintf(tmp, sizeof tmp, hf, width, (long long)v);
            else if (prec >= 0) n = snprintf(tmp, sizeof tmp, hf, prec, (long long)v);
            else n = snprintf(tmp, sizeof tmp, hf, (long long)v);
            put(&s, tmp, (size_t)n);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = rt_arg_int(a);
            if (len == 0) v = (uint32_t)v; else if (len == 1) v = (uint16_t)v; else if (len == 2) v = (uint8_t)v;
            snprintf(hf, sizeof hf, "%sll%c", base, conv);
            if (width >= 0 && prec >= 0) n = snprintf(tmp, sizeof tmp, hf, width, prec, (unsigned long long)v);
            else if (width >= 0) n = snprintf(tmp, sizeof tmp, hf, width, (unsigned long long)v);
            else if (prec >= 0) n = snprintf(tmp, sizeof tmp, hf, prec, (unsigned long long)v);
            else n = snprintf(tmp, sizeof tmp, hf, (unsigned long long)v);
            put(&s, tmp, (size_t)n);
            break;
        }
        case 'p': {
            uint64_t v = rt_arg_int(a);
            n = snprintf(tmp, sizeof tmp, "0x%llx", (unsigned long long)v);
            if (width > n && !strchr(flags, '-')) pad(&s, ' ', width - n);
            put(&s, tmp, (size_t)n);
            if (width > n && strchr(flags, '-')) pad(&s, ' ', width - n);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v;
            if (len == 5) {
                /* long double is IEEE binary128 on AArch64: passed in a v register / 16-byte slot.
                 * Only the register case is supported; convert the top bits to double. */
                V128 q;
                if (!a->va && a->vr < 8) q = a->c->v[a->vr++];
                else { rt_log("printf: %%L%c from stack/va_list not supported", conv); memset(&q, 0, sizeof q); }
                uint64_t hi = q.d[1], lo = q.d[0];
                int sign = (int)(hi >> 63);
                int e = (int)((hi >> 48) & 0x7FFF);
                uint64_t m = ((hi & 0xFFFFFFFFFFFFull) << 4) | (lo >> 60);
                uint64_t bits;
                if (e == 0) bits = 0;
                else if (e == 0x7FFF) bits = 0x7FF0000000000000ull | (m ? 1 : 0);
                else {
                    int de = e - 16383 + 1023;
                    if (de >= 0x7FF) bits = 0x7FF0000000000000ull;
                    else if (de <= 0) bits = 0;
                    else bits = ((uint64_t)de << 52) | m;
                }
                bits |= (uint64_t)sign << 63;
                memcpy(&v, &bits, 8);
            } else {
                v = rt_arg_double(a);
            }
            snprintf(hf, sizeof hf, "%s%c", base, conv);
            if (width >= 0 && prec >= 0) n = snprintf(tmp, sizeof tmp, hf, width, prec, v);
            else if (width >= 0) n = snprintf(tmp, sizeof tmp, hf, width, v);
            else if (prec >= 0) n = snprintf(tmp, sizeof tmp, hf, prec, v);
            else n = snprintf(tmp, sizeof tmp, hf, v);
            put(&s, tmp, (size_t)(n < (int)sizeof tmp ? n : (int)sizeof tmp - 1));
            break;
        }
        case 'c': {
            char ch = (char)rt_arg_int(a);
            if (width > 1 && !strchr(flags, '-')) pad(&s, ' ', width - 1);
            put(&s, &ch, 1);
            if (width > 1 && strchr(flags, '-')) pad(&s, ' ', width - 1);
            break;
        }
        case 's': {
            uint64_t ptr = rt_arg_int(a);
            const char *str;
            char wbuf[2048];
            if (!ptr) str = "(null)";
            else if (len == 3) { utf32_to_utf8(PTR(ptr), prec, wbuf, sizeof wbuf); str = wbuf; }
            else str = PTR(ptr);
            size_t sl = strlen(str);
            if (prec >= 0 && (size_t)prec < sl) sl = (size_t)prec;
            if (width > (int)sl && !strchr(flags, '-')) pad(&s, ' ', width - (int)sl);
            put(&s, str, sl);
            if (width > (int)sl && strchr(flags, '-')) pad(&s, ' ', width - (int)sl);
            break;
        }
        case 'n': {
            uint64_t ptr = rt_arg_int(a);
            if (len == 4 || len == 3) *(int64_t *)PTR(ptr) = (int64_t)s.len;
            else *(int32_t *)PTR(ptr) = (int32_t)s.len;
            break;
        }
        default:
            put(&s, spec, (size_t)(p - spec + 1));
            break;
        }
    }
    if (cap) out[s.len < cap ? s.len : cap - 1] = 0;
    return (int)s.len;
}

/* ---------------------------------------------------------------- scanf */

int rt_vscan(const char *in, const char *fmt, RtArgs *a) {
    const char *s = in;
    int assigned = 0;
    for (const char *p = fmt; *p; p++) {
        if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*s)) s++; continue; }
        if (*p != '%') {
            if (*s != *p) return assigned ? assigned : (*s ? 0 : -1);
            s++;
            continue;
        }
        p++;
        if (*p == '%') { if (*s != '%') return assigned; s++; continue; }
        int suppress = 0, width = 0, len = 0;
        if (*p == '*') { suppress = 1; p++; }
        while (isdigit((unsigned char)*p)) width = width * 10 + (*p++ - '0');
        for (;;) {
            if (*p == 'h') { len = len == 1 ? 2 : 1; p++; }
            else if (*p == 'l') { len = len == 3 ? 4 : 3; p++; }
            else if (*p == 'L' || *p == 'q' || *p == 'j' || *p == 'z' || *p == 't') { len = 4; p++; }
            else break;
        }
        char conv = *p;
        if (conv != 'c' && conv != '[' && conv != 'n') while (isspace((unsigned char)*s)) s++;
        if (!*s && conv != 'n') return assigned ? assigned : -1;
        char field[512];
        int fw = width ? width : (int)sizeof field - 1;
        if (fw > (int)sizeof field - 1) fw = (int)sizeof field - 1;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': {
            int i = 0;
            while (s[i] && i < fw && !isspace((unsigned char)s[i])) { field[i] = s[i]; i++; }
            field[i] = 0;
            char *end;
            int base = conv == 'x' || conv == 'X' ? 16 : conv == 'o' ? 8 : conv == 'i' ? 0 : 10;
            long long v = (conv == 'd' || conv == 'i') ? strtoll(field, &end, base) : (long long)strtoull(field, &end, base);
            if (end == field) return assigned;
            s += end - field;
            if (!suppress) {
                void *dst = PTR(rt_arg_int(a));
                if (len == 4 || len == 3) *(int64_t *)dst = v;
                else if (len == 1) *(int16_t *)dst = (int16_t)v;
                else if (len == 2) *(int8_t *)dst = (int8_t)v;
                else *(int32_t *)dst = (int32_t)v;
                assigned++;
            }
            break;
        }
        case 'f': case 'e': case 'g': case 'E': case 'G': case 'a': {
            int i = 0;
            while (s[i] && i < fw && !isspace((unsigned char)s[i])) { field[i] = s[i]; i++; }
            field[i] = 0;
            char *end;
            double v = strtod(field, &end);
            if (end == field) return assigned;
            s += end - field;
            if (!suppress) {
                void *dst = PTR(rt_arg_int(a));
                if (len == 3) *(double *)dst = v;
                else if (len == 4) { rt_log("scanf: %%Lf not supported"); }
                else *(float *)dst = (float)v;
                assigned++;
            }
            break;
        }
        case 's': {
            char *dst = suppress ? NULL : PTR(rt_arg_int(a));
            int i = 0;
            while (s[i] && i < fw && !isspace((unsigned char)s[i])) { if (dst) dst[i] = s[i]; i++; }
            if (dst) { dst[i] = 0; assigned++; }
            s += i;
            break;
        }
        case 'c': {
            int n = width ? width : 1;
            char *dst = suppress ? NULL : PTR(rt_arg_int(a));
            for (int i = 0; i < n; i++) { if (!s[i]) return assigned; if (dst) dst[i] = s[i]; }
            s += n;
            if (dst) assigned++;
            break;
        }
        case '[': {
            p++;
            int neg = 0;
            if (*p == '^') { neg = 1; p++; }
            char set[256] = {0};
            if (*p == ']') { set[(unsigned char)']'] = 1; p++; }
            while (*p && *p != ']') {
                if (p[1] == '-' && p[2] && p[2] != ']') { for (int ch = (unsigned char)p[0]; ch <= (unsigned char)p[2]; ch++) set[ch] = 1; p += 3; }
                else set[(unsigned char)*p++] = 1;
            }
            char *dst = suppress ? NULL : PTR(rt_arg_int(a));
            int i = 0;
            while (s[i] && i < fw && (set[(unsigned char)s[i]] ^ neg)) { if (dst) dst[i] = s[i]; i++; }
            if (!i) return assigned;
            if (dst) { dst[i] = 0; assigned++; }
            s += i;
            break;
        }
        case 'n':
            if (!suppress) *(int32_t *)PTR(rt_arg_int(a)) = (int32_t)(s - in);
            break;
        default:
            rt_log("scanf: unsupported conversion %%%c", conv);
            return assigned;
        }
    }
    return assigned;
}

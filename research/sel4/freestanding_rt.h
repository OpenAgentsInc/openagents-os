/* Firm reason: 1 (freestanding ISO C11 memory ops, Coax trap handler, ARMv8 CNTPCT_EL0 timer & debug formatting for seL4 Microkit PDs; zero libc) */
#ifndef OA_SEL4_FREESTANDING_RT_H
#define OA_SEL4_FREESTANDING_RT_H

#include <stddef.h>
#include <stdint.h>
#include <microkit.h>

/* ISO C11 freestanding memory primitives required by LLVM lowering of large struct copies/zeroing. */
void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0; i < n; i++) {
        d[i] = (unsigned char)c;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

static void oa_dbg_u64(uint64_t v) {
    char buf[24];
    int n = 0;
    if (v == 0) {
        microkit_dbg_putc('0');
        return;
    }
    while (v > 0) {
        buf[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        microkit_dbg_putc(buf[--n]);
    }
}

static void oa_dbg_i64(int64_t v) {
    if (v < 0) {
        microkit_dbg_putc('-');
        oa_dbg_u64((uint64_t)(-(v + 1)) + 1u);
    } else {
        oa_dbg_u64((uint64_t)v);
    }
}

static void oa_dbg_hex64(uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    microkit_dbg_puts("0x");
    for (int i = 15; i >= 0; i--) {
        microkit_dbg_putc(hex[(v >> (i * 4)) & 0xFu]);
    }
}

static void oa_dbg_hex_bytes(const uint8_t *buf, size_t len) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        microkit_dbg_putc(hex[(buf[i] >> 4) & 0xFu]);
        microkit_dbg_putc(hex[buf[i] & 0xFu]);
    }
}

/* ARMv8 Generic Timer reads enabled in EL0 via CONFIG_EXPORT_PCNT_USER=1. */
static inline uint64_t oa_read_cntfrq(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static inline uint64_t oa_read_cntpct(void) {
    uint64_t v = 0;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

/* Freestanding Coax trap hook: prints exact Coax file/line/reason and halts PD cleanly. */
_Noreturn void coax_os_trap(const char *file, int32_t line, const char *what) {
    microkit_dbg_puts("COAX_TRAP ");
    if (file) microkit_dbg_puts(file);
    microkit_dbg_putc(':');
    oa_dbg_i64((int64_t)line);
    microkit_dbg_puts(": ");
    if (what) microkit_dbg_puts(what);
    microkit_dbg_puts("\n");
    /* Trigger deliberate unmapped-address fault so seL4 monitor traps the faulty PD cleanly. */
    volatile uint32_t *bad = (volatile uint32_t *)0;
    *bad = 0xDEAD0001u;
    for (;;) {
        __asm__ volatile("wfe");
    }
}

#endif /* OA_SEL4_FREESTANDING_RT_H */

/* Firm reason: 6 (minimal C11 stddef.h macro shim for including Coax --bpf C after Linux vmlinux.h without typedef collisions) */
#ifndef OA_VMLINUX_COMPAT_STDDEF_H
#define OA_VMLINUX_COMPAT_STDDEF_H

#ifndef NULL
#define NULL ((void *)0)
#endif

#ifndef offsetof
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif

#endif

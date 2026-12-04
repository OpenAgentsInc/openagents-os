/* Firm reason: 6 (minimal C11 stdbool.h macro shim for including Coax --bpf C after Linux vmlinux.h without typedef collisions) */
#ifndef OA_VMLINUX_COMPAT_STDBOOL_H
#define OA_VMLINUX_COMPAT_STDBOOL_H

#ifndef __bool_true_false_are_defined
#define true 1
#define false 0
#define __bool_true_false_are_defined 1
#endif

#endif

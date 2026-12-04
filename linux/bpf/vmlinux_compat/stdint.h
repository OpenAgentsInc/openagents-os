/* Firm reason: 6 (minimal C11 stdint.h limit/literal macro shim for including Coax --bpf C after Linux vmlinux.h without typedef collisions) */
#ifndef OA_VMLINUX_COMPAT_STDINT_H
#define OA_VMLINUX_COMPAT_STDINT_H

#ifndef INT8_MIN
#define INT8_MIN (-128)
#define INT8_MAX 127
#define UINT8_MAX 255U
#define INT16_MIN (-32768)
#define INT16_MAX 32767
#define UINT16_MAX 65535U
#define INT32_MIN (-2147483647 - 1)
#define INT32_MAX 2147483647
#define UINT32_MAX 4294967295U
#define INT64_MIN (-9223372036854775807LL - 1LL)
#define INT64_MAX 9223372036854775807LL
#define UINT64_MAX 18446744073709551615ULL
#endif

#ifndef INT64_C
#define INT64_C(c) c ## LL
#endif
#ifndef UINT64_C
#define UINT64_C(c) c ## ULL
#endif

#endif

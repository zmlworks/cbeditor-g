/* Workaround: the header emitted by `goose --header` (v2026.3-245) uses
   GS_ALIGN1 and gs_i32/gs_i64 from the runtime without defining them.
   These mirror src/runtime/runtime.h. */
#pragma once
#include <stdint.h>
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__TINYC__)
#define GS_ALIGN1 __attribute__((aligned(1)))
#else
#define GS_ALIGN1
#endif
typedef int32_t gs_i32 GS_ALIGN1;
typedef int64_t gs_i64 GS_ALIGN1;

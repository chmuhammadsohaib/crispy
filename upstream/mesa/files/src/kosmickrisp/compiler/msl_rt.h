/*
 * SPDX-License-Identifier: MIT
 */

#ifndef MSL_RT_H
#define MSL_RT_H

#include <stdbool.h>
#include <stdint.h>

/* Layout of kk_rt_call in msl_rt_preamble, for the driver */
#define MSL_RT_FRAME_SIZE        576u
#define MSL_RT_RECORD_FN_OFFSET  8u
/* Procedural hit groups: the any-hit shader's visible function slot */
#define MSL_RT_RECORD_AHIT_OFFSET 12u
#define MSL_RT_HANDLE_SIZE       32u

/* nir_to_msl names a ray tracing stage this; the driver replaces it with a
 * name unique to the shader, as all stages are linked into one pipeline. */
#define MSL_RT_ENTRY_PLACEHOLDER "kk_rt_entry"

/* any-hit outcomes in kk_rt_call::ahit_status */
#define MSL_RT_AHIT_ACCEPT    0u
#define MSL_RT_AHIT_IGNORE    1u
#define MSL_RT_AHIT_TERMINATE 2u

/* kk_rt_dispatch_args in msl_rt_dispatch_source */
struct msl_rt_dispatch_args {
   uint64_t root;
   uint64_t sampler_table;
   uint64_t vft;
   uint64_t hit_sbt;
   uint64_t miss_sbt;
   uint64_t callable_sbt;
   uint64_t hit_sbt_size;
   uint64_t raygen_record;
   uint64_t stack_base;
   uint32_t hit_stride;
   uint32_t miss_stride;
   uint32_t callable_stride;
   uint32_t stack_size;
   uint32_t launch_size[3];
   uint32_t launch_first; /* linear launch IDs [first, end); end 0: all */
   uint64_t indirect;
   uint64_t vft_id;
   uint32_t pipeline_ray_flags;
   uint32_t launch_end;
   uint64_t indirect2;
   uint64_t fn_valid; /* KK_RT_TRACE_TEST=4: struct msl_rt_fn_valid */
};

/* Followed by a byte per slot of the visible function table: 1 for a function */
struct msl_rt_fn_valid {
   uint32_t bad, last_bad, count, pad;
};

/* Watchdog words (KK_RT_WATCHDOG), counted from MSL_WD_BASE words into the
 * 64-bit atomics lock table buffer, whose address every root table has */
#define MSL_WD_LOOPS         0u  /* loops broken off after the limit */
#define MSL_WD_LOOP_SHADER   1u  /* the first one: shader ID (SPIR-V hash) */
#define MSL_WD_LOOP_INDEX    2u  /* the first one: loop index in the shader */
#define MSL_WD_LAST_SHADER   3u  /* the latest one's shader ID */
#define MSL_WD_A64           4u  /* 64-bit atomics given up after the limit */
#define MSL_WD_ISECT         6u  /* rays stopped after too many candidates */
#define MSL_WD_THREADS_IN    8u  /* raygen calls started */
#define MSL_WD_THREADS_OUT   9u  /* raygen calls returned */
#define MSL_WD_TRACE_IN      10u /* Metal intersect() calls started */
#define MSL_WD_TRACE_OUT     11u /* Metal intersect() calls returned */
#define MSL_WD_CALL_IN       12u /* closest-hit/miss calls started */
#define MSL_WD_CALL_OUT      13u /* closest-hit/miss calls returned */
#define MSL_WD_BAD_RAYS      14u /* rays KK_RT_RAY_SANITIZE turned into misses */
#define MSL_WD_WORD_COUNT    32u

/* The defines and helpers every ray tracing stage library and the dispatch
 * kernel's library start with (and, under KK_RT_WATCHDOG, other shaders with
 * loop guards or 64-bit atomics): watchdog_log2 is 0 without the watchdog,
 * else log2 of the loop limit. A ralloc'd string. */
char *msl_rt_prelude(void *mem_ctx, uint32_t root_locks_offset,
                     uint32_t wd_base, uint32_t watchdog_log2, bool sanitize,
                     uint32_t trace_test);

extern const char *msl_rt_preamble;
extern const char *msl_rt_preamble_legacy;
extern const char *msl_rt_dispatch_source;

#endif /* MSL_RT_H */

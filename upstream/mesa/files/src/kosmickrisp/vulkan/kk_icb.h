/*
 * SPDX-License-Identifier: MIT
 */
#ifndef KK_ICB_H
#define KK_ICB_H 1

#include "kosmickrisp/bridge/mtl_types.h"

#include "util/simple_mtx.h"
#include "util/u_dynarray.h"

#include <stdbool.h>
#include <stdint.h>

struct kk_device;
struct kk_cmd_buffer;

/* KK_ICB_DRAWS (off by default): vkCmdDraw*IndirectCount as GPU-built draws.
 * A rasterization-off vertex pass in the render pass writes the draws the
 * count buffer asks for into an indirect command buffer, then the ICB runs
 * with that count as its range: no Metal draw per possible draw, no compute
 * pass that splits the render pass. */

/* Commands one execution runs at most: executeCommandsInBuffer:withRange:
 * "The number of commands needs to be less than or equal to 0x4000
 * (16,384)." An ICB itself may be longer (Metal Feature Set Tables:
 * "Maximum indirect command buffer length: No limit"), so bigger calls run
 * in several executions. */
#define KK_ICB_EXECUTE_MAX 16384u

/* Slots in a pooled ICB; calls with more possible draws get one of their own,
 * also a multiple of this size. DOOM: The Dark Ages timed the GPU out within a
 * minute while its calls of about 6800 draws had ICBs sized to them, and ran
 * clean with every ICB 8192 slots; odd sizes never reproduced natively. */
#define KK_ICB_CHUNK_SLOTS 8192u
/* Slots one render pass may use (about 45 MB); later calls take the regular
 * path */
#define KK_ICB_PASS_SLOTS 65536u

/* Memory all ICBs of a device may take (KK_ICB_POOL_MB): chunks are kept
 * for reuse and stay resident, and every pending command buffer holds its
 * own, so a deep queue (DOOM: The Dark Ages had ~90 command buffers in
 * flight before its GPU timeouts) could otherwise grow them without bound.
 * Calls that would need a new chunk past it take the regular path. */
#define KK_ICB_POOL_MB 1024u

/* KK_ICB_DRAW_LIMIT (log2 of vertex invocations): the encode drops a
 * GPU-built draw whose vertex (index) count times instance count reaches
 * 2^limit, or whose first vertex + count or first instance + count wraps
 * past 2^32. A draw that big would run past Metal's GPU watchdog anyway
 * (seconds of vertex work) and take the device with it; dropping it keeps
 * a garbage or uninitialised argument record from hanging the GPU. 0 turns
 * the checks off; KK_EXACT=1 does too. */
#define KK_ICB_DRAW_LIMIT 32u

struct kk_icb_chunk {
   mtl_indirect_command_buffer *handle;
   uint64_t resource_id;
   uint32_t capacity;
   uint32_t used; /* slots written since it was last reset */
};

/* KK_ICB_DEBUG=1: one record per call in a ring the CPU reads when the
 * device is lost. The encode pass fills in what it found, a marker draw after
 * the execution (behind a vertex barrier) sets done: a call encoded but not
 * done is one whose vertex work never finished. KK_ICB_DEBUG=2 also marks
 * each render pass with such calls complete, from a write after the pass
 * ends (behind its full barrier): a call done but its pass not is one whose
 * fragment work, or the pass's later work, never finished. */
#define KK_ICB_DEBUG_RECORDS 16384u

struct kk_icb_record {
   uint32_t seq;            /* call number, from 1 */
   uint32_t max_draws;
   uint32_t location, capacity;
   uint64_t args, count;    /* the app's addresses */
   uint32_t index_count;    /* indices in the bound range, 0 if not indexed */
   uint32_t encoded;        /* GPU: the encode pass ran */
   uint32_t draws;          /* GPU: the count it used */
   uint32_t done;           /* GPU: the marker after the execution ran */
   uint32_t max_indices;    /* GPU: the largest index (vertex) count */
   uint32_t max_instances;  /* GPU: the largest instance count */
   uint32_t max_first;      /* GPU: the largest first index (vertex) */
   uint32_t pass_first;     /* KK_ICB_DEBUG=2: the pass's first call */
   uint32_t pass_done;      /* GPU, in the pass's first call's record */
   uint32_t tag;            /* the recording it belongs to (sd_ranges.icb_tag) */
};

struct kk_icb_device {
   /* KK_ICB_DRAWS and the app can make indirect-count draws: render
    * pipelines support ICBs only then, as that costs Metal cache hits */
   bool enabled;
   uint32_t chunk_slots; /* KK_ICB_CHUNK_SLOTS, read once */
   bool prepass;         /* KK_ICB_PREPASS (diagnostic) */
   bool no_reuse;        /* KK_ICB_NO_REUSE (diagnostic) */
   bool ray_tracing;     /* ICBs support ray tracing (rayQuery is enabled) */
   uint32_t draw_limit;  /* KK_ICB_DRAW_LIMIT, 0 when off */
   uint64_t pool_cap;    /* KK_ICB_POOL_MB, in bytes */
   uint64_t pool_bytes;  /* every chunk's memory, pooled or held (lock) */
   uint64_t pool_peak;
   uint32_t pool_chunks;
   bool pool_full_reported;
   mtl_render_pipeline_state *encode_pipeline;
   mtl_compute_pipeline_state *encode_cs_pipeline; /* KK_ICB_PREPASS */
   /* KK_INPASS_PREDICATE (built with ICB draws on or off): kk_predicate_vs */
   mtl_render_pipeline_state *predicate_pipeline;
   simple_mtx_t lock;
   struct util_dynarray free_chunks; /* struct kk_icb_chunk */
   struct kk_bo *debug_bo;          /* KK_ICB_DEBUG records */
   uint32_t debug_seq;
   uint32_t debug_tags;             /* recordings that made records */
   uint32_t debug_level;            /* KK_ICB_DEBUG */
};

/* Per command buffer: the chunks its draws use, until it's reset. Within a
 * render pass every call gets slots of its own: Metal doesn't say which stage
 * reads an executing ICB's commands, so no in-pass barrier can protect a slot
 * being rewritten. Passes end with a full barrier (end_encoder), so the next
 * pass starts over in the same chunks; the encode pass writes or resets every
 * slot a call's execution covers, so a later pass never runs an earlier one's
 * draws. Chunks are also new or reset when a command buffer gets them. */
struct kk_icb_cmd {
   struct util_dynarray chunks; /* struct kk_icb_chunk */
   uint32_t chunk;              /* the chunk the next call starts looking in */
   uint32_t next_slot;          /* its first free slot */
   uint32_t pass_slots;         /* slots this render pass has used */
   uint32_t pass_debug_first;   /* KK_ICB_DEBUG=2: the pass's first call */
};

/* Parameters of kk_icb_encode, uploaded per call (matches the MSL struct) */
struct kk_icb_encode_params {
   uint64_t icb;          /* address of icb_id below, as an ICBContainer */
   uint64_t args;         /* the app's draw arguments */
   uint64_t count;        /* the app's count */
   uint64_t cond;         /* conditional rendering value, 0 for none */
   uint64_t index_buffer; /* 0 for non-indexed draws */
   uint32_t stride;
   uint32_t max_draws;
   uint32_t location;
   uint32_t mode;         /* 0 draws, 1 16-bit indexed, 2 32-bit indexed */
   uint32_t prim;         /* MTLPrimitiveType */
   uint32_t cond_inverted;
   uint32_t index_count;  /* indices in the bound range; draws are clamped to it */
   uint32_t limit;        /* KK_ICB_DRAW_LIMIT, 0 for no checks */
   uint64_t icb_id;       /* the ICB's gpuResourceID */
   uint64_t debug;        /* KK_ICB_DEBUG: this call's struct kk_icb_record */
};

/* Parameters of kk_predicate_vs (KK_INPASS_PREDICATE), uploaded per call
 * (matches the MSL struct). One vertex per possible draw copies its
 * arguments, or zeros when it is past the count or the condition fails, as
 * the libkk_predicate_* kernels do. */
struct kk_predicate_params {
   uint64_t out;   /* patched VkDraw[Indexed]IndirectCommand records */
   uint64_t in;    /* the draws' arguments */
   uint64_t count; /* the app's count, 0 for none */
   uint64_t cond;  /* conditional rendering value, 0 for none */
   uint64_t stats; /* KK_GPU_TIMELINE's real draw counts, 0 for none */
   uint32_t in_stride_el, out_stride_el;
   uint32_t max_draws;
   uint32_t cond_inverted;
};

void kk_icb_device_init(struct kk_device *dev);
void kk_icb_device_finish(struct kk_device *dev);

/* `count` slots no other call in this render pass uses: the ICB and the
 * first slot. False when the pass is over its budget or out of memory. */
bool kk_icb_reserve(struct kk_cmd_buffer *cmd, uint32_t count,
                    struct kk_icb_chunk *chunk, uint32_t *location);

/* A new render pass may reuse every slot, unless `keep_slots`
 * (KK_ICB_NO_REUSE): then only the pass's budget starts over */
static inline void
kk_icb_cmd_new_pass(struct kk_icb_cmd *icb, bool keep_slots)
{
   if (!keep_slots) {
      icb->chunk = 0u;
      icb->next_slot = 0u;
   }
   icb->pass_slots = 0u;
   icb->pass_debug_first = 0u;
}

/* KK_ICB_DEBUG: a record for a call, or 0 when off; `seq` is its call
 * number */
uint64_t kk_icb_debug_record(struct kk_cmd_buffer *cmd, uint32_t max_draws,
                             uint32_t location, uint32_t capacity,
                             uint64_t args, uint64_t count,
                             uint32_t index_count, uint32_t *seq);

/* KK_ICB_DEBUG=2: call `seq` ran in the current render pass, which must be
 * active; the pass's first call queues the write that marks it complete */
void kk_icb_debug_pass(struct kk_cmd_buffer *cmd, uint32_t seq);

/* KK_ICB_DEBUG: prints the calls that were encoded but never finished */
void kk_icb_debug_report(struct kk_device *dev);

/* KK_ICB_DEBUG: the calls of the recording `tag` (sd_ranges.icb_tag, made
 * `records` records), when the GPU failed its command buffer */
void kk_icb_debug_report_cmd(struct kk_device *dev, uint32_t tag,
                             uint32_t records);

/* Back to the device's pool (the command buffer is no longer pending) */
void kk_icb_cmd_release(struct kk_device *dev, struct kk_icb_cmd *icb);

#endif

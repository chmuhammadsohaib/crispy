/*
 * SPDX-License-Identifier: MIT
 */
#include "kk_icb.h"

#include "kk_cmd_buffer.h"
#include "kk_device.h"
#include "kk_physical_device.h"

#include "kosmickrisp/bridge/mtl_bridge.h"

#include "util/u_atomic.h"
#include "util/u_debug.h"

#include <assert.h>
#include <inttypes.h>
#include <stddef.h>

/* struct kk_icb_encode_params, field for field */
static_assert(sizeof(struct kk_icb_encode_params) == 88u &&
                 offsetof(struct kk_icb_encode_params, icb_id) == 72u &&
                 offsetof(struct kk_icb_encode_params, debug) == 80u,
              "kk_icb_encode_params must match the MSL struct Encode");

/* One vertex per possible draw: each one below the app's count (clamped, or 0
 * when conditional rendering skips the call) writes its draw, every other one
 * resets its slot, so the whole call's range can run from the CPU without a
 * GPU-written range and a slot left from earlier use never runs. Nothing is
 * written to the parameters: they are bound as constant (read-only) memory.
 * Indexed draws are clamped to the bound index range. With a limit
 * (KK_ICB_DRAW_LIMIT), draws of 2^limit or more vertex invocations and draws
 * whose first vertex or first instance plus count wraps are dropped: their
 * slots stay reset. */
static const char kk_icb_encode_msl[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct ICBContainer { command_buffer cmds; };\n"
   "struct Encode {\n"
   "   ulong icb, args, count, cond, index_buffer;\n"
   "   uint stride, max_draws, location, mode, prim, cond_inverted, index_count, limit;\n"
   "   ulong icb_id;\n"
   "   ulong debug;\n"
   "};\n"
   /* struct kk_icb_record's GPU-written words */
   "struct Record { uint seq, max_draws, location, capacity; ulong args, count;\n"
   "   uint index_count; atomic_uint encoded, draws, done, max_indices, max_instances, max_first; };\n"
   "static void encode(uint vid, constant Encode &p)\n"
   "{\n"
   "   device Record *rec = (device Record *)p.debug;\n"
   "   if (p.mode == 3u) {\n"
   "      if (vid == 0u && p.debug != 0ul)\n"
   "         atomic_store_explicit(&rec->done, 1u, memory_order_relaxed);\n"
   "      return;\n"
   "   }\n"
   "   uint n = min(*(device const uint *)p.count, p.max_draws);\n"
   "   if (p.cond != 0ul && ((*(device const uint *)p.cond != 0u) == (p.cond_inverted != 0u)))\n"
   "      n = 0u;\n"
   "   if (vid == 0u && p.debug != 0ul) {\n"
   "      atomic_store_explicit(&rec->draws, n, memory_order_relaxed);\n"
   "      atomic_store_explicit(&rec->encoded, 1u, memory_order_relaxed);\n"
   "   }\n"
   "   render_command c(((device ICBContainer *)p.icb)->cmds, p.location + vid);\n"
   /* Reset before encoding, every time: the slot may hold another kind of
    * draw from an earlier pass, and "you need to reset a command before
    * encoding a new command" (MTLIndirectRenderCommand). Slots without a
    * draw stay reset. */
   "   c.reset();\n"
   "   if (vid >= n)\n"
   "      return;\n"
   "   device const uint *a = (device const uint *)(p.args + ulong(vid) * p.stride);\n"
   "   if (p.debug != 0ul) {\n"
   "      atomic_fetch_max_explicit(&rec->max_indices, a[0], memory_order_relaxed);\n"
   "      atomic_fetch_max_explicit(&rec->max_instances, a[1], memory_order_relaxed);\n"
   "      atomic_fetch_max_explicit(&rec->max_first, a[2], memory_order_relaxed);\n"
   "   }\n"
   "   if (a[0] == 0u || a[1] == 0u)\n"
   "      return;\n"
   "   primitive_type prim = primitive_type(p.prim);\n"
   "   if (p.mode == 0u) {\n"
   "      if (p.limit != 0u && (((ulong(a[0]) * ulong(a[1])) >> p.limit) != 0ul ||\n"
   "                            a[0] > ~a[2] || a[1] > ~a[3]))\n"
   "         return;\n"
   "      c.draw_primitives(prim, a[2], a[0], a[1], a[3]);\n"
   "      return;\n"
   "   }\n"
   "   if (a[2] >= p.index_count)\n"
   "      return;\n"
   "   uint indices = min(a[0], p.index_count - a[2]);\n"
   "   if (p.limit != 0u && (((ulong(indices) * ulong(a[1])) >> p.limit) != 0ul ||\n"
   "                         a[1] > ~a[4]))\n"
   "      return;\n"
   "   if (p.mode == 1u)\n"
   "      c.draw_indexed_primitives(prim, indices, (device const ushort *)p.index_buffer + a[2], a[1], a[3], a[4]);\n"
   "   else\n"
   "      c.draw_indexed_primitives(prim, indices, (device const uint *)p.index_buffer + a[2], a[1], a[3], a[4]);\n"
   "}\n"
   /* In the render pass that runs the draws */
   "vertex void kk_icb_encode(uint vid [[vertex_id]], constant Encode &p [[buffer(0)]])\n"
   "{\n"
   "   encode(vid, p);\n"
   "}\n"
   /* KK_ICB_PREPASS: in a compute pass before it */
   "kernel void kk_icb_encode_cs(uint vid [[thread_position_in_grid]], constant Encode &p [[buffer(0)]])\n"
   "{\n"
   "   if (vid < p.max_draws)\n"
   "      encode(vid, p);\n"
   "}\n";

/* KK_INPASS_PREDICATE: kk_predicate_draws' patching as a rasterization-off
 * vertex pass in the render pass. Vertex 0 also adds the call to
 * KK_GPU_TIMELINE's real draw counts, as libkk_count_draws does. */
static const char kk_predicate_msl[] =
   "#include <metal_stdlib>\n"
   "using namespace metal;\n"
   "struct Predicate {\n"
   "   ulong out, in, count, cond, stats;\n"
   "   uint in_stride_el, out_stride_el, max_draws, cond_inverted;\n"
   "};\n"
   "vertex void kk_predicate_vs(uint vid [[vertex_id]], constant Predicate &p [[buffer(0)]])\n"
   "{\n"
   "   if (vid >= p.max_draws)\n"
   "      return;\n"
   "   if (vid == 0u && p.stats != 0ul && p.count != 0ul) {\n"
   "      device atomic_uint *s = (device atomic_uint *)p.stats;\n"
   "      uint n = min(*(device const uint *)p.count, p.max_draws);\n"
   "      atomic_fetch_add_explicit(&s[0], n, memory_order_relaxed);\n"
   "      atomic_fetch_max_explicit(&s[1], n, memory_order_relaxed);\n"
   "      atomic_fetch_add_explicit(&s[2], 1u, memory_order_relaxed);\n"
   "   }\n"
   "   bool enabled = p.count == 0ul || *(device const uint *)p.count > vid;\n"
   "   if (p.cond != 0ul)\n"
   "      enabled = enabled && ((*(device const uint *)p.cond != 0u) != (p.cond_inverted != 0u));\n"
   "   device uint *o = (device uint *)p.out + ulong(vid) * p.out_stride_el;\n"
   "   device const uint *i = (device const uint *)p.in + ulong(vid) * p.in_stride_el;\n"
   "   for (uint k = 0u; k < p.out_stride_el; k++)\n"
   "      o[k] = enabled ? i[k] : 0u;\n"
   "}\n";

static void
kk_predicate_device_init(struct kk_device *dev)
{
   struct kk_physical_device *pdev = kk_device_physical(dev);

   mtl_library *lib = mtl_new_library(
      dev->mtl_compiler_handle, kk_predicate_msl, pdev->info.msl_version,
      MTL_MATH_MODE_FAST, MTL_MATH_FLOATING_POINT_FUNCTIONS_FAST);
   if (!lib)
      return;
   mtl_function_descriptor *fn =
      mtl_new_library_function_descriptor(lib, "kk_predicate_vs");
   mtl_render_pipeline_descriptor *desc = mtl_new_render_pipeline_descriptor();
   mtl_render_pipeline_descriptor_set_vertex_shader(desc, fn);
   mtl_render_pipeline_descriptor_set_rasterization_enabled(desc, false);
   dev->icb.predicate_pipeline =
      mtl_new_render_pipeline(dev->mtl_compiler_handle, desc);
   mtl_release(desc);
   mtl_release(fn);
   mtl_release(lib);
}

void
kk_icb_device_init(struct kk_device *dev)
{
   struct kk_physical_device *pdev = kk_device_physical(dev);

   simple_mtx_init(&dev->icb.lock, mtx_plain);
   util_dynarray_init(&dev->icb.free_chunks, NULL);
   dev->icb.enabled = pdev->settings.icb_draws &&
                      (dev->vk.enabled_features.drawIndirectCount ||
                       dev->vk.enabled_extensions.KHR_draw_indirect_count);
   /* KK_ICB_CHUNK_SLOTS (testing) overrides the size; at least one slot */
   dev->icb.chunk_slots = MAX2(
      (uint32_t)debug_get_num_option("KK_ICB_CHUNK_SLOTS", KK_ICB_CHUNK_SLOTS), 1u);
   if (pdev->settings.inpass_predicate)
      kk_predicate_device_init(dev);
   if (!dev->icb.enabled)
      return;

   /* Diagnostics for the GPU-built draw timeouts: the encode in a compute
    * pass before the render pass (the order Metal documents, at the cost of
    * splitting the pass), or no slot written twice in a command buffer (so a
    * command read before its encoding lands is a reset one, never another
    * call's draw) */
   /* The ICB's draws run the app's pipelines: with ray queries enabled, any
    * vertex or fragment shader may use them */
   dev->icb.ray_tracing = dev->vk.enabled_features.rayQuery;

   /* Draw validation (kk_icb.h): off for exact output, at most 63 */
   dev->icb.draw_limit =
      pdev->settings.exact_output
         ? 0u
         : MIN2((uint32_t)debug_get_num_option("KK_ICB_DRAW_LIMIT",
                                                KK_ICB_DRAW_LIMIT),
                63u);
   dev->icb.pool_cap =
      (uint64_t)MAX2(debug_get_num_option("KK_ICB_POOL_MB", KK_ICB_POOL_MB), 1)
      << 20;

   dev->icb.prepass = debug_get_bool_option("KK_ICB_PREPASS", false);
   dev->icb.no_reuse = debug_get_bool_option("KK_ICB_NO_REUSE", false);

   dev->icb.debug_level = kk_debug_level_option("KK_ICB_DEBUG");
   if (dev->icb.debug_level) {
      const size_t size = KK_ICB_DEBUG_RECORDS * sizeof(struct kk_icb_record);
      if (kk_alloc_bo(dev, &dev->vk.base, size, 0, &dev->icb.debug_bo) ==
          VK_SUCCESS)
         memset(dev->icb.debug_bo->cpu, 0, size);
   }

   mtl_library *lib = mtl_new_library(
      dev->mtl_compiler_handle, kk_icb_encode_msl, pdev->info.msl_version,
      MTL_MATH_MODE_FAST, MTL_MATH_FLOATING_POINT_FUNCTIONS_FAST);
   if (!lib)
      return;
   mtl_function_descriptor *fn =
      mtl_new_library_function_descriptor(lib, "kk_icb_encode");
   mtl_render_pipeline_descriptor *desc = mtl_new_render_pipeline_descriptor();
   mtl_render_pipeline_descriptor_set_vertex_shader(desc, fn);
   mtl_render_pipeline_descriptor_set_rasterization_enabled(desc, false);
   dev->icb.encode_pipeline =
      mtl_new_render_pipeline(dev->mtl_compiler_handle, desc);
   mtl_release(desc);
   mtl_release(fn);
   if (dev->icb.prepass) {
      fn = mtl_new_library_function_descriptor(lib, "kk_icb_encode_cs");
      dev->icb.encode_cs_pipeline =
         mtl_new_compute_pipeline_state(dev->mtl_compiler_handle, fn, 64u);
      mtl_release(fn);
      dev->icb.prepass = dev->icb.encode_cs_pipeline != NULL;
   }
   mtl_release(lib);
}

void
kk_icb_device_finish(struct kk_device *dev)
{
   util_dynarray_foreach(&dev->icb.free_chunks, struct kk_icb_chunk, c) {
      kk_device_remove_allocation_from_residency_set(dev, c->handle);
      mtl_release(c->handle);
   }
   util_dynarray_fini(&dev->icb.free_chunks);
   if (dev->icb.encode_pipeline)
      mtl_release(dev->icb.encode_pipeline);
   if (dev->icb.encode_cs_pipeline)
      mtl_release(dev->icb.encode_cs_pipeline);
   if (dev->icb.predicate_pipeline)
      mtl_release(dev->icb.predicate_pipeline);
   if (dev->icb.debug_bo) {
      kk_icb_debug_report(dev);
      kk_destroy_bo(dev, dev->icb.debug_bo);
   }
   if (dev->icb.pool_peak && debug_get_bool_option("KK_ICB_LOG", false))
      fprintf(stderr, "[kk] icb: %u chunks of %u slots, peak %.1f MiB of the "
              "%.0f MiB budget (KK_ICB_POOL_MB)\n", dev->icb.pool_chunks,
              dev->icb.chunk_slots,
              dev->icb.pool_peak / 1048576.0, dev->icb.pool_cap / 1048576.0);
   simple_mtx_destroy(&dev->icb.lock);
}

/* A free chunk with at least `slots`, or a new one */
static bool
kk_icb_get_chunk(struct kk_device *dev, uint32_t slots,
                 struct kk_icb_chunk *out)
{
   simple_mtx_lock(&dev->icb.lock);
   unsigned n = util_dynarray_num_elements(&dev->icb.free_chunks,
                                           struct kk_icb_chunk);
   struct kk_icb_chunk *chunks = dev->icb.free_chunks.data;
   /* Best fit: a big chunk stays for the big calls */
   unsigned best = n;
   for (unsigned i = 0; i < n; i++) {
      if (chunks[i].capacity >= slots &&
          (best == n || chunks[i].capacity < chunks[best].capacity))
         best = i;
   }
   if (best < n) {
      *out = chunks[best];
      chunks[best] = chunks[n - 1];
      dev->icb.free_chunks.size -= sizeof(struct kk_icb_chunk);
      simple_mtx_unlock(&dev->icb.lock);
      return true;
   }
   uint32_t unit = dev->icb.chunk_slots;
   uint32_t capacity = MAX2(DIV_ROUND_UP(slots, unit), 1u) * unit;
   /* Over the memory budget (kk_icb.h): the call takes the regular path.
    * The size of a new chunk is estimated from the first one's. */
   if (dev->icb.pool_chunks && dev->icb.pool_bytes) {
      const uint64_t estimate = dev->icb.pool_bytes / dev->icb.pool_chunks /
                                   dev->icb.chunk_slots * capacity;
      if (dev->icb.pool_bytes + estimate > dev->icb.pool_cap) {
         const bool report = !dev->icb.pool_full_reported;
         dev->icb.pool_full_reported = true;
         simple_mtx_unlock(&dev->icb.lock);
         if (report)
            fprintf(stderr, "[kk] icb: indirect command buffers reached the "
                    "%.0f MiB budget (KK_ICB_POOL_MB); further calls take "
                    "the regular path until chunks free up\n",
                    dev->icb.pool_cap / 1048576.0);
         kk_draw_stat(KK_DRAW_STAT_ICB_POOL_BUDGET, 1u);
         return false;
      }
   }
   simple_mtx_unlock(&dev->icb.lock);

   out->handle = mtl_new_indirect_command_buffer(
      dev->mtl_handle, capacity, dev->icb.ray_tracing, &out->resource_id);
   if (!out->handle)
      return false;
   out->capacity = capacity;
   out->used = 0u;
   kk_device_add_allocation_to_residency_set(dev, out->handle);

   /* Counted in units of chunk_slots so the estimate above stays per unit */
   const uint64_t size = mtl_indirect_command_buffer_size(out->handle);
   simple_mtx_lock(&dev->icb.lock);
   dev->icb.pool_bytes += size;
   dev->icb.pool_chunks += capacity / unit;
   dev->icb.pool_peak = MAX2(dev->icb.pool_peak, dev->icb.pool_bytes);
   simple_mtx_unlock(&dev->icb.lock);
   return true;
}

bool
kk_icb_reserve(struct kk_cmd_buffer *cmd, uint32_t count,
               struct kk_icb_chunk *chunk, uint32_t *location)
{
   struct kk_icb_cmd *icb = &cmd->icb;
   if (count > KK_ICB_PASS_SLOTS - icb->pass_slots) {
      kk_draw_stat(KK_DRAW_STAT_ICB_PASS_BUDGET, 1u);
      return false;
   }

   unsigned n = util_dynarray_num_elements(&icb->chunks, struct kk_icb_chunk);
   for (; icb->chunk < n; icb->chunk++, icb->next_slot = 0u) {
      struct kk_icb_chunk *c =
         util_dynarray_element(&icb->chunks, struct kk_icb_chunk, icb->chunk);
      if (c->capacity - icb->next_slot >= count) {
         *chunk = *c;
         break;
      }
   }
   if (icb->chunk == n) {
      if (!kk_icb_get_chunk(kk_cmd_buffer_device(cmd), count, chunk))
         return false;
      util_dynarray_append(&icb->chunks, *chunk);
   }

   *location = icb->next_slot;
   icb->next_slot += count;
   icb->pass_slots += count;
   struct kk_icb_chunk *c =
      util_dynarray_element(&icb->chunks, struct kk_icb_chunk, icb->chunk);
   c->used = MAX2(c->used, icb->next_slot);
   return true;
}

void
kk_icb_cmd_release(struct kk_device *dev, struct kk_icb_cmd *icb)
{
   if (!util_dynarray_num_elements(&icb->chunks, struct kk_icb_chunk))
      return;
   util_dynarray_foreach(&icb->chunks, struct kk_icb_chunk, c) {
      if (c->used)
         mtl_indirect_command_buffer_reset(c->handle, 0u, c->used);
      c->used = 0u;
   }
   simple_mtx_lock(&dev->icb.lock);
   util_dynarray_append_dynarray(&dev->icb.free_chunks, &icb->chunks);
   simple_mtx_unlock(&dev->icb.lock);
   util_dynarray_clear(&icb->chunks);
   kk_icb_cmd_new_pass(icb, false);
}

uint64_t
kk_icb_debug_record(struct kk_cmd_buffer *cmd, uint32_t max_draws,
                    uint32_t location, uint32_t capacity, uint64_t args,
                    uint64_t count, uint32_t index_count, uint32_t *seq_out)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   if (!dev->icb.debug_bo)
      return 0u;
   uint32_t seq = p_atomic_inc_return(&dev->icb.debug_seq);
   uint32_t i = (seq - 1u) % KK_ICB_DEBUG_RECORDS;
   struct kk_icb_record *r = (struct kk_icb_record *)dev->icb.debug_bo->cpu + i;
   if (!cmd->sd_ranges.icb_tag)
      cmd->sd_ranges.icb_tag = p_atomic_inc_return(&dev->icb.debug_tags);
   /* seq last (release), so a reader that sees it sees the rest; a reader
    * that sees it change knows the slot was reused under it */
   __atomic_store_n(&r->seq, 0u, __ATOMIC_RELAXED);
   *r = (struct kk_icb_record){
      .max_draws = max_draws,
      .location = location,
      .capacity = capacity,
      .args = args,
      .count = count,
      .index_count = index_count,
      .tag = cmd->sd_ranges.icb_tag,
   };
   __atomic_store_n(&r->seq, seq, __ATOMIC_RELEASE);
   /* KK_SYNC_DEBUG reports the calls of a command buffer it fails */
   if (!cmd->sd_ranges.icb_first)
      cmd->sd_ranges.icb_first = seq;
   cmd->sd_ranges.icb_last = seq;
   cmd->sd_ranges.icb_records++;
   *seq_out = seq;
   return dev->icb.debug_bo->gpu + i * sizeof(*r);
}

void
kk_icb_debug_pass(struct kk_cmd_buffer *cmd, uint32_t seq)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   if (dev->icb.debug_level < 2u || !dev->icb.debug_bo)
      return;
   assert(cmd->metal.render);
   if (!cmd->icb.pass_debug_first) {
      /* Deferred to after the render encoder ends (kk_cmd_write) */
      cmd->icb.pass_debug_first = seq;
      uint32_t i = (seq - 1u) % KK_ICB_DEBUG_RECORDS;
      kk_cmd_write(cmd, (struct libkk_imm_write){
                           dev->icb.debug_bo->gpu + i * sizeof(struct kk_icb_record) +
                              offsetof(struct kk_icb_record, pass_done),
                           1u});
   }
   struct kk_icb_record *r = (struct kk_icb_record *)dev->icb.debug_bo->cpu +
                             (seq - 1u) % KK_ICB_DEBUG_RECORDS;
   if (r->seq == seq)
      r->pass_first = cmd->icb.pass_debug_first;
}

void
kk_icb_debug_report(struct kk_device *dev)
{
   if (!dev->icb.debug_bo)
      return;
   const struct kk_icb_record *r = dev->icb.debug_bo->cpu;
   uint32_t last = p_atomic_read(&dev->icb.debug_seq), shown = 0u, pending = 0u;
   uint32_t first = last > KK_ICB_DEBUG_RECORDS ? last - KK_ICB_DEBUG_RECORDS + 1u : 1u;
   uint32_t pass_pending = 0u, pass_complete = 0u, reused = 0u;
   for (uint32_t seq = first; seq <= last; seq++) {
      const struct kk_icb_record *e = &r[(seq - 1u) % KK_ICB_DEBUG_RECORDS];
      if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != seq) {
         reused++;
         continue;
      }
      if (e->done) {
         /* KK_ICB_DEBUG=2: the pass's complete mark is in its first call's
          * record, unless the ring has reused that */
         if (dev->icb.debug_level < 2u || !e->pass_first)
            continue;
         const struct kk_icb_record *p =
            &r[(e->pass_first - 1u) % KK_ICB_DEBUG_RECORDS];
         if (p->seq != e->pass_first)
            continue;
         if (p->pass_done) {
            pass_complete++;
            continue;
         }
         if (pass_pending++ < 32u)
            fprintf(stderr,
                    "[kk] icb debug: call %u vertex done, pass not done (pass from "
                    "call %u): %u of %u draws, slots %u+ of %u\n",
                    seq, e->pass_first, e->draws, e->max_draws, e->location,
                    e->capacity);
         continue;
      }
      if (!e->encoded) {
         pending++;
         continue;
      }
      if (shown++ < 32u)
         fprintf(stderr,
                 "[kk] icb debug: call %u encoded, not done: %u of %u draws, "
                 "slots %u+ of %u, largest index count %u, instances %u, "
                 "first index %u (bound range %u indices), args 0x%" PRIx64
                 ", count 0x%" PRIx64 "\n",
                 seq, e->draws, e->max_draws, e->location, e->capacity,
                 e->max_indices, e->max_instances, e->max_first,
                 e->index_count, e->args, e->count);
   }
   fprintf(stderr, "[kk] icb debug: %u calls recorded, %u encoded but not done, "
           "%u not seen encoded (not reached, or written by a failed command "
           "buffer and never made visible), %u records being rewritten\n",
           last, shown, pending, reused);
   if (dev->icb.debug_level >= 2u)
      fprintf(stderr, "[kk] icb debug: %u calls vertex done in a pass not done, "
              "%u in a complete pass\n", pass_pending, pass_complete);
}

void
kk_icb_debug_report_cmd(struct kk_device *dev, uint32_t tag, uint32_t records)
{
   if (!dev->icb.debug_bo || !tag)
      return;
   const struct kk_icb_record *r = dev->icb.debug_bo->cpu;
   const uint32_t last = p_atomic_read(&dev->icb.debug_seq);
   const uint32_t first =
      last > KK_ICB_DEBUG_RECORDS ? last - KK_ICB_DEBUG_RECORDS + 1u : 1u;
   /* Its calls in recording order: D vertex done (P: and its pass, at
    * KK_ICB_DEBUG=2), E encoded only, N not seen encoded */
   char states[129];
   uint32_t found = 0u, done = 0u, encoded = 0u, unseen = 0u, n = 0u;
   uint32_t first_seq = 0u, last_done = 0u, first_unseen = 0u;
   for (uint32_t seq = first; seq <= last; seq++) {
      const struct kk_icb_record *e = &r[(seq - 1u) % KK_ICB_DEBUG_RECORDS];
      if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != seq || e->tag != tag)
         continue;
      const uint32_t is_done = p_atomic_read(&e->done);
      const uint32_t is_encoded = p_atomic_read(&e->encoded);
      char c = 'N';
      if (is_done) {
         c = 'D';
         done++;
         last_done = seq;
         if (dev->icb.debug_level >= 2u && e->pass_first) {
            const struct kk_icb_record *p =
               &r[(e->pass_first - 1u) % KK_ICB_DEBUG_RECORDS];
            if (p->seq == e->pass_first && p_atomic_read(&p->pass_done))
               c = 'P';
         }
      } else if (is_encoded) {
         c = 'E';
         encoded++;
      } else {
         unseen++;
         if (!first_unseen)
            first_unseen = seq;
      }
      if (!found++)
         first_seq = seq;
      if (n < sizeof(states) - 1u)
         states[n++] = c;
   }
   states[n] = 0;
   fprintf(stderr,
           "[kk] icb debug: failed command buffer's calls (tag %u): %u of %u "
           "records found (the rest rewritten by later calls), %u vertex done, "
           "%u encoded but not done, %u not seen encoded; first call %u, last "
           "done %u, first not seen %u; in order: %s%s\n",
           tag, found, records, done, encoded, unseen, first_seq, last_done,
           first_unseen, states, found > n ? "..." : "");
   fprintf(stderr,
           "[kk] icb debug: (D done, P done and pass complete, E encoded, N "
           "not seen; writes of a failed command buffer may never become "
           "visible, so N and E are upper bounds on what did not run)\n");
}

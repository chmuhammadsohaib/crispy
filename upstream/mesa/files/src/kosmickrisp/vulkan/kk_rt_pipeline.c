/*
 * SPDX-License-Identifier: MIT
 */

#include "kk_bo.h"
#include "kk_cmd_buffer.h"
#include "kk_device.h"
#include "kk_rt_stats.h"
#include "kk_entrypoints.h"
#include "kk_physical_device.h"
#include "kk_shader.h"

#include "kosmickrisp/bridge/mtl_bridge.h"
#include "kosmickrisp/compiler/msl_rt.h"

#include "util/hash_table.h"
#include "util/ralloc.h"
#include "util/set.h"
#include "util/os_misc.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "util/u_dynarray.h"
#include "vk_common_entrypoints.h"
#include "vk_pipeline.h"

/* Ray tracing pipelines run on Metal's hardware traversal:
 *
 * - Raygen, miss, closest-hit and callable shaders are Metal visible functions
 *   (kk_shader.c, msl_rt.c), any-hit and intersection shaders intersection
 *   functions. One Metal compute pipeline per VkPipeline links them all, with
 *   kk_rt_dispatch as the kernel, and a visible function table holding them.
 * - Each visible function has a device-wide slot, its index in every table
 *   (0 means no shader), and pipeline-independent binary functions have the
 *   same function handle ID in every Metal pipeline. A group handle therefore
 *   depends only on the group's shaders, so a pipeline library and the
 *   pipelines linking it (VK_KHR_pipeline_library) give the same handles.
 * - The hit shader binding table is Metal's intersection function buffer: a
 *   record starts with the ID of the group's intersection function (its
 *   any-hit or intersection shader, or a default), which Metal calls on
 *   non-opaque or procedural candidates. Every handle has its shader's slot
 *   at MSL_RT_RECORD_FN_OFFSET, which raygen, traceRay and executeCallable use
 *   to call it.
 */

#define KK_RT_MAX_THREADS (16u * 1024u)
/* Free stacks kept for reuse, about the command buffers in flight */
#define KK_RT_MAX_FREE_STACKS 8u

/* Callable shaders can nest below the deepest ray */
#define KK_RT_CALLABLE_DEPTH 2u

struct kk_rt_link {
   mtl_compute_pipeline_state *pipeline;
   mtl_visible_function_table *vft;
   uint64_t vft_id;

   /* KK_RT_TRACE_TEST=4: struct msl_rt_fn_valid */
   struct kk_bo *fn_valid;

   /* Bytes of ray tracing stack each thread needs */
   uint32_t stack_size_B;

   /* SkipTrianglesKHR/SkipAABBsKHR ray flags for the pipeline's
    * VK_PIPELINE_CREATE_RAY_TRACING_SKIP_* flags, added to every trace */
   uint32_t ray_flags;
};

void
kk_device_init_rt(struct kk_device *dev)
{
   simple_mtx_init(&dev->rt.mutex, mtx_plain);
   dev->rt.links = _mesa_pointer_hash_table_create(NULL);
   dev->rt.functions = _mesa_string_hash_table_create(NULL);
   util_dynarray_init(&dev->rt.free_slots, NULL);
   dev->rt.next_slot = 1;

   simple_mtx_init(&dev->rt_stacks.mutex, mtx_plain);
   util_dynarray_init(&dev->rt_stacks.free, NULL);
}

static void
kk_rt_stack_destroy(struct kk_device *dev, struct kk_bo *bo)
{
   KK_RT_STATS_ADD(dev, KK_RT_STAT_STACKS_DESTROYED, 1);
   KK_RT_STATS_ADD(dev, KK_RT_STAT_STACK_BYTES_DESTROYED, bo->size_B);
   kk_destroy_bo(dev, bo);
}

/* Called after the queue is finished, since its command buffers release
 * stacks */
void
kk_device_finish_rt_stacks(struct kk_device *dev)
{
   util_dynarray_foreach(&dev->rt_stacks.free, struct kk_bo *, bo)
      kk_rt_stack_destroy(dev, *bo);
   util_dynarray_fini(&dev->rt_stacks.free);
   simple_mtx_destroy(&dev->rt_stacks.mutex);
}

/* A stack of at least size_B for a command buffer, which gives it back with
 * kk_rt_stack_release when it's reset, after the GPU is done with it. Stacks
 * are tens of MiB; making one per command buffer cost a heap allocation,
 * page clearing and residency set changes every frame. */
struct kk_bo *
kk_rt_stack_acquire(struct kk_device *dev, uint64_t size_B)
{
   struct kk_bo *found = NULL;

   simple_mtx_lock(&dev->rt_stacks.mutex);
   util_dynarray_foreach(&dev->rt_stacks.free, struct kk_bo *, bo) {
      if ((*bo)->size_B >= size_B &&
          (!found || (*bo)->size_B < found->size_B))
         found = *bo;
   }
   if (found) {
      util_dynarray_delete_unordered(&dev->rt_stacks.free, struct kk_bo *,
                                     found);
   }
   simple_mtx_unlock(&dev->rt_stacks.mutex);

   if (found)
      return found;

   /* Round up so launches of slightly different sizes share stacks */
   struct kk_bo *bo;
   if (kk_alloc_bo(dev, &dev->vk.base, align64(size_B, 4ull << 20), 256u,
                   &bo) != VK_SUCCESS)
      return NULL;
   kk_bo_set_label(bo, "ray tracing stack");
   KK_RT_STATS_ADD(dev, KK_RT_STAT_STACKS_CREATED, 1);
   KK_RT_STATS_ADD(dev, KK_RT_STAT_STACK_BYTES_CREATED, bo->size_B);
   return bo;
}

void
kk_rt_stack_release(struct kk_device *dev, struct kk_bo *bo)
{
   simple_mtx_lock(&dev->rt_stacks.mutex);
   if (util_dynarray_num_elements(&dev->rt_stacks.free, struct kk_bo *) <
       KK_RT_MAX_FREE_STACKS) {
      util_dynarray_append(&dev->rt_stacks.free, bo);
      bo = NULL;
   }
   simple_mtx_unlock(&dev->rt_stacks.mutex);

   if (bo)
      kk_rt_stack_destroy(dev, bo);
}

static void
kk_rt_link_destroy(struct kk_device *dev, struct kk_rt_link *link)
{
   if (link->vft) {
      kk_device_remove_buffer_from_residency_set(dev, link->vft);
      mtl_release(link->vft);
      KK_RT_STATS_ADD(dev, KK_RT_STAT_VFTS_DESTROYED, 1);
   }
   if (link->pipeline)
      mtl_release(link->pipeline);
   if (link->fn_valid)
      kk_destroy_bo(dev, link->fn_valid);
   free(link);
}

void
kk_device_finish_rt(struct kk_device *dev)
{
   hash_table_foreach(dev->rt.links, entry)
      kk_rt_link_destroy(dev, entry->data);
   _mesa_hash_table_destroy(dev->rt.links, NULL);
   hash_table_foreach(dev->rt.functions, entry)
      mtl_release(entry->data);
   ralloc_free(dev->rt.functions);
   util_dynarray_fini(&dev->rt.free_slots);

   if (dev->rt.default_triangle)
      mtl_release(dev->rt.default_triangle);
   if (dev->rt.default_box)
      mtl_release(dev->rt.default_box);
   if (dev->rt.kernel)
      mtl_release(dev->rt.kernel);
   if (dev->rt.library)
      mtl_release(dev->rt.library);
   simple_mtx_destroy(&dev->rt.mutex);
}

/* Function names are hashes of their code. Metal links one function per
 * name: a pipeline linking two objects of the same name gives both the first
 * one's handle, so a hit record holding the second one's probed ID (see
 * kk_rt_probe_function_id) makes traversal call a function the pipeline
 * doesn't have, which can run forever (the Dark Ages RT-dispatch GPU
 * timeouts: games compile the same any-hit shader for several hit groups).
 * Every shader compiled to a name gets the device's one object of that name.
 * Takes the reference to function; returns a reference. */
mtl_binary_function *
kk_rt_unique_function(struct kk_device *dev, const char *name,
                      mtl_binary_function *function)
{
   simple_mtx_lock(&dev->rt.mutex);
   struct hash_entry *entry = _mesa_hash_table_search(dev->rt.functions, name);
   if (entry) {
      mtl_release(function);
      function = mtl_retain(entry->data);
      if (++dev->rt.shared_functions <= 2)
         fprintf(stderr, "[kk] rt: %s compiled again, using the first copy\n",
                 name);
   } else {
      _mesa_hash_table_insert(dev->rt.functions,
                              ralloc_strdup(dev->rt.functions, name),
                              mtl_retain(function));
   }
   simple_mtx_unlock(&dev->rt.mutex);
   return function;
}

/* A function's handle ID, the same in every Metal pipeline linking it, read
 * from a pipeline that links only it. Called with dev->rt.mutex held. */
static uint64_t
kk_rt_probe_function_id(struct kk_device *dev, mtl_binary_function *function)
{
   mtl_compute_pipeline_state *pipeline =
      mtl_new_compute_pipeline_state_with_functions(
         dev->mtl_compiler_handle, dev->rt.kernel, &function, 1, 1);
   if (!pipeline)
      return 0;
   const uint64_t id = mtl_compute_pipeline_function_id(pipeline, function);
   mtl_release(pipeline);
   return id;
}

/* Called with dev->rt.mutex held */
static VkResult
kk_rt_init_device_objects(struct kk_device *dev)
{
   if (dev->rt.library)
      return VK_SUCCESS;

   struct kk_physical_device *pdev = kk_device_physical(dev);
   char *prelude = msl_rt_prelude(
      NULL, offsetof(struct kk_root_descriptor_table, lock_table_addr),
      KK_WD_BASE, pdev->settings.rt_watchdog_log2, pdev->settings.rt_sanitize,
      pdev->settings.rt_trace_test);
   char *source = ralloc_asprintf(NULL,
                                  "#include <metal_stdlib>\n"
                                  "using namespace metal;\n%s%s%s",
                                  prelude,
                                  pdev->settings.rt_hits ? msl_rt_preamble
                                                         : msl_rt_preamble_legacy,
                                  msl_rt_dispatch_source);
   ralloc_free(prelude);
   dev->rt.library = mtl_new_library(
      dev->mtl_compiler_handle, source, pdev->info.msl_version,
      MTL_MATH_MODE_FAST, MTL_MATH_FLOATING_POINT_FUNCTIONS_FAST);
   ralloc_free(source);
   if (!dev->rt.library)
      return vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);

   dev->rt.kernel =
      mtl_new_library_function_descriptor(dev->rt.library, "kk_rt_dispatch");
   dev->rt.default_triangle = mtl_new_binary_function(
      dev->mtl_compiler_handle, dev->rt.library, "kk_rt_default_triangle");
   dev->rt.default_box = mtl_new_binary_function(
      dev->mtl_compiler_handle, dev->rt.library, "kk_rt_default_box");
   if (!dev->rt.kernel || !dev->rt.default_triangle || !dev->rt.default_box)
      return vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);

   dev->rt.default_triangle_id =
      kk_rt_probe_function_id(dev, dev->rt.default_triangle);
   dev->rt.default_box_id = kk_rt_probe_function_id(dev, dev->rt.default_box);
   if (!dev->rt.default_triangle_id || !dev->rt.default_box_id)
      return vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);

   return VK_SUCCESS;
}

VkResult
kk_rt_register_shader(struct kk_device *dev, struct kk_shader *shader)
{
   simple_mtx_lock(&dev->rt.mutex);
   VkResult result = kk_rt_init_device_objects(dev);

   if (result == VK_SUCCESS && shader->pipeline.rt.function) {
      shader->pipeline.rt.slot =
         util_dynarray_num_elements(&dev->rt.free_slots, uint32_t)
            ? util_dynarray_pop(&dev->rt.free_slots, uint32_t)
            : dev->rt.next_slot++;
   }

   if (result == VK_SUCCESS && shader->pipeline.rt.intersection) {
      shader->pipeline.rt.intersection_id =
         kk_rt_probe_function_id(dev, shader->pipeline.rt.intersection);
      if (!shader->pipeline.rt.intersection_id)
         result = vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
   }

   simple_mtx_unlock(&dev->rt.mutex);
   return result;
}

void
kk_rt_unregister_shader(struct kk_device *dev, struct kk_shader *shader)
{
   if (!shader->pipeline.rt.slot)
      return;

   simple_mtx_lock(&dev->rt.mutex);
   util_dynarray_append(&dev->rt.free_slots, shader->pipeline.rt.slot);
   simple_mtx_unlock(&dev->rt.mutex);
   shader->pipeline.rt.slot = 0;
}

static struct kk_shader *
kk_rt_stage_shader(const struct vk_pipeline_stage *stage)
{
   return container_of(stage->shader, struct kk_shader, vk);
}

static VkResult
kk_rt_link_pipeline(struct kk_device *dev, struct vk_rt_pipeline *pipeline,
                    uint32_t max_recursion_depth)
{
   simple_mtx_lock(&dev->rt.mutex);
   VkResult result = kk_rt_init_device_objects(dev);
   simple_mtx_unlock(&dev->rt.mutex);
   if (result != VK_SUCCESS)
      return result;

   struct kk_rt_link *link = calloc(1, sizeof(*link));
   /* At most two functions per stage, plus the two defaults */
   mtl_binary_function **functions =
      malloc((2 + 2 * pipeline->stage_count) * sizeof(*functions));
   if (!link || !functions) {
      free(link);
      free(functions);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   /* Library stages are in pipeline->stages too */
   uint32_t function_count = 0;
   functions[function_count++] = dev->rt.default_triangle;
   functions[function_count++] = dev->rt.default_box;
   uint32_t max_out_B = 0, max_slot = 0;
   for (uint32_t i = 0; i < pipeline->stage_count; i++) {
      struct kk_shader *shader = kk_rt_stage_shader(&pipeline->stages[i]);
      if (shader->pipeline.rt.function)
         functions[function_count++] = shader->pipeline.rt.function;
      if (shader->pipeline.rt.intersection)
         functions[function_count++] = shader->pipeline.rt.intersection;
      max_out_B = MAX2(max_out_B, shader->info.rt.out_size_B);
      max_slot = MAX2(max_slot, shader->pipeline.rt.slot);
   }

   /* Each function is linked once. Shaders compiled to the same code share
    * one object (kk_rt_unique_function), so a game's hit groups name the same
    * object many times, and a Metal pipeline linked with an object listed
    * more than once answers functionHandleWithBinaryFunction: with other
    * functions' handles (Forza Horizon 6: 818 entries for 545 stages, most
    * lookups answered with the handle of the most repeated function).
    * KK_RT_LINK_DUPLICATES=1 links the list as it is (diagnostic). */
   static int link_duplicates = -1;
   if (link_duplicates < 0)
      link_duplicates = debug_get_bool_option("KK_RT_LINK_DUPLICATES", false);
   if (!link_duplicates) {
      struct set *linked = _mesa_pointer_set_create(NULL);
      uint32_t unique_count = 0;
      for (uint32_t i = 0; i < function_count; i++) {
         bool found = false;
         if (linked)
            _mesa_set_search_or_add(linked, functions[i], &found);
         if (!found)
            functions[unique_count++] = functions[i];
      }
      _mesa_set_destroy(linked, NULL);
      function_count = unique_count;
   }

   /* Each recursion level (raygen, traced rays, callables) has a frame and
    * its outgoing payloads; Metal's call stack nests the same way. */
   const uint32_t levels = 1 + max_recursion_depth + KK_RT_CALLABLE_DEPTH;
   link->stack_size_B = levels * (MSL_RT_FRAME_SIZE + max_out_B);
   if (pipeline->base.flags &
       VK_PIPELINE_CREATE_2_RAY_TRACING_SKIP_TRIANGLES_BIT_KHR)
      link->ray_flags |= 0x100u;
   if (pipeline->base.flags & VK_PIPELINE_CREATE_2_RAY_TRACING_SKIP_AABBS_BIT_KHR)
      link->ray_flags |= 0x200u;

   link->pipeline = mtl_new_compute_pipeline_state_with_functions(
      dev->mtl_compiler_handle, dev->rt.kernel, functions, function_count,
      debug_get_num_option("KK_RT_CALL_DEPTH", levels * 2 + 2));
   free(functions);
   if (!link->pipeline) {
      kk_rt_link_destroy(dev, link);
      return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
   }

   /* Hit records hold intersection function IDs probed from one-function
    * pipelines (kk_rt_probe_function_id), on the assumption that a binary
    * function's handle is the same in every pipeline. A record whose ID is
    * not this pipeline's handle makes Metal call something else in
    * traversal: say so, once per device */
   {
      static bool reported, shared_reported;
      bool mismatch = false;
      /* Distinct functions with one handle in this pipeline would make
       * traversal call one of them for the other: say so, once per device */
      mtl_binary_function *seen_fn[64];
      uint64_t seen_id[64];
      uint32_t seen = 0;
      const uint64_t probe[2] = {dev->rt.default_triangle_id,
                                 dev->rt.default_box_id};
      mtl_binary_function *fns[2] = {dev->rt.default_triangle,
                                     dev->rt.default_box};
      for (uint32_t i = 0; i < 2 + pipeline->stage_count; i++) {
         uint64_t want;
         mtl_binary_function *fn;
         if (i < 2) {
            want = probe[i];
            fn = fns[i];
         } else {
            struct kk_shader *shader =
               kk_rt_stage_shader(&pipeline->stages[i - 2]);
            if (!shader->pipeline.rt.intersection)
               continue;
            want = shader->pipeline.rt.intersection_id;
            fn = shader->pipeline.rt.intersection;
         }
         const uint64_t got = mtl_compute_pipeline_function_id(link->pipeline, fn);
         for (uint32_t j = 0; j < seen && got; j++) {
            if (seen_id[j] == got && seen_fn[j] != fn &&
                !p_atomic_xchg(&shared_reported, true))
               fprintf(stderr, "[kk] rt: two intersection functions of a pipeline "
                       "share handle 0x%" PRIx64 " (entries %u and %u)\n", got, j, i);
         }
         if (seen < ARRAY_SIZE(seen_fn)) {
            seen_fn[seen] = fn;
            seen_id[seen++] = got;
         }
         if (got != want && !p_atomic_xchg(&reported, true))
            fprintf(stderr,
                    "[kk] rt: intersection function %u of a pipeline has handle "
                    "0x%" PRIx64 ", its hit records 0x%" PRIx64 "\n",
                    i, got, want);
         mismatch |= got != want;
      }

      /* KK_RT_HANDLE_DUMP=1: every intersection function of the first
       * pipelines with such a function (name, object, handle alone, handle
       * in this pipeline) */
      static int dump = -1;
      static uint32_t dumped;
      if (dump < 0)
         dump = debug_get_bool_option("KK_RT_HANDLE_DUMP", false);
      if (dump && mismatch && p_atomic_inc_return(&dumped) <= 3) {
         fprintf(stderr, "[kk] rt-handles: pipeline %p, %u stages, %u linked "
                 "functions, defaults 0x%" PRIx64 "/0x%" PRIx64 " alone, 0x%"
                 PRIx64 "/0x%" PRIx64 " here\n", (void *)pipeline,
                 pipeline->stage_count, function_count, probe[0], probe[1],
                 mtl_compute_pipeline_function_id(link->pipeline, fns[0]),
                 mtl_compute_pipeline_function_id(link->pipeline, fns[1]));
         for (uint32_t i = 0; i < pipeline->stage_count; i++) {
            struct kk_shader *shader =
               kk_rt_stage_shader(&pipeline->stages[i]);
            if (!shader->pipeline.rt.intersection)
               continue;
            const char *name =
               shader->msl_data[shader->info.stage].entrypoint_name;
            fprintf(stderr, "[kk] rt-handles:   stage %u %s %p alone 0x%" PRIx64
                    " here 0x%" PRIx64 "\n", i,
                    name ? name : "?", (void *)shader->pipeline.rt.intersection,
                    (uint64_t)shader->pipeline.rt.intersection_id,
                    mtl_compute_pipeline_function_id(
                       link->pipeline, shader->pipeline.rt.intersection));
         }
      }
   }

   link->vft = mtl_new_visible_function_table(link->pipeline, max_slot + 1);
   if (!link->vft) {
      kk_rt_link_destroy(dev, link);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   kk_device_add_buffer_to_residency_set(dev, link->vft);
   KK_RT_STATS_ADD(dev, KK_RT_STAT_VFTS_CREATED, 1);
   link->vft_id = mtl_visible_function_table_resource_id(link->vft);

   const uint32_t trace_test =
      kk_device_physical(dev)->settings.rt_trace_test;
   if (unlikely(trace_test)) {
      static uint32_t once;
      if (p_atomic_inc_return(&once) == 1)
         fprintf(stderr, "[kk] rt: diagnostic: KK_RT_TRACE_TEST=%u\n",
                 trace_test);
      if ((trace_test & 4u) &&
          kk_alloc_bo(dev, &dev->vk.base,
                      sizeof(struct msl_rt_fn_valid) + max_slot + 1, 16u,
                      &link->fn_valid) != VK_SUCCESS) {
         kk_rt_link_destroy(dev, link);
         return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }
   }
   uint8_t *fn_valid = NULL;
   if (link->fn_valid) {
      struct msl_rt_fn_valid *v = link->fn_valid->cpu;
      memset(v, 0, sizeof(*v) + max_slot + 1);
      v->count = max_slot + 1;
      fn_valid = (uint8_t *)(v + 1);
   }

   for (uint32_t i = 0; i < pipeline->stage_count; i++) {
      struct kk_shader *shader = kk_rt_stage_shader(&pipeline->stages[i]);
      if (shader->pipeline.rt.function && fn_valid)
         fn_valid[shader->pipeline.rt.slot] = 1;
      if (shader->pipeline.rt.function)
         mtl_visible_function_table_set(link->vft, link->pipeline,
                                        shader->pipeline.rt.slot,
                                        shader->pipeline.rt.function);
   }

   simple_mtx_lock(&dev->rt.mutex);
   _mesa_hash_table_insert(dev->rt.links, &pipeline->base, link);
   simple_mtx_unlock(&dev->rt.mutex);
   return VK_SUCCESS;
}

static struct kk_rt_link *
kk_rt_get_link(struct kk_device *dev, const struct vk_pipeline *pipeline)
{
   simple_mtx_lock(&dev->rt.mutex);
   struct hash_entry *entry = _mesa_hash_table_search(dev->rt.links, pipeline);
   simple_mtx_unlock(&dev->rt.mutex);
   return entry ? entry->data : NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_CreateRayTracingPipelinesKHR(
   VkDevice _device, VkDeferredOperationKHR deferredOperation,
   VkPipelineCache pipelineCache, uint32_t createInfoCount,
   const VkRayTracingPipelineCreateInfoKHR *pCreateInfos,
   const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(kk_device, dev, _device);

   VkResult result = vk_common_CreateRayTracingPipelinesKHR(
      _device, deferredOperation, pipelineCache, createInfoCount, pCreateInfos,
      pAllocator, pPipelines);

   /* Libraries are only linked into the pipelines using them */
   for (uint32_t i = 0; i < createInfoCount; i++) {
      VK_FROM_HANDLE(vk_pipeline, pipeline, pPipelines[i]);
      if (!pipeline)
         continue;
      if (pipeline->flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) {
         if (unlikely(dev->rt_stats))
            kk_rt_stats_add(dev, KK_RT_STAT_LIBRARIES, 1);
         continue;
      }

      VkResult link_result = kk_rt_link_pipeline(
         dev, container_of(pipeline, struct vk_rt_pipeline, base),
         pCreateInfos[i].maxPipelineRayRecursionDepth);
      if (link_result != VK_SUCCESS) {
         vk_common_DestroyPipeline(_device, pPipelines[i], pAllocator);
         pPipelines[i] = VK_NULL_HANDLE;
         if (result == VK_SUCCESS)
            result = link_result;
      } else if (unlikely(dev->rt_stats)) {
         kk_rt_stats_add(dev, KK_RT_STAT_PIPELINES, 1);
      }
   }

   return result;
}

VKAPI_ATTR void VKAPI_CALL
kk_DestroyPipeline(VkDevice _device, VkPipeline _pipeline,
                   const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   VK_FROM_HANDLE(vk_pipeline, pipeline, _pipeline);

   if (pipeline &&
       pipeline->bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) {
      simple_mtx_lock(&dev->rt.mutex);
      struct hash_entry *entry =
         _mesa_hash_table_search(dev->rt.links, pipeline);
      if (entry) {
         kk_rt_link_destroy(dev, entry->data);
         _mesa_hash_table_remove(dev->rt.links, entry);
      }
      simple_mtx_unlock(&dev->rt.mutex);
   }

   vk_common_DestroyPipeline(_device, _pipeline, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdBindPipeline(VkCommandBuffer commandBuffer,
                   VkPipelineBindPoint pipelineBindPoint, VkPipeline _pipeline)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(vk_pipeline, pipeline, _pipeline);

   if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
      cmd->state.rt.pipeline = pipeline;

   vk_common_CmdBindPipeline(commandBuffer, pipelineBindPoint, _pipeline);
}

/* Libraries and the pipelines linking them get the same handles, since they
 * only depend on the group's shaders. */
/* function's handle in link's Metal pipeline; probed without one */
static uint64_t
kk_rt_link_function_id(const struct kk_rt_link *link,
                       mtl_binary_function *function, uint64_t probed)
{
   /* KK_RT_GROUP_HANDLES=probed: records hold the handle a function has
    * alone, in pipelines as in libraries (diagnostic) */
   static int probed_only = -1;
   if (probed_only < 0) {
      const char *mode = os_get_option("KK_RT_GROUP_HANDLES");
      probed_only = mode && !strcmp(mode, "probed");
   }
   if (!link || !function || probed_only)
      return probed;
   const uint64_t id = mtl_compute_pipeline_function_id(link->pipeline, function);
   if (id && id != probed) {
      static uint32_t reported;
      if (p_atomic_inc_return(&reported) <= 2)
         fprintf(stderr, "[kk] rt: hit records get the pipeline's handle 0x%" PRIx64
                         " for a function probed as 0x%" PRIx64 "\n", id, probed);
   }
   return id ? id : probed;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_GetRayTracingShaderGroupHandlesKHR(VkDevice _device, VkPipeline _pipeline,
                                      uint32_t firstGroup, uint32_t groupCount,
                                      size_t dataSize, void *pData)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   VK_FROM_HANDLE(vk_pipeline, pipeline, _pipeline);

   /* Invalid usage, but games do it after a failed pipeline creation (DOOM
    * Eternal queries a null pipeline); fail instead of crashing. */
   if (!pipeline ||
       pipeline->bind_point != VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) {
      mesa_logw_once("Crispier: vkGetRayTracingShaderGroupHandlesKHR with "
                     "no ray tracing pipeline");
      return vk_error(dev, VK_ERROR_UNKNOWN);
   }

   struct vk_rt_pipeline *rt_pipeline =
      container_of(pipeline, struct vk_rt_pipeline, base);
   if ((uint64_t)firstGroup + groupCount > rt_pipeline->group_count ||
       dataSize < (size_t)groupCount * MSL_RT_HANDLE_SIZE)
      return vk_error(dev, VK_ERROR_UNKNOWN);

   /* A pipeline's records hold the handles of its own Metal pipeline: a
    * function's handle is not the same in every pipeline (DOOM: The Dark Ages'
    * pipeline gives one of its any-hit functions handle 0x4 where a pipeline
    * of that function alone gives 0x5), and a record with a handle the
    * pipeline doesn't give that function makes traversal call another one,
    * which can run forever (the Dark Ages RT-dispatch GPU timeouts).
    * Libraries have no Metal pipeline: their records keep the probed IDs
    * (kk_rt_probe_function_id). */
   const struct kk_rt_link *link = kk_rt_get_link(dev, pipeline);
#define KK_RT_ID(fn, probed) kk_rt_link_function_id(link, fn, probed)

   for (uint32_t g = 0; g < groupCount; g++) {
      const struct vk_rt_shader_group *group =
         &rt_pipeline->groups[firstGroup + g];
      uint8_t *handle = (uint8_t *)pData + g * MSL_RT_HANDLE_SIZE;
      memset(handle, 0, MSL_RT_HANDLE_SIZE);

      uint64_t intersection_id = 0;
      uint32_t slot = 0, ahit_slot = 0;
      switch (group->type) {
      case VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR:
         intersection_id =
            KK_RT_ID(dev->rt.default_triangle, dev->rt.default_triangle_id);
         break;
      case VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR:
         intersection_id =
            KK_RT_ID(dev->rt.default_box, dev->rt.default_box_id);
         break;
      default:
         break;
      }

      for (uint32_t s = 0; s < group->stage_count; s++) {
         const struct kk_shader *shader =
            kk_rt_stage_shader(&group->stages[s]);

         switch (group->stages[s].stage) {
         case MESA_SHADER_ANY_HIT:
            /* Procedural groups call it from kk_rt_report_intersection */
            if (group->type ==
                VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR)
               intersection_id = KK_RT_ID(shader->pipeline.rt.intersection,
                                          shader->pipeline.rt.intersection_id);
            else
               ahit_slot = shader->pipeline.rt.slot;
            break;
         case MESA_SHADER_INTERSECTION:
            intersection_id = KK_RT_ID(shader->pipeline.rt.intersection,
                                       shader->pipeline.rt.intersection_id);
            break;
         default:
            slot = shader->pipeline.rt.slot;
            break;
         }
      }

      memcpy(handle, &intersection_id, sizeof(intersection_id));
      memcpy(handle + MSL_RT_RECORD_FN_OFFSET, &slot, sizeof(slot));
      memcpy(handle + MSL_RT_RECORD_AHIT_OFFSET, &ahit_slot, sizeof(ahit_slot));
   }

#undef KK_RT_ID
   return VK_SUCCESS;
}

/* Diagnostic shapes of a ray dispatch, to find what a GPU lockup needs:
 * KK_RT_TRACE_THREADS=n   threads looping over the launch (default 16384)
 * KK_RT_TRACE_GROUP=n     threads per threadgroup (default 64)
 * KK_RT_TRACE_CHUNK=n     launch IDs per dispatch; more run in several
 *                         dispatches one after another (default 0, all in one)
 * KK_RT_TRACE_ISOLATE=1   nothing else on the queue runs beside a trace
 * KK_RT_TRACE_ENCODER=0   traces share a compute encoder with other work
 * KK_RT_CALL_DEPTH=n      Metal's maxCallStackDepth (default from the
 *                         recursion depth) */
struct kk_rt_trace_shape {
   uint32_t threads, group, chunk;
   bool isolate, own_encoder;
};

static struct kk_rt_trace_shape kk_rt_shape;

static void
kk_rt_trace_shape_init(void)
{
   kk_rt_shape = (struct kk_rt_trace_shape){
      .threads = CLAMP(debug_get_num_option("KK_RT_TRACE_THREADS",
                                            KK_RT_MAX_THREADS),
                       1, KK_RT_MAX_THREADS),
      .group = CLAMP(debug_get_num_option("KK_RT_TRACE_GROUP", 64), 1, 1024),
      .chunk = MAX2(debug_get_num_option("KK_RT_TRACE_CHUNK", 0), 0),
      .isolate = debug_get_bool_option("KK_RT_TRACE_ISOLATE", false),
      .own_encoder = debug_get_bool_option("KK_RT_TRACE_ENCODER", true),
   };
   if (kk_rt_shape.threads != KK_RT_MAX_THREADS || kk_rt_shape.group != 64 ||
       kk_rt_shape.chunk || kk_rt_shape.isolate || !kk_rt_shape.own_encoder)
      fprintf(stderr,
              "[kk] rt: diagnostic trace shape: %u threads, groups of %u, "
              "%u launch IDs per dispatch (0: all), isolated %d, own encoder %d\n",
              kk_rt_shape.threads, kk_rt_shape.group, kk_rt_shape.chunk,
              kk_rt_shape.isolate, kk_rt_shape.own_encoder);
}

static void
kk_cmd_trace_rays(struct kk_cmd_buffer *cmd,
                  const VkStridedDeviceAddressRegionKHR *raygen,
                  const VkStridedDeviceAddressRegionKHR *miss,
                  const VkStridedDeviceAddressRegionKHR *hit,
                  const VkStridedDeviceAddressRegionKHR *callable,
                  uint32_t width, uint32_t height, uint32_t depth,
                  uint64_t indirect_addr, uint64_t indirect2_addr)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   const struct kk_rt_link *link =
      cmd->state.rt.pipeline ? kk_rt_get_link(dev, cmd->state.rt.pipeline)
                             : NULL;
   if (!link)
      return;

   /* Nothing recorded after a device loss runs. Apps that keep recording
    * without resetting their command buffers (vkd3d-proton does) would take a
    * stack of tens of MiB for each one: 72 GB in half a minute in Spider-Man
    * Remastered. */
   if (unlikely(vk_device_is_lost(&dev->vk)))
      return;

   /* KK_RT_DROP_TRACE=1 (diagnostic): ray dispatches are left out, to see
    * whether a GPU timeout needs them. The app reads stale results. */
   static int drop_trace = -1;
   if (unlikely(drop_trace < 0)) {
      drop_trace = debug_get_bool_option("KK_RT_DROP_TRACE", false);
      if (drop_trace)
         fprintf(stderr,
                 "[kk] rt: KK_RT_DROP_TRACE=1, ray dispatches are left out\n");
   }
   if (unlikely(drop_trace))
      return;

   static once_flag shape_once = ONCE_FLAG_INIT;
   call_once(&shape_once, kk_rt_trace_shape_init);
   const struct kk_rt_trace_shape *shape = &kk_rt_shape;

   cmd->counts.traces++;
   const uint64_t launch = (uint64_t)width * height * depth;
   const uint32_t threads =
      indirect_addr ? shape->threads
                    : (uint32_t)MIN2(launch, (uint64_t)shape->threads);
   if (threads == 0)
      return;

   struct kk_rt_state *rt = &cmd->state.rt;
   const uint64_t stack_B = (uint64_t)threads * link->stack_size_B;
   if (rt->stack_size_B < stack_B) {
      struct kk_bo *bo = kk_rt_stack_acquire(dev, stack_B);
      if (!bo) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }
      util_dynarray_append(&cmd->rt_stacks, bo);
      rt->stack = (struct kk_ptr){.gpu = bo->gpu, .cpu = bo->cpu};
      rt->stack_size_B = bo->size_B;
   }

   struct kk_descriptor_state *desc = &rt->descriptors;
   if (desc->push_dirty)
      kk_cmd_buffer_flush_push_descriptors(cmd, desc);
   if (desc->root_dirty || !desc->root.addr)
      kk_upload_descriptor_root(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR);

   const uint32_t chunks =
      shape->chunk && !indirect_addr && launch <= UINT32_MAX
         ? (uint32_t)DIV_ROUND_UP(launch, (uint64_t)shape->chunk) : 1;
   const uint32_t args_stride = align(sizeof(struct msl_rt_dispatch_args), 16);
   struct kk_ptr args_ptr = kk_pool_alloc(cmd, args_stride * chunks, 16u);
   if (!args_ptr.gpu)
      return;

   const struct msl_rt_dispatch_args args = {
      .root = desc->root.addr,
      .sampler_table = dev->samplers.table.bo->gpu,
      .hit_sbt = hit->deviceAddress,
      .miss_sbt = miss->deviceAddress,
      .callable_sbt = callable->deviceAddress,
      .hit_sbt_size = hit->size,
      .raygen_record = raygen->deviceAddress,
      .stack_base = rt->stack.gpu,
      .hit_stride = hit->stride,
      .miss_stride = miss->stride,
      .callable_stride = callable->stride,
      .stack_size = link->stack_size_B,
      .launch_size = {width, height, depth},
      .indirect = indirect_addr,
      .vft_id = link->vft_id,
      .pipeline_ray_flags = link->ray_flags,
      .indirect2 = indirect2_addr,
      .fn_valid = link->fn_valid ? link->fn_valid->gpu : 0u,
   };
   for (uint32_t c = 0; c < chunks; c++) {
      struct msl_rt_dispatch_args *dst =
         (void *)((char *)args_ptr.cpu + c * args_stride);
      *dst = args;
      dst->vft = args_ptr.gpu + c * args_stride +
                 offsetof(struct msl_rt_dispatch_args, vft_id);
      if (chunks > 1) {
         dst->launch_first = c * shape->chunk;
         dst->launch_end =
            (uint32_t)MIN2((uint64_t)(c + 1) * shape->chunk, launch);
      }
   }

   const bool stats = dev->rt_stats != NULL;
   int32_t stats_pair = -1;
   if (unlikely(stats)) {
      if (indirect_addr) {
         cmd->rt_stats.counts[KK_RT_STAT_TRACES_INDIRECT]++;
      } else {
         cmd->rt_stats.counts[KK_RT_STAT_TRACES]++;
         cmd->rt_stats.counts[KK_RT_STAT_RAYS] += launch;
      }
      stats_pair = kk_rt_stats_gpu_begin(cmd, KK_RT_STATS_GPU_TRACE);
   }

   const uint64_t trace_record = kk_dispatch_trace_begin(
      cmd, NULL, (uint32_t[3]){width, height, depth}, 0u);
   /* A trace gets a compute encoder of its own. Sharing one with ordinary
    * dispatches, the GPU sooner or later locks up in the trace (DOOM Eternal:
    * within two minutes with a small dispatch right before each trace), even
    * when the kernel calls no shader, as long as the pipeline has Metal's
    * intersect in it; barriers in the encoder don't help. The encoder's end
    * is a full barrier. */
   if (likely(shape->own_encoder)) {
      cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT);
      cs_end(cmd);
   }
   mtl_compute_encoder *encoder = cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT);
   /* Traces in a command buffer share the stack */
   mtl_barrier_after_encoder_stages(
      encoder, MTL_STAGE_DISPATCH | MTL_STAGE_ACCELERATION_STRUCTURE,
      MTL_STAGE_DISPATCH);
   if (unlikely(shape->isolate))
      mtl_barrier_after_queue_stages(encoder, MTL_STAGE_ALL,
                                     MTL_STAGE_DISPATCH);

   mtl_compute_set_pipeline_state(encoder, link->pipeline);
   for (uint32_t c = 0; c < chunks; c++) {
      const uint32_t chunk_threads =
         chunks > 1 ? (uint32_t)MIN2((uint64_t)threads,
                                     launch - (uint64_t)c * shape->chunk)
                    : threads;
      mtl_set_address(cmd->argument_table, args_ptr.gpu + c * args_stride, 0u);
      mtl_dispatch_threads(encoder, (struct mtl_size){chunk_threads, 1, 1},
                           (struct mtl_size){shape->group, 1, 1});
      mtl_barrier_after_encoder_stages(encoder, MTL_STAGE_DISPATCH,
                                       MTL_STAGE_DISPATCH);
   }
   if (likely(shape->own_encoder))
      cs_end(cmd);
   kk_dispatch_trace_end(cmd, trace_record);
   if (unlikely(shape->isolate && !shape->own_encoder))
      mtl_barrier_after_stages(encoder, MTL_STAGE_DISPATCH, MTL_STAGE_ALL);

   if (unlikely(stats))
      kk_rt_stats_gpu_end(cmd, stats_pair);

   /* Restore the compute root */
   mtl_set_address(cmd->argument_table, cmd->state.root_addr, 0u);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdTraceRaysKHR(
   VkCommandBuffer commandBuffer,
   const VkStridedDeviceAddressRegionKHR *pRaygenShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pMissShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pHitShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pCallableShaderBindingTable,
   uint32_t width, uint32_t height, uint32_t depth)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   kk_cmd_trace_rays(cmd, pRaygenShaderBindingTable, pMissShaderBindingTable,
                     pHitShaderBindingTable, pCallableShaderBindingTable,
                     width, height, depth, 0u, 0u);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdTraceRaysIndirectKHR(
   VkCommandBuffer commandBuffer,
   const VkStridedDeviceAddressRegionKHR *pRaygenShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pMissShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pHitShaderBindingTable,
   const VkStridedDeviceAddressRegionKHR *pCallableShaderBindingTable,
   VkDeviceAddress indirectDeviceAddress)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   kk_cmd_trace_rays(cmd, pRaygenShaderBindingTable, pMissShaderBindingTable,
                     pHitShaderBindingTable, pCallableShaderBindingTable, 0, 0,
                     0, indirectDeviceAddress, 0u);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdTraceRaysIndirect2KHR(VkCommandBuffer commandBuffer,
                            VkDeviceAddress indirectDeviceAddress)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   /* The kernel reads the tables from the command; the launch size follows
    * them */
   const VkStridedDeviceAddressRegionKHR none = {0};
   kk_cmd_trace_rays(
      cmd, &none, &none, &none, &none, 0, 0, 0,
      indirectDeviceAddress +
         offsetof(VkTraceRaysIndirectCommand2KHR, width),
      indirectDeviceAddress);
}

/* KosmicKrisp tracks the bound pipeline itself (kk_CmdBindPipeline) and sizes
 * the stack from the pipeline's recursion depth at link time. */
void
kk_cmd_set_rt_state(struct vk_command_buffer *cmd_buffer,
                    struct vk_pipeline_layout *layout,
                    VkDeviceSize scratch_size, uint32_t ray_queries,
                    const uint8_t *dynamic_descriptor_offsets)
{
}

void
kk_cmd_set_stack_size(struct vk_command_buffer *cmd_buffer,
                      VkDeviceSize stack_size)
{
}

/* KK_RT_TRACE_TEST=4: calls kept off because the record's function index is
 * none of the pipeline's */
static void
kk_rt_fn_report(struct kk_device *dev, const char *reason)
{
   if (!(kk_device_physical(dev)->settings.rt_trace_test & 4u))
      return;
   uint32_t bad = 0, last = 0, count = 0;
   simple_mtx_lock(&dev->rt.mutex);
   hash_table_foreach(dev->rt.links, entry) {
      const struct kk_rt_link *link = entry->data;
      const struct msl_rt_fn_valid *v =
         link->fn_valid ? link->fn_valid->cpu : NULL;
      if (v && p_atomic_read(&v->bad)) {
         bad += v->bad;
         last = v->last_bad;
         count = v->count;
      }
   }
   simple_mtx_unlock(&dev->rt.mutex);
   static uint32_t printed = UINT32_MAX;
   if (bad != printed)
      fprintf(stderr,
              "[kk] rt-functions (%s): %u calls with a bad function index, "
              "last %u of %u\n", reason, bad, last, count);
   printed = bad;
}

void
kk_rt_watchdog_report(struct kk_device *dev, const char *reason, bool force)
{
   kk_rt_fn_report(dev, reason);
   const struct kk_physical_device *pdev = kk_device_physical(dev);
   if ((!pdev->settings.rt_watchdog_log2 && !pdev->settings.rt_sanitize) ||
       !dev->atomic64_locks)
      return;

   const uint32_t *w = (const uint32_t *)dev->atomic64_locks->cpu + KK_WD_BASE;
   uint32_t v[MSL_WD_WORD_COUNT];
   for (uint32_t i = 0; i < MSL_WD_WORD_COUNT; i++)
      v[i] = p_atomic_read(&w[i]);

   /* Lines when something tripped since the last one, or when asked */
   static uint32_t last[MSL_WD_WORD_COUNT];
   const bool tripped = v[MSL_WD_LOOPS] != last[MSL_WD_LOOPS] ||
                        v[MSL_WD_A64] != last[MSL_WD_A64] ||
                        v[MSL_WD_ISECT] != last[MSL_WD_ISECT] ||
                        v[MSL_WD_BAD_RAYS] != last[MSL_WD_BAD_RAYS];
   memcpy(last, v, sizeof(v));
   if (!force && !tripped)
      return;

   fprintf(stderr,
           "[kk] rt-watchdog (%s): loops left %u (first: shader %08x loop %u, "
           "latest shader %08x) | 64-bit atomics given up %u | rays ended "
           "after too many candidates %u | rays sanitized %u | raygen calls "
           "%u started, %u returned | Metal intersect %u started, %u returned "
           "| hit/miss calls %u started, %u returned\n",
           reason, v[MSL_WD_LOOPS], v[MSL_WD_LOOP_SHADER], v[MSL_WD_LOOP_INDEX],
           v[MSL_WD_LAST_SHADER], v[MSL_WD_A64], v[MSL_WD_ISECT],
           v[MSL_WD_BAD_RAYS], v[MSL_WD_THREADS_IN], v[MSL_WD_THREADS_OUT],
           v[MSL_WD_TRACE_IN], v[MSL_WD_TRACE_OUT], v[MSL_WD_CALL_IN],
           v[MSL_WD_CALL_OUT]);
}

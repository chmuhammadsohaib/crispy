/*
 * SPDX-License-Identifier: MIT
 */

#include "kk_acceleration_structure.h"

#include "util/u_atomic.h"

#include "kk_bo.h"
#include "kk_buffer.h"
#include "kk_cmd_buffer.h"
#include "kk_device.h"
#include "kk_rt_stats.h"
#include "kk_entrypoints.h"
#include "kk_physical_device.h"
#include "kk_queue.h"

#include "kosmickrisp/bridge/mtl_bridge.h"
#include "kosmickrisp/libkk/kk_accel.h"

#include "util/stack_array.h"
#include "util/u_math.h"
#include "util/vma.h"
#include "util/u_atomic.h"

#include <inttypes.h>
#include <stdio.h>

static_assert(KK_ACCEL_SLOT_STRIDE_B == KK_AS_SLOT_STRIDE_B,
              "libkk's slot stride must match the driver's");
static_assert(KK_RT_LOG_COUNTERS <= 8, "struct kk_device rt_log.printed");

/* Acceleration structures map onto Metal acceleration structures, built and
 * traversed by the GPU. Mesa's software BVH builder is not used.
 *
 * - Metal places acceleration structures only in private heaps, at multiples
 *   of 16 KiB (MTL_AS_PLACEMENT_ALIGN_B). Acceleration structure storage
 *   buffers can use the private memory type, which is listed first, and are
 *   aligned to 16 KiB; reported sizes, compacted sizes included, are
 *   multiples of 16 KiB, so structures packed one after another in such a
 *   buffer are placed in it. Others are suballocated from a pool of private
 *   heaps owned by the device. Both kinds of heap stay resident, so creating
 *   or destroying a structure never changes the residency set.
 * - The device address is the GPU address of an 8-byte slot holding the
 *   structure's MTLResourceID. Shaders and TLAS instances get a handle from an
 *   address with one load.
 * - TLAS builds convert the Vulkan instances into Metal indirect instance
 *   descriptors at the start of the scratch buffer, so builds allocate nothing.
 */

/* Slots */

void
kk_device_init_as_slots(struct kk_device *dev)
{
   simple_mtx_init(&dev->as_retire.mutex, mtx_plain);
   list_inithead(&dev->as_retire.list);
   const int64_t retire_ms = debug_get_num_option("KK_AS_RETIRE_MS", 250);
   dev->as_retire.enabled = retire_ms > 0;
   dev->as_retire.min_age_ns = MAX2(retire_ms, 0) * 1000000ull;

   simple_mtx_init(&dev->as_slots.mutex, mtx_plain);
   util_dynarray_init(&dev->as_slots.bos, NULL);
   util_dynarray_init(&dev->as_slots.free, NULL);
   dev->as_slots.count = 0;

   simple_mtx_init(&dev->as_map.mutex, mtx_plain);
   dev->as_map.bo = NULL;
   if (kk_device_physical(dev)->settings.generic_as &&
       kk_alloc_bo(dev, &dev->vk.base,
                   KK_AS_MAP_HEADER_B + KK_AS_MAP_ENTRIES * 16u, 8u,
                   &dev->as_map.bo) == VK_SUCCESS) {
      memset(dev->as_map.bo->cpu, 0, dev->as_map.bo->size_B);
      ((uint64_t *)dev->as_map.bo->cpu)[0] = KK_AS_MAP_ENTRIES - 1u;
   }
}

void
kk_device_finish_as_slots(struct kk_device *dev)
{
   util_dynarray_foreach(&dev->as_slots.bos, struct kk_bo *, bo) {
      KK_RT_STATS_ADD(dev, KK_RT_STAT_SLOT_BOS, (uint64_t)-1);
      KK_RT_STATS_ADD(dev, KK_RT_STAT_SLOT_BYTES, -(*bo)->size_B);
      kk_destroy_bo(dev, *bo);
   }
   util_dynarray_fini(&dev->as_slots.bos);
   util_dynarray_fini(&dev->as_slots.free);
   simple_mtx_destroy(&dev->as_slots.mutex);
   simple_mtx_destroy(&dev->as_retire.mutex);

   if (dev->as_map.bo)
      kk_destroy_bo(dev, dev->as_map.bo);
   simple_mtx_destroy(&dev->as_map.mutex);
}

/* MESA_KK_EXPERIMENTAL=generic_as. Vulkan requires a GENERIC acceleration
 * structure's device address to be its buffer address, and vkd3d-proton
 * relies on it: D3D12 references structures by buffer address, in instance
 * descriptions and in shaders. That memory holds the structure itself, so the
 * resource ID a slot would hold lives in this open-addressing table instead:
 * a header (the mask), then {address, value} entries; key 0 is empty,
 * UINT64_MAX a removed entry. The value is the structure's descriptor value
 * (kk_acceleration_structure::descriptor): its slot address. Shaders (kk_as_resolve in the MSL) and
 * instance conversion (libkk_convert_instances) look an address up here
 * first, then read it as a slot. The hash and probe limit match theirs. */
static uint64_t
kk_as_map_hash(uint64_t addr)
{
   return ((addr >> 8) * 0x9E3779B97F4A7C15ull) & (KK_AS_MAP_ENTRIES - 1u);
}

static bool
kk_as_map_insert(struct kk_device *dev, uint64_t addr, uint64_t value)
{
   uint64_t *entries =
      (uint64_t *)((uint8_t *)dev->as_map.bo->cpu + KK_AS_MAP_HEADER_B);
   bool inserted = false;

   simple_mtx_lock(&dev->as_map.mutex);
   uint64_t i = kk_as_map_hash(addr);
   for (uint32_t n = 0u; n < KK_AS_MAP_PROBES; n++) {
      const uint64_t key = entries[2u * i];
      /* A structure created again at an address takes it over */
      if (key == 0u || key == UINT64_MAX || key == addr) {
         entries[2u * i + 1u] = value;
         /* The ID before the key, so a reader never sees a key without it */
         __atomic_store_n(&entries[2u * i], addr, __ATOMIC_RELEASE);
         inserted = true;
         break;
      }
      i = (i + 1u) & (KK_AS_MAP_ENTRIES - 1u);
   }
   simple_mtx_unlock(&dev->as_map.mutex);

   if (!inserted)
      mesa_logw_once("Crispier: acceleration structure address map full");
   return inserted;
}

static void
kk_as_map_remove(struct kk_device *dev, uint64_t addr, uint64_t value)
{
   uint64_t *entries =
      (uint64_t *)((uint8_t *)dev->as_map.bo->cpu + KK_AS_MAP_HEADER_B);

   simple_mtx_lock(&dev->as_map.mutex);
   uint64_t i = kk_as_map_hash(addr);
   for (uint32_t n = 0u; n < KK_AS_MAP_PROBES; n++) {
      const uint64_t key = entries[2u * i];
      if (key == 0u)
         break;
      /* Only its own entry: another structure may have taken the address */
      if (key == addr) {
         if (entries[2u * i + 1u] == value)
            __atomic_store_n(&entries[2u * i], UINT64_MAX, __ATOMIC_RELEASE);
         break;
      }
      i = (i + 1u) & (KK_AS_MAP_ENTRIES - 1u);
   }
   simple_mtx_unlock(&dev->as_map.mutex);
}

static uint64_t *
kk_as_slot_map(struct kk_device *dev, uint32_t slot, uint64_t *gpu_out)
{
   struct kk_bo *bo = *util_dynarray_element(
      &dev->as_slots.bos, struct kk_bo *, slot / KK_AS_SLOTS_PER_BO);
   uint32_t offset_B = (slot % KK_AS_SLOTS_PER_BO) * KK_AS_SLOT_STRIDE_B;

   if (gpu_out)
      *gpu_out = bo->gpu + offset_B;
   return (uint64_t *)((uint8_t *)bo->cpu + offset_B);
}

static VkResult
kk_as_slot_alloc(struct kk_device *dev, uint64_t resource_id,
                 uint32_t *slot_out, uint64_t *addr_out)
{
   VkResult result = VK_SUCCESS;
   uint32_t slot;

   simple_mtx_lock(&dev->as_slots.mutex);

   if (util_dynarray_num_elements(&dev->as_slots.free, uint32_t)) {
      slot = util_dynarray_pop(&dev->as_slots.free, uint32_t);
   } else {
      if (dev->as_slots.count % KK_AS_SLOTS_PER_BO == 0) {
         struct kk_bo *bo;
         result = kk_alloc_bo(dev, &dev->vk.base,
                              KK_AS_SLOTS_PER_BO * KK_AS_SLOT_STRIDE_B,
                              KK_AS_SLOT_STRIDE_B, &bo);
         if (result != VK_SUCCESS)
            goto out;
         kk_bo_set_label(bo, "acceleration structure slots");
         KK_RT_STATS_ADD(dev, KK_RT_STAT_SLOT_BOS, 1);
         KK_RT_STATS_ADD(dev, KK_RT_STAT_SLOT_BYTES, bo->size_B);
         util_dynarray_append(&dev->as_slots.bos, bo);
      }
      slot = dev->as_slots.count++;
   }

   uint64_t *slot_cpu = kk_as_slot_map(dev, slot, addr_out);
   slot_cpu[0] = resource_id;
   /* No instance SBT offset table and count yet */
   slot_cpu[1] = 0u;
   slot_cpu[2] = 0u;
   *slot_out = slot;

out:
   simple_mtx_unlock(&dev->as_slots.mutex);
   return result;
}

static void
kk_as_slot_free(struct kk_device *dev, uint32_t slot)
{
   simple_mtx_lock(&dev->as_slots.mutex);
   uint64_t *slot_cpu = kk_as_slot_map(dev, slot, NULL);
   slot_cpu[0] = 0u;
   slot_cpu[1] = 0u;
   slot_cpu[2] = 0u;
   util_dynarray_append(&dev->as_slots.free, slot);
   simple_mtx_unlock(&dev->as_slots.mutex);
}

/* Pool of private heaps for structures that can't be placed in their
 * buffer's memory */

#define KK_AS_CHUNK_SIZE_B (64ull * 1024 * 1024)
/* util_vma_heap doesn't hand out 0, so chunk offsets start here */
#define KK_AS_CHUNK_BASE MTL_AS_PLACEMENT_ALIGN_B

struct kk_as_chunk {
   struct kk_bo *bo;
   struct util_vma_heap vma;
   uint64_t used_B;
};

void
kk_device_init_as_pool(struct kk_device *dev)
{
   simple_mtx_init(&dev->as_pool.mutex, mtx_plain);
   simple_mtx_init(&dev->as_pool.back_mutex, mtx_plain);
   util_dynarray_init(&dev->as_pool.chunks, NULL);
   dev->as_pool.lazy = debug_get_bool_option("KK_AS_LAZY_POOL", true);

   dev->as_pool.refit_limit = debug_get_num_option("KK_RT_REFIT_LIMIT", 8);
   dev->as_pool.refit_min_prims =
      debug_get_num_option("KK_RT_REFIT_MIN_PRIMS", 2000);
   dev->as_pool.rebuild_fresh =
      debug_get_bool_option("KK_RT_REBUILD_FRESH", true);
   dev->as_pool.tlas_update_rebuild =
      debug_get_bool_option("KK_TLAS_UPDATE_REBUILD", false);
   dev->as_pool.null_instance_fix =
      debug_get_bool_option("KK_AS_NULL_INSTANCE_FIX", false);
   dev->as_pool.compact_updatable =
      debug_get_bool_option("KK_RT_COMPACT_UPDATABLE", false);

   simple_mtx_init(&dev->rt_log.mutex, mtx_plain);
   util_dynarray_init(&dev->rt_log.retired, NULL);
   dev->rt_log.enabled = debug_get_bool_option("KK_RT_LOG", false) &&
                         kk_alloc_bo(dev, &dev->vk.base,
                                     KK_RT_LOG_COUNTERS * sizeof(uint32_t), 0,
                                     &dev->rt_log.counters) == VK_SUCCESS;
   if (dev->rt_log.enabled) {
      memset(dev->rt_log.counters->cpu, 0,
             KK_RT_LOG_COUNTERS * sizeof(uint32_t));
      fprintf(stderr,
              "[kk] rt-log: on; KK_TLAS_UPDATE_REBUILD=%d "
              "KK_AS_NULL_INSTANCE_FIX=%d "
              "KK_RT_REFIT_MIN_PRIMS=%" PRId64 " KK_RT_REFIT_LIMIT=%" PRId64 "\n",
              dev->as_pool.tlas_update_rebuild, dev->as_pool.null_instance_fix,
              dev->as_pool.refit_min_prims, dev->as_pool.refit_limit);
   }
}

static void
kk_as_chunk_destroy(struct kk_device *dev, struct kk_as_chunk *chunk)
{
   KK_RT_STATS_ADD(dev, KK_RT_STAT_POOL_CHUNKS, (uint64_t)-1);
   KK_RT_STATS_ADD(dev, KK_RT_STAT_POOL_BYTES, -chunk->bo->size_B);
   util_vma_heap_finish(&chunk->vma);
   kk_destroy_bo(dev, chunk->bo);
   free(chunk);
}

void
kk_device_finish_as_pool(struct kk_device *dev)
{
   kk_as_retire_collect(dev, true);
   if (dev->rt_log.enabled)
      kk_rt_log_report(dev, "device destroyed");
   if (dev->rt_log.counters)
      kk_destroy_bo(dev, dev->rt_log.counters);
   dev->rt_log.counters = NULL;
   dev->rt_log.enabled = false;
   util_dynarray_foreach(&dev->rt_log.retired, struct kk_bo *, bo)
      kk_destroy_bo(dev, *bo);
   util_dynarray_fini(&dev->rt_log.retired);
   simple_mtx_destroy(&dev->rt_log.mutex);

   util_dynarray_foreach(&dev->as_pool.chunks, struct kk_as_chunk *, chunk)
      kk_as_chunk_destroy(dev, *chunk);
   util_dynarray_fini(&dev->as_pool.chunks);
   simple_mtx_destroy(&dev->as_pool.back_mutex);
   simple_mtx_destroy(&dev->as_pool.mutex);
}

/* What a structure's pooled memory was before kk_as_back replaced it */
struct kk_as_backing {
   mtl_acceleration_structure *mtl_handle;
   struct kk_as_chunk *chunk;
   uint64_t chunk_offset;
   uint64_t size_B;
};

/* When the GPU work that may use something was submitted */
struct kk_as_stamp {
   uint64_t time_ns;
   uint32_t commits[1 + KK_MAX_EXTRA_QUEUES];
};

struct kk_as_spare {
   struct kk_as_backing backing;
   struct kk_as_stamp stamp;
   bool confirmed; /* see kk_as_left_idle */
};

/* Gives the structure a Metal structure of bytes_B in the pool */
static VkResult
kk_as_pool_alloc(struct kk_device *dev, struct kk_acceleration_structure *as,
                 uint64_t bytes_B)
{
   const uint64_t size_B = align64(MAX2(bytes_B, 1u), MTL_AS_PLACEMENT_ALIGN_B);
   struct kk_as_chunk *chunk = NULL;
   uint64_t addr = 0;

   simple_mtx_lock(&dev->as_pool.mutex);

   util_dynarray_foreach(&dev->as_pool.chunks, struct kk_as_chunk *, c) {
      addr = util_vma_heap_alloc(&(*c)->vma, size_B, MTL_AS_PLACEMENT_ALIGN_B);
      if (addr) {
         chunk = *c;
         break;
      }
   }

   if (!chunk) {
      chunk = calloc(1, sizeof(*chunk));
      if (!chunk) {
         simple_mtx_unlock(&dev->as_pool.mutex);
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      }

      VkResult result =
         kk_alloc_private_bo(dev, &dev->vk.base,
                             MAX2(KK_AS_CHUNK_SIZE_B, size_B), &chunk->bo);
      if (result != VK_SUCCESS) {
         free(chunk);
         simple_mtx_unlock(&dev->as_pool.mutex);
         return result;
      }
      kk_bo_set_label(chunk->bo, "acceleration structure pool");
      util_vma_heap_init(&chunk->vma, KK_AS_CHUNK_BASE, chunk->bo->size_B);
      util_dynarray_append(&dev->as_pool.chunks, chunk);
      KK_RT_STATS_ADD(dev, KK_RT_STAT_POOL_CHUNKS, 1);
      KK_RT_STATS_ADD(dev, KK_RT_STAT_POOL_BYTES, chunk->bo->size_B);

      addr = util_vma_heap_alloc(&chunk->vma, size_B, MTL_AS_PLACEMENT_ALIGN_B);
      assert(addr);
   }

   chunk->used_B += size_B;
   simple_mtx_unlock(&dev->as_pool.mutex);

   as->chunk = chunk;
   as->chunk_offset = addr - KK_AS_CHUNK_BASE;
   as->pool_size_B = size_B;
   as->mtl_handle = mtl_heap_new_acceleration_structure(
      chunk->bo->mtl_handle, bytes_B, as->chunk_offset);
   return as->mtl_handle ? VK_SUCCESS
                         : vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

static void
kk_as_pool_free_range(struct kk_device *dev, struct kk_as_chunk *chunk,
                      uint64_t chunk_offset, uint64_t size_B)
{
   simple_mtx_lock(&dev->as_pool.mutex);
   util_vma_heap_free(&chunk->vma, chunk_offset + KK_AS_CHUNK_BASE, size_B);
   chunk->used_B -= size_B;

   /* Keep the first chunk for the next structures; let others go once
    * empty, e.g. when a level unloads */
   if (!chunk->used_B &&
       *util_dynarray_element(&dev->as_pool.chunks, struct kk_as_chunk *, 0) !=
          chunk) {
      util_dynarray_delete_unordered(&dev->as_pool.chunks, struct kk_as_chunk *,
                                     chunk);
      kk_as_chunk_destroy(dev, chunk);
   }
   simple_mtx_unlock(&dev->as_pool.mutex);
}

static void
kk_as_pool_free(struct kk_device *dev, struct kk_acceleration_structure *as)
{
   kk_as_pool_free_range(dev, as->chunk, as->chunk_offset, as->pool_size_B);
   as->chunk = NULL;
}

static void
kk_as_backing_free(struct kk_device *dev, const struct kk_as_backing *backing)
{
   mtl_release(backing->mtl_handle);
   if (backing->chunk)
      kk_as_pool_free_range(dev, backing->chunk, backing->chunk_offset,
                            backing->size_B);
}

/* Places the structure in its buffer's memory if that's private and the
 * offset is aligned for Metal */
static bool
kk_as_place(struct kk_acceleration_structure *as,
            const struct kk_buffer *buffer)
{
   if (!buffer || !buffer->bo || !buffer->bo->private_heap)
      return false;

   const uint64_t offset_B = buffer->bo_offset + as->vk.offset;
   if (offset_B % MTL_AS_PLACEMENT_ALIGN_B ||
       offset_B + as->vk.size > buffer->bo->size_B)
      return false;

   as->mtl_handle = mtl_heap_new_acceleration_structure(
      buffer->bo->mtl_handle, as->vk.size, offset_B);
   return as->mtl_handle != NULL;
}

/* KK_AS_NULL_INSTANCE_FIX */

void
kk_device_init_as_null(struct kk_device *dev)
{
   if (!dev->as_pool.null_instance_fix)
      return;

   struct kk_bo *vertices = NULL, *scratch = NULL;
   struct kk_acceleration_structure *as = calloc(1, sizeof(*as));
   if (!as || kk_alloc_bo(dev, &dev->vk.base, 256u, 16u, &vertices) != VK_SUCCESS)
      goto fail;
   /* A bottom-level structure instances reference by resource ID only: no
    * slot, so no instance SBT offset table either (the TLAS conversion still
    * writes the referencing instance's SBT offset to the TLAS's table) */
   util_dynarray_init(&as->sbt_bos, NULL);

   /* A small triangle at the origin; instances that use it have mask 0 and
    * an identity transform, so it only gives the build a valid structure */
   static const float tri[9] = {0.0f, 0.0f, 0.0f, 1e-3f, 0.0f, 0.0f,
                                0.0f, 1e-3f, 0.0f};
   memset(vertices->cpu, 0, 256u);
   memcpy(vertices->cpu, tri, sizeof(tri));

   struct mtl_acceleration_structure_geometry geometry = {
      .kind = MTL_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES,
      .opaque = true,
      .primitive_count = 1u,
      .vertex_addr = vertices->gpu,
      .vertex_size_B = sizeof(tri),
      .vertex_stride_B = 3u * sizeof(float),
      .vertex_format = 30u, /* MTLAttributeFormatFloat3 */
      .index_size_B = 4u,
   };
   struct mtl_acceleration_structure_desc desc = {
      .usage = MTL_ACCELERATION_STRUCTURE_USAGE_NONE,
      .geometry_count = 1u,
      .geometries = &geometry,
   };
   struct mtl_acceleration_structure_sizes sizes;
   mtl_acceleration_structure_get_sizes(dev->mtl_handle, &desc, &sizes);

   as->vk.size = align64(sizes.acceleration_structure_size_B,
                         MTL_AS_PLACEMENT_ALIGN_B);
   if (kk_as_pool_alloc(dev, as, as->vk.size) != VK_SUCCESS)
      goto fail;
   if (kk_alloc_bo(dev, &dev->vk.base,
                   MAX2(align64(sizes.build_scratch_size_B, KK_AS_SCRATCH_ALIGNMENT),
                        KK_AS_SCRATCH_ALIGNMENT),
                   KK_AS_SCRATCH_ALIGNMENT, &scratch) != VK_SUCCESS)
      goto fail;

   kk_device_make_resources_resident(dev);
   if (!mtl_build_acceleration_structure_sync(dev->mtl_handle,
                                              dev->residency_set.handle,
                                              as->mtl_handle, &desc,
                                              scratch->gpu)) {
      /* It may still be running: leave the scratch and the structure */
      fprintf(stderr, "[kk] KK_AS_NULL_INSTANCE_FIX: the null structure's "
                      "build failed; the fix is off\n");
      return;
   }
   kk_destroy_bo(dev, scratch);

   as->resource_id = mtl_acceleration_structure_get_resource_id(as->mtl_handle);
   as->descriptor = as->resource_id;
   dev->as_null.as = as;
   dev->as_null.vertices = vertices;
   dev->as_null.resource_id = as->resource_id;
   if (dev->rt_log.enabled)
      fprintf(stderr, "[kk] rt-log: null instance structure built, resource ID "
                      "0x%" PRIx64 "\n", as->resource_id);
   return;

fail:
   fprintf(stderr, "[kk] KK_AS_NULL_INSTANCE_FIX: out of memory for the null "
                   "structure; the fix is off\n");
   if (scratch)
      kk_destroy_bo(dev, scratch);
   if (as && as->mtl_handle)
      mtl_release(as->mtl_handle);
   if (as && as->chunk)
      kk_as_pool_free(dev, as);
   free(as);
   if (vertices)
      kk_destroy_bo(dev, vertices);
}

void
kk_device_finish_as_null(struct kk_device *dev)
{
   struct kk_acceleration_structure *as = dev->as_null.as;
   if (as) {
      mtl_release(as->mtl_handle);
      kk_as_pool_free(dev, as);
      free(as);
   }
   if (dev->as_null.vertices)
      kk_destroy_bo(dev, dev->as_null.vertices);
   dev->as_null.as = NULL;
   dev->as_null.vertices = NULL;
   dev->as_null.resource_id = 0u;
}

/* KK_RT_LOG */

static void
kk_rt_log_build_flags(VkBuildAccelerationStructureFlagsKHR flags, char *buf,
                      size_t size)
{
   static const struct {
      VkBuildAccelerationStructureFlagsKHR bit;
      const char *name;
   } names[] = {
      {VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR, "ALLOW_UPDATE"},
      {VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR, "ALLOW_COMPACTION"},
      {VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, "PREFER_FAST_TRACE"},
      {VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, "PREFER_FAST_BUILD"},
      {VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR, "LOW_MEMORY"},
   };
   size_t n = 0;
   buf[0] = '\0';
   VkBuildAccelerationStructureFlagsKHR rest = flags;
   for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
      if (!(flags & names[i].bit))
         continue;
      rest &= ~names[i].bit;
      n += snprintf(buf + n, n < size ? size - n : 0, "%s%s", n ? "|" : "",
                    names[i].name);
   }
   if (rest)
      n += snprintf(buf + n, n < size ? size - n : 0, "%s0x%x", n ? "|" : "",
                    (unsigned)rest);
   if (!n)
      snprintf(buf, size, "none");
}

/* True the first time this kind of build is seen */
static bool
kk_rt_log_first(struct kk_device *dev, uint64_t key)
{
   bool first = true;
   simple_mtx_lock(&dev->rt_log.mutex);
   for (uint32_t i = 0; i < dev->rt_log.key_count; i++) {
      if (dev->rt_log.keys[i] == key) {
         first = false;
         break;
      }
   }
   if (first) {
      if (dev->rt_log.key_count < ARRAY_SIZE(dev->rt_log.keys))
         dev->rt_log.keys[dev->rt_log.key_count++] = key;
      else
         first = false;
   }
   simple_mtx_unlock(&dev->rt_log.mutex);
   return first;
}

static void
kk_rt_log_report_locked(struct kk_device *dev, const char *reason)
{
   const uint32_t *c = dev->rt_log.counters->cpu;
   uint32_t v[KK_RT_LOG_COUNTERS];
   for (uint32_t i = 0; i < KK_RT_LOG_COUNTERS; i++) {
      v[i] = p_atomic_read(&c[i]);
      dev->rt_log.printed[i] = v[i];
   }
   fprintf(stderr,
           "[kk] rt-log (%s): TLAS builds %u, updates %u (%u built instead of "
           "refit, %u with no earlier build to compare) | instances converted "
           "%u: null reference %u, reference to resource ID 0 %u, reference "
           "outside slot memory %u, non-finite transform %u, null fixed %u | "
           "updates vs the last build: BLAS changed %u, mask/options changed %u "
           "| vkCmdSetEvent2 %u, vkCmdWaitEvents2 %u, vkCmdResetEvent2 %u\n",
           reason, p_atomic_read(&dev->rt_log.tlas_builds),
           p_atomic_read(&dev->rt_log.tlas_updates),
           p_atomic_read(&dev->rt_log.tlas_updates_rebuilt),
           p_atomic_read(&dev->rt_log.tlas_updates_unknown_prev),
           v[KK_RT_LOG_INSTANCES], v[KK_RT_LOG_NULL_REF], v[KK_RT_LOG_ZERO_ID],
           v[KK_RT_LOG_UNKNOWN_REF], v[KK_RT_LOG_NONFINITE],
           v[KK_RT_LOG_NULL_FIXED], v[KK_RT_LOG_UPDATE_ID_CHANGED],
           v[KK_RT_LOG_UPDATE_MASK_CHANGED],
           p_atomic_read(&dev->rt_log.set_events),
           p_atomic_read(&dev->rt_log.wait_events),
           p_atomic_read(&dev->rt_log.reset_events));
}

void
kk_rt_log_report(struct kk_device *dev, const char *reason)
{
   if (!dev->rt_log.enabled)
      return;
   simple_mtx_lock(&dev->rt_log.mutex);
   kk_rt_log_report_locked(dev, reason);
   simple_mtx_unlock(&dev->rt_log.mutex);
}

/* Every 2 s at most, while the anomaly counters change: what the GPU counted
 * so far (from earlier frames' conversions) */
static void
kk_rt_log_poll(struct kk_device *dev)
{
   const double now = kk_host_s();
   if (now - dev->rt_log.last_report_s < 2.0)
      return;
   simple_mtx_lock(&dev->rt_log.mutex);
   const uint32_t *c = dev->rt_log.counters->cpu;
   bool changed = false;
   for (uint32_t i = 1; i < KK_RT_LOG_COUNTERS; i++)
      changed |= p_atomic_read(&c[i]) != dev->rt_log.printed[i];
   if (now - dev->rt_log.last_report_s >= 2.0 && changed &&
       dev->rt_log.reports < 64u) {
      dev->rt_log.reports++;
      dev->rt_log.last_report_s = now;
      kk_rt_log_report_locked(dev, "counters changed");
   }
   simple_mtx_unlock(&dev->rt_log.mutex);
}

void
kk_rt_log_event(struct kk_device *dev, const char *what, uint32_t count,
                const VkDependencyInfo *deps)
{
   uint32_t *counter = !strcmp(what, "vkCmdSetEvent2")    ? &dev->rt_log.set_events
                       : !strcmp(what, "vkCmdWaitEvents2") ? &dev->rt_log.wait_events
                                                           : &dev->rt_log.reset_events;
   const uint32_t n = p_atomic_inc_return(counter);
   if (n > 8u)
      return;

   VkPipelineStageFlags2 src_stages = 0, dst_stages = 0;
   VkAccessFlags2 src_access = 0, dst_access = 0;
   uint32_t memory = 0, buffers = 0, images = 0;
   for (uint32_t d = 0; deps && d < count; d++) {
      const VkDependencyInfo *dep = &deps[d];
      for (uint32_t i = 0; i < dep->memoryBarrierCount; i++) {
         src_stages |= dep->pMemoryBarriers[i].srcStageMask;
         dst_stages |= dep->pMemoryBarriers[i].dstStageMask;
         src_access |= dep->pMemoryBarriers[i].srcAccessMask;
         dst_access |= dep->pMemoryBarriers[i].dstAccessMask;
      }
      for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) {
         src_stages |= dep->pBufferMemoryBarriers[i].srcStageMask;
         dst_stages |= dep->pBufferMemoryBarriers[i].dstStageMask;
         src_access |= dep->pBufferMemoryBarriers[i].srcAccessMask;
         dst_access |= dep->pBufferMemoryBarriers[i].dstAccessMask;
      }
      for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
         src_stages |= dep->pImageMemoryBarriers[i].srcStageMask;
         dst_stages |= dep->pImageMemoryBarriers[i].dstStageMask;
         src_access |= dep->pImageMemoryBarriers[i].srcAccessMask;
         dst_access |= dep->pImageMemoryBarriers[i].dstAccessMask;
      }
      memory += dep->memoryBarrierCount;
      buffers += dep->bufferMemoryBarrierCount;
      images += dep->imageMemoryBarrierCount;
   }
   fprintf(stderr,
           "[kk] rt-log: %s #%u: %u events/dependencies, barriers %u memory %u "
           "buffer %u image, src stages 0x%" PRIx64 " access 0x%" PRIx64
           ", dst stages 0x%" PRIx64 " access 0x%" PRIx64 "%s\n",
           what, n, count, memory, buffers, images, (uint64_t)src_stages,
           (uint64_t)src_access, (uint64_t)dst_stages, (uint64_t)dst_access,
           !strcmp(what, "vkCmdWaitEvents2")
              ? " (applied as a barrier)"
              : "");
}

/* KK_RT_LOG: where a top-level conversion compares and stores the instances'
 * structures. The last build's are kept per destination; an update compares
 * with its source's. */
static void
kk_rt_log_tlas(struct kk_cmd_buffer *cmd,
               struct kk_acceleration_structure *src,
               struct kk_acceleration_structure *dst, uint32_t count,
               bool update, bool rebuild, uint64_t *prev_in,
               uint64_t *prev_out, uint64_t *slot_lo, uint64_t *slot_hi)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   simple_mtx_lock(&dev->as_slots.mutex);
   uint64_t lo = UINT64_MAX, hi = 0;
   util_dynarray_foreach(&dev->as_slots.bos, struct kk_bo *, bo) {
      lo = MIN2(lo, (*bo)->gpu);
      hi = MAX2(hi, (*bo)->gpu + (*bo)->size_B);
   }
   simple_mtx_unlock(&dev->as_slots.mutex);
   *slot_lo = lo == UINT64_MAX ? 0 : lo;
   *slot_hi = hi;

   simple_mtx_lock(&dev->rt_log.mutex);
   if (update) {
      p_atomic_inc(&dev->rt_log.tlas_updates);
      if (rebuild)
         p_atomic_inc(&dev->rt_log.tlas_updates_rebuilt);
      if (src && src->log_prev && src->log_prev_valid &&
          src->log_prev_capacity >= count)
         *prev_in = src->log_prev->gpu;
      else
         p_atomic_inc(&dev->rt_log.tlas_updates_unknown_prev);
   } else {
      p_atomic_inc(&dev->rt_log.tlas_builds);
   }
   /* A build, or an update built instead, is the new reference */
   if ((!update || rebuild) && dst) {
      if (!dst->log_prev || dst->log_prev_capacity < count) {
         /* An older buffer may still be read by work in flight */
         if (dst->log_prev)
            util_dynarray_append(&dev->rt_log.retired, dst->log_prev);
         dst->log_prev = NULL;
         dst->log_prev_capacity = 0;
         if (kk_alloc_bo(dev, &dev->vk.base, MAX2(count, 1u) * 16ull, 16u,
                         &dst->log_prev) == VK_SUCCESS)
            dst->log_prev_capacity = MAX2(count, 1u);
      }
      if (dst->log_prev) {
         *prev_out = dst->log_prev->gpu;
         dst->log_prev_valid = true;
      }
   }
   simple_mtx_unlock(&dev->rt_log.mutex);
}

/* Objects */

static void
kk_as_release(struct kk_device *dev, struct kk_acceleration_structure *as)
{
   if (as->generic_addr)
      kk_as_map_remove(dev, as->generic_addr, as->descriptor);
   if (as->slot_addr)
      kk_as_slot_free(dev, as->slot);

   util_dynarray_foreach(&as->sbt_bos, struct kk_bo *, bo)
      kk_destroy_bo(dev, *bo);
   util_dynarray_fini(&as->sbt_bos);

   if (as->mtl_handle) {
      mtl_release(as->mtl_handle);
      KK_RT_STATS_ADD(dev, as->placed ? KK_RT_STAT_AS_PLACED_DESTROYED
                                      : KK_RT_STAT_AS_POOLED_DESTROYED,
                      1);
   }
   if (as->chunk)
      kk_as_pool_free(dev, as);
   if (as->home_handle)
      mtl_release(as->home_handle);
   util_dynarray_foreach(&as->retired, struct kk_as_backing, old) {
      mtl_release(old->mtl_handle);
      kk_as_pool_free_range(dev, old->chunk, old->chunk_offset, old->size_B);
   }
   util_dynarray_fini(&as->retired);
   util_dynarray_foreach(&as->spares, struct kk_as_spare, spare)
      kk_as_backing_free(dev, &spare->backing);
   util_dynarray_fini(&as->spares);
   if (as->log_prev)
      kk_destroy_bo(dev, as->log_prev);
}

static void
kk_as_destroy(struct kk_device *dev, struct kk_acceleration_structure *as,
              const VkAllocationCallbacks *pAllocator)
{
   kk_as_release(dev, as);
   vk_object_free(&dev->vk, pAllocator, as);
}

/* Destroyed structures keep their slot and Metal structure until the work
 * submitted before the destroy is done. On other drivers a structure is only
 * the memory it is in, so nothing happens when an app destroys one a frame
 * too early; here the slot a running trace reads would be cleared and the
 * Metal structure it goes through released, and Metal 4 command buffers
 * retain nothing. The minimum age covers submits still on their way to
 * Metal. KK_AS_RETIRE_MS sets it (default 250; 0 releases at once). */
struct kk_as_retired {
   struct list_head link;
   struct kk_acceleration_structure as;
   struct kk_as_stamp stamp;
};

static struct kk_queue *
kk_as_retire_queue(struct kk_device *dev, uint32_t i)
{
   if (i == 0)
      return dev->has_queue ? &dev->queue : NULL;
   return i <= dev->extra_queue_count ? &dev->extra_queues[i - 1] : NULL;
}

static struct kk_as_stamp
kk_as_stamp_now(struct kk_device *dev)
{
   struct kk_as_stamp stamp = {.time_ns = os_time_get_nano()};
   for (uint32_t i = 0; i < ARRAY_SIZE(stamp.commits); i++) {
      struct kk_queue *queue = kk_as_retire_queue(dev, i);
      stamp.commits[i] = queue ? p_atomic_read(&queue->commits) : 0u;
   }
   return stamp;
}

static bool
kk_as_stamp_idle(struct kk_device *dev, const struct kk_as_stamp *stamp,
                 uint64_t now_ns)
{
   if (now_ns - stamp->time_ns < dev->as_retire.min_age_ns)
      return false;
   for (uint32_t i = 0; i < ARRAY_SIZE(stamp->commits); i++) {
      struct kk_queue *queue = kk_as_retire_queue(dev, i);
      if (!queue)
         continue;
      /* Pending first: a commit in between only makes this wait longer */
      const uint32_t pending = p_atomic_read(&queue->feedback_pending);
      const uint32_t commits = p_atomic_read(&queue->commits);
      if (pending && (int32_t)(commits - pending - stamp->commits[i]) < 0)
         return false;
   }
   return true;
}

/* Whether the GPU is done with memory a structure left at stamp. Unlike with
 * a structure the app destroyed, commands recorded before the move may be
 * submitted after it (a trace through a top-level structure of the frame
 * before). They are by the time the stamp has aged, so what was submitted
 * until then has to be done too. */
static bool
kk_as_left_idle(struct kk_device *dev, struct kk_as_stamp *stamp,
                bool *confirmed, uint64_t now_ns)
{
   if (now_ns - stamp->time_ns < MAX2(dev->as_retire.min_age_ns, 250000000ull))
      return false;
   if (!*confirmed) {
      const uint64_t time_ns = stamp->time_ns;
      *stamp = kk_as_stamp_now(dev);
      stamp->time_ns = time_ns;
      *confirmed = true;
   }
   return kk_as_stamp_idle(dev, stamp, now_ns);
}

void
kk_as_retire_collect(struct kk_device *dev, bool all)
{
   if (!p_atomic_read(&dev->as_retire.count))
      return;

   struct list_head done;
   list_inithead(&done);
   const uint64_t now_ns = os_time_get_nano();
   simple_mtx_lock(&dev->as_retire.mutex);
   list_for_each_entry_safe(struct kk_as_retired, r, &dev->as_retire.list,
                            link) {
      if (!all && !kk_as_stamp_idle(dev, &r->stamp, now_ns))
         break;
      list_del(&r->link);
      list_addtail(&r->link, &done);
      p_atomic_dec(&dev->as_retire.count);
   }
   simple_mtx_unlock(&dev->as_retire.mutex);

   list_for_each_entry_safe(struct kk_as_retired, r, &done, link) {
      kk_as_release(dev, &r->as);
      free(r);
   }
}

static bool
kk_as_retire(struct kk_device *dev, const struct kk_acceleration_structure *as)
{
   struct kk_as_retired *r =
      dev->as_retire.enabled ? malloc(sizeof(*r)) : NULL;
   if (!r)
      return false;

   r->as = *as;
   r->stamp = kk_as_stamp_now(dev);
   simple_mtx_lock(&dev->as_retire.mutex);
   list_addtail(&r->link, &dev->as_retire.list);
   const uint32_t count = p_atomic_inc_return(&dev->as_retire.count);
   if (count > dev->as_retire.peak) {
      dev->as_retire.peak = count;
      if (unlikely(dev->rt_stats) && util_is_power_of_two_nonzero(count))
         fprintf(stderr, "[kk] rt: %u destroyed structures wait for the GPU\n",
                 count);
   }
   simple_mtx_unlock(&dev->as_retire.mutex);
   return true;
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_CreateAccelerationStructureKHR(
   VkDevice _device, const VkAccelerationStructureCreateInfoKHR *pCreateInfo,
   const VkAllocationCallbacks *pAllocator,
   VkAccelerationStructureKHR *pAccelerationStructure)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   VK_FROM_HANDLE(vk_buffer, buffer, pCreateInfo->buffer);

   struct kk_acceleration_structure *as =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*as),
                       VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR);
   if (!as)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   util_dynarray_init(&as->sbt_bos, NULL);
   util_dynarray_init(&as->retired, NULL);
   util_dynarray_init(&as->spares, NULL);
   as->vk.buffer = buffer;
   as->vk.offset = pCreateInfo->offset;
   as->vk.size = pCreateInfo->size;
   as->generic =
      pCreateInfo->type == VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR;

   as->placed = kk_as_place(as, container_of(buffer, struct kk_buffer, vk));
   if (!as->placed) {
      /* KK_RT_STATS: why the first ones couldn't be placed, and what they
       * declare (vkd3d-proton declares the rest of the buffer) */
      if (unlikely(dev->rt_stats) &&
          p_atomic_inc_return(&dev->as_pool.pooled_logged) <= 16) {
         const struct kk_buffer *b = container_of(buffer, struct kk_buffer, vk);
         fprintf(stderr,
                 "[kk] rt: structure pooled, not placed: %s; declares %" PRIu64
                 " B at offset %" PRIu64 " of a %" PRIu64
                 " B buffer (memory offset %" PRIu64 " of %" PRIu64 " B), type %d\n",
                 !b || !b->bo ? "buffer without memory"
                 : !b->bo->private_heap ? "the buffer's memory isn't private"
                 : (b->bo_offset + as->vk.offset) % MTL_AS_PLACEMENT_ALIGN_B
                    ? "offset not a multiple of 16 KiB"
                    : "Metal refused the placement or it overruns the memory",
                 (uint64_t)as->vk.size, (uint64_t)as->vk.offset,
                 buffer ? (uint64_t)buffer->size : 0,
                 b && b->bo ? (uint64_t)b->bo_offset : 0,
                 b && b->bo ? (uint64_t)b->bo->size_B : 0, (int)pCreateInfo->type);
      }
      /* GENERIC (vkd3d-proton): the size is the rest of the buffer, so the
       * pool memory waits for the first build or copy (kk_as_back) */
      as->lazy = dev->as_pool.lazy && as->generic;
      if (!as->lazy) {
         VkResult result = kk_as_pool_alloc(dev, as, as->vk.size);
         if (result != VK_SUCCESS) {
            kk_as_destroy(dev, as, pAllocator);
            return result;
         }
      }
   }
   KK_RT_STATS_ADD(dev, as->placed ? KK_RT_STAT_AS_PLACED_CREATED
                                   : KK_RT_STAT_AS_POOLED_CREATED,
                   1);

   /* 0 until a lazily sized structure is first built */
   as->resource_id =
      as->mtl_handle ? mtl_acceleration_structure_get_resource_id(as->mtl_handle)
                     : 0u;

   VkResult result =
      kk_as_slot_alloc(dev, as->resource_id, &as->slot, &as->slot_addr);
   if (result != VK_SUCCESS) {
      kk_as_destroy(dev, as, pAllocator);
      return result;
   }
   as->descriptor = as->slot_addr;

   /* GENERIC: addressed by buffer address (see kk_as_map_insert) */
   if (dev->as_map.bo &&
       pCreateInfo->type == VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR) {
      const uint64_t addr = vk_buffer_address(buffer, pCreateInfo->offset);
      if (addr && kk_as_map_insert(dev, addr, as->descriptor))
         as->generic_addr = addr;
   }

   *pAccelerationStructure = kk_acceleration_structure_to_handle(as);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
kk_DestroyAccelerationStructureKHR(
   VkDevice _device, VkAccelerationStructureKHR accelerationStructure,
   const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   VK_FROM_HANDLE(kk_acceleration_structure, as, accelerationStructure);

   if (!as)
      return;

   if (kk_as_retire(dev, as))
      vk_object_free(&dev->vk, pAllocator, as);
   else
      kk_as_destroy(dev, as, pAllocator);
   kk_as_retire_collect(dev, false);
}

VKAPI_ATTR VkDeviceAddress VKAPI_CALL
kk_GetAccelerationStructureDeviceAddressKHR(
   VkDevice device, const VkAccelerationStructureDeviceAddressInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_acceleration_structure, as, pInfo->accelerationStructure);
   return as->generic_addr ? as->generic_addr : as->slot_addr;
}

/* Build descriptions */

static uint32_t
kk_as_vertex_format(VkFormat format)
{
   /* MTLAttributeFormat values */
   switch (format) {
   case VK_FORMAT_R32G32_SFLOAT:
      return 29; /* Float2 */
   case VK_FORMAT_R32G32B32_SFLOAT:
      return 30; /* Float3 */
   case VK_FORMAT_R32G32B32A32_SFLOAT:
      return 31; /* Float4 */
   case VK_FORMAT_R16G16_SFLOAT:
      return 25; /* Half2 */
   case VK_FORMAT_R16G16B16_SFLOAT:
      return 26; /* Half3 */
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      return 27; /* Half4 */
   case VK_FORMAT_R16G16_SNORM:
      return 22; /* Short2Normalized */
   case VK_FORMAT_R16G16B16A16_SNORM:
      return 24; /* Short4Normalized */
   case VK_FORMAT_R16G16_UNORM:
      return 19; /* UShort2Normalized */
   case VK_FORMAT_R16G16B16A16_UNORM:
      return 21; /* UShort4Normalized */
   case VK_FORMAT_R8G8_SNORM:
      return 10; /* Char2Normalized */
   case VK_FORMAT_R8G8B8A8_SNORM:
      return 12; /* Char4Normalized */
   case VK_FORMAT_R8G8_UNORM:
      return 7; /* UChar2Normalized */
   case VK_FORMAT_R8G8B8A8_UNORM:
      return 9; /* UChar4Normalized */
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return 41; /* UInt1010102Normalized */
   default:
      return 0;
   }
}

bool
kk_acceleration_structure_vertex_format_supported(VkFormat format)
{
   return kk_as_vertex_format(format) != 0;
}

static enum mtl_acceleration_structure_usage
kk_as_usage(VkBuildAccelerationStructureFlagsKHR flags)
{
   enum mtl_acceleration_structure_usage usage =
      MTL_ACCELERATION_STRUCTURE_USAGE_NONE;

   if (flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR)
      usage |= MTL_ACCELERATION_STRUCTURE_USAGE_REFIT;
   if (flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR)
      usage |= MTL_ACCELERATION_STRUCTURE_USAGE_PREFER_FAST_BUILD;
   else if (flags & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR)
      usage |= MTL_ACCELERATION_STRUCTURE_USAGE_PREFER_FAST_INTERSECTION;
   if (flags & VK_BUILD_ACCELERATION_STRUCTURE_LOW_MEMORY_BIT_KHR)
      usage |= MTL_ACCELERATION_STRUCTURE_USAGE_MINIMIZE_MEMORY;

   return usage;
}

static const VkAccelerationStructureGeometryKHR *
kk_as_geometry(const VkAccelerationStructureBuildGeometryInfoKHR *info,
               uint32_t i)
{
   return info->pGeometries ? &info->pGeometries[i] : info->ppGeometries[i];
}

/* Bytes at the start of the scratch buffer that hold converted instances */
static uint64_t
kk_as_instance_area_size(uint32_t instance_count)
{
   return align64((uint64_t)instance_count * KK_MTL_INSTANCE_DESCRIPTOR_SIZE,
                  KK_AS_SCRATCH_ALIGNMENT);
}

/* Describes a build to Metal. With ranges NULL, only primitive counts from
 * max_counts are filled in, for size queries. */
static void
kk_as_fill_desc(const VkAccelerationStructureBuildGeometryInfoKHR *info,
                const VkAccelerationStructureBuildRangeInfoKHR *ranges,
                const uint32_t *max_counts,
                struct mtl_acceleration_structure_geometry *geometries,
                struct mtl_acceleration_structure_desc *desc)
{
   *desc = (struct mtl_acceleration_structure_desc){
      .usage = kk_as_usage(info->flags),
   };

   if (info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) {
      desc->is_instance = true;
      desc->instance_count =
         info->geometryCount ? (ranges ? ranges[0].primitiveCount
                                       : max_counts[0])
                             : 0;
      /* Even with no instances: Metal wants a real buffer, and reads none */
      if (ranges)
         desc->instance_addr = info->scratchData.deviceAddress;
      return;
   }

   desc->geometry_count = info->geometryCount;
   desc->geometries = geometries;

   for (uint32_t i = 0; i < info->geometryCount; i++) {
      const VkAccelerationStructureGeometryKHR *geo = kk_as_geometry(info, i);
      const VkAccelerationStructureBuildRangeInfoKHR *range =
         ranges ? &ranges[i] : NULL;
      struct mtl_acceleration_structure_geometry *out = &geometries[i];

      *out = (struct mtl_acceleration_structure_geometry){
         .opaque = geo->flags & VK_GEOMETRY_OPAQUE_BIT_KHR,
         .allow_duplicate_any_hit =
            !(geo->flags &
              VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR),
         .primitive_count = range ? range->primitiveCount : max_counts[i],
      };

      if (geo->geometryType == VK_GEOMETRY_TYPE_TRIANGLES_KHR) {
         const VkAccelerationStructureGeometryTrianglesDataKHR *tri =
            &geo->geometry.triangles;
         out->kind = MTL_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES;
         out->vertex_format = kk_as_vertex_format(tri->vertexFormat);
         out->vertex_stride_B = tri->vertexStride;
         out->index_size_B = tri->indexType == VK_INDEX_TYPE_UINT16 ? 2 : 4;

         if (!range)
            continue;

         /* Indices are relative to firstVertex, and Metal has no base vertex,
          * so the vertex buffer starts there. Without indices, primitiveOffset
          * is an offset into the vertex buffer. */
         const bool indexed = tri->indexType != VK_INDEX_TYPE_NONE_KHR;
         out->vertex_addr = tri->vertexData.deviceAddress +
                            (uint64_t)range->firstVertex * tri->vertexStride;
         if (indexed)
            out->index_addr =
               tri->indexData.deviceAddress + range->primitiveOffset;
         else
            out->vertex_addr += range->primitiveOffset;

         if (tri->transformData.deviceAddress)
            out->transform_addr =
               tri->transformData.deviceAddress + range->transformOffset;
      } else {
         assert(geo->geometryType == VK_GEOMETRY_TYPE_AABBS_KHR);
         const VkAccelerationStructureGeometryAabbsDataKHR *aabbs =
            &geo->geometry.aabbs;
         out->kind = MTL_ACCELERATION_STRUCTURE_GEOMETRY_BOUNDING_BOXES;
         out->aabb_stride_B = aabbs->stride;
         if (range)
            out->aabb_addr = aabbs->data.deviceAddress + range->primitiveOffset;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
kk_GetAccelerationStructureBuildSizesKHR(
   VkDevice _device, VkAccelerationStructureBuildTypeKHR buildType,
   const VkAccelerationStructureBuildGeometryInfoKHR *pBuildInfo,
   const uint32_t *pMaxPrimitiveCounts,
   VkAccelerationStructureBuildSizesInfoKHR *pSizeInfo)
{
   VK_FROM_HANDLE(kk_device, dev, _device);

   STACK_ARRAY(struct mtl_acceleration_structure_geometry, geometries,
               pBuildInfo->geometryCount);
   struct mtl_acceleration_structure_desc desc;
   kk_as_fill_desc(pBuildInfo, NULL, pMaxPrimitiveCounts, geometries, &desc);

   struct mtl_acceleration_structure_sizes sizes;
   mtl_acceleration_structure_get_sizes(dev->mtl_handle, &desc, &sizes);
   STACK_ARRAY_FINISH(geometries);

   const uint64_t instance_area_B = kk_as_instance_area_size(desc.instance_count);

   /* Multiples of the placement alignment, so structures packed one after
    * another stay placeable */
   pSizeInfo->accelerationStructureSize =
      align64(sizes.acceleration_structure_size_B, MTL_AS_PLACEMENT_ALIGN_B);
   pSizeInfo->buildScratchSize =
      instance_area_B +
      align64(sizes.build_scratch_size_B, KK_AS_SCRATCH_ALIGNMENT);
   /* Updates of bottom-level structures may be done as builds (see
    * kk_as_rebuild_instead), so they get build scratch too */
   uint64_t update_scratch_B = sizes.refit_scratch_size_B;
   if (pBuildInfo->type != VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR)
      update_scratch_B = MAX2(update_scratch_B, sizes.build_scratch_size_B);
   pSizeInfo->updateScratchSize =
      instance_area_B + align64(update_scratch_B, KK_AS_SCRATCH_ALIGNMENT);
}

/* Commands */

/* Whether to build a bottom-level structure the app asked to update. Metal's
 * refit keeps the tree built for the original geometry, so traversal slows
 * as geometry moves away from it, refit after refit; small structures build
 * about as fast as they refit. */
static bool
kk_as_rebuild_instead(
   struct kk_cmd_buffer *cmd,
   const VkAccelerationStructureBuildGeometryInfoKHR *info,
   const VkAccelerationStructureBuildRangeInfoKHR *ranges,
   const struct kk_acceleration_structure *src)
{
   const struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR)
      return false;

   enum kk_rt_stat reason;
   uint64_t primitives = 0;
   for (uint32_t g = 0; g < info->geometryCount; g++)
      primitives += ranges[g].primitiveCount;

   if (primitives < (uint64_t)dev->as_pool.refit_min_prims)
      reason = KK_RT_STAT_REBUILDS_SMALL;
   else if (dev->as_pool.refit_limit > 0 &&
            src->refits >= (uint32_t)dev->as_pool.refit_limit)
      reason = KK_RT_STAT_REBUILDS_REFIT_LIMIT;
   else
      return false;

   if (unlikely(dev->rt_stats))
      cmd->rt_stats.counts[reason]++;
   return true;
}

/* Usage for a bottom-level build of an updatable structure too small to be
 * refit (kk_as_rebuild_instead): every update of it is a new build, so it
 * gains nothing from Metal's refit layout, which Apple says can trace slower,
 * and it's built again soon, so a fast build beats a slow better one. Updates
 * keep the primitive counts of the build (Vulkan requires it), so a structure
 * built small is always rebuilt. */
static enum mtl_acceleration_structure_usage
kk_as_build_usage(struct kk_cmd_buffer *cmd,
                  const VkAccelerationStructureBuildGeometryInfoKHR *info,
                  const VkAccelerationStructureBuildRangeInfoKHR *ranges,
                  enum mtl_acceleration_structure_usage usage)
{
   const struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ||
       !(info->flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR))
      return usage;

   uint64_t primitives = 0;
   for (uint32_t g = 0; g < info->geometryCount; g++)
      primitives += ranges[g].primitiveCount;
   if (primitives >= (uint64_t)dev->as_pool.refit_min_prims)
      return usage;

   usage &= ~(MTL_ACCELERATION_STRUCTURE_USAGE_REFIT |
              MTL_ACCELERATION_STRUCTURE_USAGE_PREFER_FAST_INTERSECTION);
   return usage | MTL_ACCELERATION_STRUCTURE_USAGE_PREFER_FAST_BUILD;
}

static void
kk_as_count_builds(
   struct kk_cmd_buffer *cmd, uint32_t info_count,
   const VkAccelerationStructureBuildGeometryInfoKHR *infos,
   const VkAccelerationStructureBuildRangeInfoKHR *const *range_infos)
{
   uint64_t *counts = cmd->rt_stats.counts;

   for (uint32_t i = 0; i < info_count; i++) {
      const bool update =
         infos[i].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;

      uint64_t primitives = 0;
      for (uint32_t g = 0; g < infos[i].geometryCount; g++)
         primitives += range_infos[i][g].primitiveCount;

      if (infos[i].type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) {
         counts[update ? KK_RT_STAT_TLAS_UPDATES : KK_RT_STAT_TLAS_BUILDS]++;
         counts[update ? KK_RT_STAT_TLAS_UPDATE_INSTANCES
                       : KK_RT_STAT_TLAS_BUILD_INSTANCES] += primitives;
      } else {
         counts[update ? KK_RT_STAT_BLAS_UPDATES : KK_RT_STAT_BLAS_BUILDS]++;
         counts[update ? KK_RT_STAT_BLAS_UPDATE_PRIMS
                       : KK_RT_STAT_BLAS_BUILD_PRIMS] += primitives;
      }
   }
}

/* The instance SBT offset table for a top-level build or copy of count
 * instances (see kk_acceleration_structure::sbt_bos), 0 if it can't be
 * allocated: ray queries then read offset 0. */
static uint64_t
kk_as_sbt_table(struct kk_device *dev, struct kk_acceleration_structure *as,
                uint32_t count)
{
   uint64_t addr = 0u;

   simple_mtx_lock(&dev->as_slots.mutex);
   if (count > as->sbt_capacity) {
      const uint32_t capacity = MAX2(count, 2u * as->sbt_capacity);
      struct kk_bo *bo;
      if (kk_alloc_bo(dev, &dev->vk.base, (uint64_t)capacity * 4u, 256u,
                      &bo) == VK_SUCCESS) {
         kk_bo_set_label(bo, "instance SBT offsets");
         util_dynarray_append(&as->sbt_bos, bo);
         as->sbt_capacity = capacity;
      }
   }
   if (count <= as->sbt_capacity && as->sbt_capacity)
      addr = (util_dynarray_top(&as->sbt_bos, struct kk_bo *))->gpu;
   simple_mtx_unlock(&dev->as_slots.mutex);

   return addr;
}

/* The size of the Metal structure */
static uint64_t
kk_as_object_size(const struct kk_acceleration_structure *as)
{
   return as->lazy ? as->pool_size_B : as->vk.size;
}

/* Memory that holds a copy of the structure, or a refit of it */
static uint64_t
kk_as_content_size(const struct kk_acceleration_structure *as)
{
   const uint64_t object_B = kk_as_object_size(as);
   return as->content_size_B ? MIN2(as->content_size_B, object_B) : object_B;
}

/* Makes sure a lazily sized structure has room for need_B bytes, before a
 * build or copy into it is encoded. The first memory goes into the slot right
 * away: nothing valid has read the slot before the structure's first build.
 * A replacement goes into the slot in command order (a dispatch), since
 * instance conversions recorded or submitted earlier must still find the
 * structure they were built against; *replaced then tells the caller to fetch
 * its encoder again. Fields are updated as commands are recorded, like refits
 * and instance_count. */
static VkResult
kk_as_back(struct kk_cmd_buffer *cmd, struct kk_acceleration_structure *as,
           uint64_t need_B, bool *replaced)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   *replaced = false;
   if (!as->lazy || (as->mtl_handle && need_B <= as->pool_size_B))
      return VK_SUCCESS;

   simple_mtx_lock(&dev->as_pool.back_mutex);
   if (as->mtl_handle && need_B <= as->pool_size_B) {
      simple_mtx_unlock(&dev->as_pool.back_mutex);
      return VK_SUCCESS;
   }

   const struct kk_as_backing old = {
      .mtl_handle = as->mtl_handle,
      .chunk = as->chunk,
      .chunk_offset = as->chunk_offset,
      .size_B = as->pool_size_B,
   };
   as->mtl_handle = NULL;
   as->chunk = NULL;
   VkResult result = kk_as_pool_alloc(dev, as, need_B);
   if (result != VK_SUCCESS) {
      if (as->chunk)
         kk_as_pool_free(dev, as);
      as->mtl_handle = old.mtl_handle;
      as->chunk = old.chunk;
      as->chunk_offset = old.chunk_offset;
      as->pool_size_B = old.size_B;
      simple_mtx_unlock(&dev->as_pool.back_mutex);
      return result;
   }
   as->resource_id = mtl_acceleration_structure_get_resource_id(as->mtl_handle);

   if (!old.mtl_handle) {
      simple_mtx_lock(&dev->as_slots.mutex);
      kk_as_slot_map(dev, as->slot, NULL)[0] = as->resource_id;
      simple_mtx_unlock(&dev->as_slots.mutex);
   } else {
      util_dynarray_append(&as->retired, old);
   }
   simple_mtx_unlock(&dev->as_pool.back_mutex);

   if (old.mtl_handle) {
      if (p_atomic_inc_return(&dev->as_pool.regrown) <= 4)
         fprintf(stderr,
                 "[kk] rt: a structure's pool memory grew from %" PRIu64
                 " to %" PRIu64 " B (a larger build at the same address)\n",
                 old.size_B, as->pool_size_B);
      const uint8_t reason = kk_split_reason_push(cmd, KK_DRAW_STAT_SPLIT_RT);
      libkk_write_u64(cmd, kk_grid_1d(1), false, as->slot_addr,
                      as->resource_id);
      kk_split_reason_pop(cmd, reason);
      mtl_barrier_after_encoder_stages(
         cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT), MTL_STAGE_DISPATCH,
         MTL_STAGE_DISPATCH | MTL_STAGE_ACCELERATION_STRUCTURE);
      *replaced = true;
   }
   return VK_SUCCESS;
}

/* Moves a bottom-level structure to other memory before an update in place
 * that is done as a build. A refit in place leaves the tree as it is and only
 * moves its boxes, so rays still going through the structure (on another
 * queue, or through a top-level structure built before) stay inside it. A
 * build writes a new tree over the one they follow, and they read whatever
 * the half-written nodes point at: page faults in Marvel's Spider-Man
 * Remastered. The app can't know that its update became a build, so what it
 * could rely on with a refit has to hold.
 *
 * The memory left behind is used again once the GPU is done with everything
 * submitted by now. The caller writes the slot after the build
 * (libkk_write_u64), so instance conversions find the new structure from then
 * on. False when there is no memory for it: the structure is as before. */
static bool
kk_as_renew(struct kk_device *dev, struct kk_acceleration_structure *as,
            uint64_t need_B)
{
   const uint64_t now_ns = os_time_get_nano();

   simple_mtx_lock(&dev->as_pool.back_mutex);
   /* What the build needs, never the declared size: vkd3d-proton declares the
    * rest of the buffer (hundreds of MiB in GTA V, for a few hundred
    * structures) */
   const uint64_t bytes_B = align64(need_B, MTL_AS_PLACEMENT_ALIGN_B);
   const struct kk_as_backing old = {
      .mtl_handle = as->mtl_handle,
      .chunk = as->chunk,
      .chunk_offset = as->chunk_offset,
      .size_B = as->pool_size_B,
   };
   const bool lazy = as->lazy;

   /* Back into its buffer when the GPU is done with what it left there, else
    * the oldest spare that is idle and large enough; other idle ones go */
   mtl_acceleration_structure *home = NULL;
   if (as->home_handle) {
      struct kk_as_stamp stamp = {.time_ns = as->home_stamp.time_ns};
      STATIC_ASSERT(sizeof(stamp.commits) == sizeof(as->home_stamp.commits));
      memcpy(stamp.commits, as->home_stamp.commits, sizeof(stamp.commits));
      if (kk_as_left_idle(dev, &stamp, &as->home_stamp.confirmed, now_ns))
         home = as->home_handle;
      memcpy(as->home_stamp.commits, stamp.commits, sizeof(stamp.commits));
   }
   struct kk_as_backing next = {0};
   uint32_t kept = 0;
   util_dynarray_foreach(&as->spares, struct kk_as_spare, spare) {
      if (kk_as_left_idle(dev, &spare->stamp, &spare->confirmed, now_ns)) {
         if (!home && !next.mtl_handle && spare->backing.size_B >= bytes_B)
            next = spare->backing;
         else
            kk_as_backing_free(dev, &spare->backing);
      } else {
         *util_dynarray_element(&as->spares, struct kk_as_spare, kept++) =
            *spare;
      }
   }
   as->spares.size = kept * sizeof(struct kk_as_spare);

   if (home) {
      as->mtl_handle = home;
      as->chunk = NULL;
      as->lazy = false;
      as->home_handle = NULL;
   } else if (next.mtl_handle) {
      as->mtl_handle = next.mtl_handle;
      as->chunk = next.chunk;
      as->chunk_offset = next.chunk_offset;
      as->pool_size_B = next.size_B;
      as->lazy = true;
   } else {
      as->mtl_handle = NULL;
      as->chunk = NULL;
      if (kk_as_pool_alloc(dev, as, bytes_B) != VK_SUCCESS) {
         if (as->chunk)
            kk_as_pool_free(dev, as);
         as->mtl_handle = old.mtl_handle;
         as->chunk = old.chunk;
         as->chunk_offset = old.chunk_offset;
         as->pool_size_B = old.size_B;
         as->lazy = lazy;
         simple_mtx_unlock(&dev->as_pool.back_mutex);
         return false;
      }
      as->lazy = true;
   }
   as->resource_id = mtl_acceleration_structure_get_resource_id(as->mtl_handle);

   const struct kk_as_stamp left = kk_as_stamp_now(dev);
   if (old.chunk) {
      const struct kk_as_spare spare = {.backing = old, .stamp = left};
      util_dynarray_append(&as->spares, spare);
   } else {
      as->home_handle = old.mtl_handle;
      as->home_stamp.time_ns = left.time_ns;
      memcpy(as->home_stamp.commits, left.commits, sizeof(left.commits));
      as->home_stamp.confirmed = false;
   }
   simple_mtx_unlock(&dev->as_pool.back_mutex);

   const uint32_t moves = p_atomic_inc_return(&dev->as_pool.moves);
   if (unlikely(dev->rt_stats) && (moves == 1 || moves % 50000u == 0))
      fprintf(stderr,
              "[kk] rt: %u updates in place done as builds in other memory\n",
              moves);
   return true;
}

/* Before a build or copy into a structure, or an update of another one into
 * it: a structure that kk_as_renew moved goes back into its buffer. The app
 * has to have waited for everything that used the structure, so nothing goes
 * through what is there; and the buffer has the room the app gave it, where
 * pool memory would have to be sized by what is known of the source while
 * recording (commands can be submitted in another order). True when the
 * caller has to fetch its encoder again. */
static bool
kk_as_go_home(struct kk_cmd_buffer *cmd, struct kk_acceleration_structure *as)
{
   struct kk_device *dev = kk_cmd_buffer_device(cmd);

   if (!as->home_handle)
      return false;
   simple_mtx_lock(&dev->as_pool.back_mutex);
   if (!as->home_handle) {
      simple_mtx_unlock(&dev->as_pool.back_mutex);
      return false;
   }
   const struct kk_as_spare spare = {
      .backing = {
         .mtl_handle = as->mtl_handle,
         .chunk = as->chunk,
         .chunk_offset = as->chunk_offset,
         .size_B = as->pool_size_B,
      },
      .stamp = kk_as_stamp_now(dev),
   };
   util_dynarray_append(&as->spares, spare);
   as->mtl_handle = as->home_handle;
   as->home_handle = NULL;
   as->chunk = NULL;
   as->lazy = false;
   as->resource_id = mtl_acceleration_structure_get_resource_id(as->mtl_handle);
   simple_mtx_unlock(&dev->as_pool.back_mutex);
   p_atomic_inc(&dev->as_pool.moves);

   const uint8_t reason = kk_split_reason_push(cmd, KK_DRAW_STAT_SPLIT_RT);
   libkk_write_u64(cmd, kk_grid_1d(1), false, as->slot_addr, as->resource_id);
   kk_split_reason_pop(cmd, reason);
   mtl_barrier_after_encoder_stages(
      cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT), MTL_STAGE_DISPATCH,
      MTL_STAGE_DISPATCH | MTL_STAGE_ACCELERATION_STRUCTURE);
   return true;
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdBuildAccelerationStructuresKHR(
   VkCommandBuffer commandBuffer, uint32_t infoCount,
   const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
   const VkAccelerationStructureBuildRangeInfoKHR *const *ppBuildRangeInfos)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   cmd->counts.as_builds += infoCount;

   const bool stats = kk_cmd_buffer_device(cmd)->rt_stats != NULL;
   int32_t stats_pair = -1;
   if (unlikely(stats)) {
      kk_as_count_builds(cmd, infoCount, pInfos, ppBuildRangeInfos);
      cmd->rt_stats.counts[KK_RT_STAT_BUILD_CALLS]++;
      stats_pair = kk_rt_stats_gpu_begin(cmd, KK_RT_STATS_GPU_AS);
   }

   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   if (unlikely(dev->rt_log.enabled))
      kk_rt_log_poll(dev);

   /* Diagnostics for telling which part of the ray tracing work a GPU
    * timeout needs. KK_RT_EMPTY_TLAS=1: every top-level structure is built
    * with no instances, so every ray misses at once and no bottom-level
    * structure is traversed. KK_RT_DROP_BLAS_UPDATES=1: bottom-level updates
    * in place are left out (the geometry of animated meshes stays as built).
    * The picture is wrong with either. */
   static int empty_tlas = -1, drop_blas_updates = -1;
   if (unlikely(empty_tlas < 0)) {
      drop_blas_updates =
         debug_get_bool_option("KK_RT_DROP_BLAS_UPDATES", false);
      empty_tlas = debug_get_bool_option("KK_RT_EMPTY_TLAS", false);
      if (empty_tlas || drop_blas_updates)
         fprintf(stderr,
                 "[kk] rt: diagnostic:%s%s\n",
                 empty_tlas ? " KK_RT_EMPTY_TLAS=1, top-level structures "
                              "are built with no instances;"
                            : "",
                 drop_blas_updates ? " KK_RT_DROP_BLAS_UPDATES=1, "
                                     "bottom-level updates in place are "
                                     "left out"
                                   : "");
   }

   /* Builds in one call are independent: convert every TLAS's instances
    * first, wait once, then encode all builds with no barrier between them.
    */
   bool converted = false;
   for (uint32_t i = 0; i < infoCount; i++) {
      const VkAccelerationStructureBuildGeometryInfoKHR *info = &pInfos[i];
      if (info->type != VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR ||
          !info->geometryCount || !ppBuildRangeInfos[i][0].primitiveCount ||
          unlikely(empty_tlas))
         continue;

      const VkAccelerationStructureGeometryInstancesDataKHR *instances =
         &kk_as_geometry(info, 0)->geometry.instances;
      const uint32_t count = ppBuildRangeInfos[i][0].primitiveCount;
      const uint8_t reason = kk_split_reason_push(cmd, KK_DRAW_STAT_SPLIT_RT);
      VK_FROM_HANDLE(kk_acceleration_structure, tlas,
                     info->dstAccelerationStructure);
      const uint64_t sbt_table = kk_as_sbt_table(dev, tlas, count);
      uint64_t stats = 0, prev_in = 0, prev_out = 0, slot_lo = 0, slot_hi = 0;
      if (unlikely(dev->rt_log.enabled)) {
         const bool update =
            info->mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
         stats = dev->rt_log.counters->gpu;
         kk_rt_log_tlas(cmd,
                        kk_acceleration_structure_from_handle(
                           info->srcAccelerationStructure),
                        tlas, count, update,
                        update && dev->as_pool.tlas_update_rebuild, &prev_in,
                        &prev_out, &slot_lo, &slot_hi);
      }
      libkk_convert_instances(cmd, kk_grid_1d(count), false,
                              info->scratchData.deviceAddress,
                              instances->data.deviceAddress +
                                 ppBuildRangeInfos[i][0].primitiveOffset,
                              instances->arrayOfPointers, count,
                              dev->as_map.bo ? dev->as_map.bo->gpu : 0, true,
                              sbt_table, tlas->slot_addr,
                              dev->as_null.resource_id, stats, prev_in,
                              prev_out, slot_lo, slot_hi);
      kk_split_reason_pop(cmd, reason);
      converted = true;
   }

   /* The builds wait for the instance conversions above; the app's own
    * barriers order them after its writes to vertex and instance data */
   for (uint32_t i = 0; i < infoCount; i++) {
      VK_FROM_HANDLE(kk_acceleration_structure, dst,
                     pInfos[i].dstAccelerationStructure);
      if (pInfos[i].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR ||
          pInfos[i].srcAccelerationStructure !=
             pInfos[i].dstAccelerationStructure)
         kk_as_go_home(cmd, dst);
   }

   const bool own_encoder = kk_rt_build_encoder();
   mtl_compute_encoder *encoder =
      own_encoder ? kk_cs_get_own_compute(cmd, KK_DRAW_STAT_SPLIT_RT)
                  : cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT);
   if (converted && !own_encoder)
      mtl_barrier_after_encoder_stages(
         encoder, MTL_STAGE_DISPATCH | MTL_STAGE_BLIT,
         MTL_STAGE_ACCELERATION_STRUCTURE);

   struct util_dynarray moved; /* struct kk_acceleration_structure * */
   util_dynarray_init(&moved, NULL);

   for (uint32_t i = 0; i < infoCount; i++) {
      const VkAccelerationStructureBuildGeometryInfoKHR *info = &pInfos[i];
      VK_FROM_HANDLE(kk_acceleration_structure, dst,
                     info->dstAccelerationStructure);

      STACK_ARRAY(struct mtl_acceleration_structure_geometry, geometries,
                  info->geometryCount);
      struct mtl_acceleration_structure_desc desc;
      kk_as_fill_desc(info, ppBuildRangeInfos[i], NULL, geometries, &desc);
      desc.geometry_offsets =
         kk_device_physical(kk_cmd_buffer_device(cmd))->settings.rt_hits;
      if (unlikely(empty_tlas) && desc.is_instance)
         desc.instance_count = 0;

      const uint64_t scratch_addr = info->scratchData.deviceAddress +
                                    kk_as_instance_area_size(desc.instance_count);

      VK_FROM_HANDLE(kk_acceleration_structure, src,
                     info->srcAccelerationStructure);
      const bool asked_update =
         info->mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
      bool update = asked_update;
      if (update &&
          kk_as_rebuild_instead(cmd, info, ppBuildRangeInfos[i], src))
         update = false;

      /* An update written into a destination smaller than what it writes
       * overruns into the structures placed after it, and traversal of those
       * can then run forever (the Dark Ages RT-dispatch GPU timeouts: idTech
       * updates compacted BLASes). Compactions of updatable BLASes are copies
       * (kk_CmdCopyAccelerationStructureKHR), so this only reports apps that
       * still do it; a build that wouldn't fit stays a refit when it can. */
      uint64_t need_B = 0;
      if (asked_update &&
          info->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR) {
         if (!update) {
            struct mtl_acceleration_structure_desc bdesc = desc;
            bdesc.usage =
               kk_as_build_usage(cmd, info, ppBuildRangeInfos[i], desc.usage);
            struct mtl_acceleration_structure_sizes sizes;
            mtl_acceleration_structure_get_sizes(dev->mtl_handle, &bdesc,
                                                 &sizes);
            need_B = sizes.acceleration_structure_size_B;
         } else if (src != dst) {
            need_B = kk_as_content_size(src);
         }
         if (need_B > dst->vk.size) {
            const bool can_refit =
               !update && (desc.usage & MTL_ACCELERATION_STRUCTURE_USAGE_REFIT) &&
               src->updatable;
            if (p_atomic_inc_return(&dev->as_pool.small_update_dsts) <= 4)
               fprintf(stderr,
                       "[kk] rt: BLAS update into a %" PRIu64
                       " B destination writes %" PRIu64 " B (%s%s)\n",
                       (uint64_t)dst->vk.size, need_B,
                       update ? "refit, src != dst" : "done as a build",
                       can_refit ? "; kept as a refit" : "");
            if (can_refit)
               update = true;
         }
      }

      /* KK_TLAS_UPDATE_REBUILD, or a bottom-level structure has moved since
       * the source was built (kk_as_renew; Metal doesn't say that a refit
       * takes other structures): a top-level update is built. The app's
       * scratch was sized for an update (instance area + refit scratch), so
       * the build gets scratch of its own from the command buffer. */
      uint64_t build_scratch_addr = scratch_addr;
      if (update && info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR &&
          (dev->as_pool.tlas_update_rebuild ||
           src->moves != p_atomic_read(&dev->as_pool.moves))) {
         struct mtl_acceleration_structure_sizes sizes;
         mtl_acceleration_structure_get_sizes(dev->mtl_handle, &desc, &sizes);
         const uint64_t size_B =
            MAX2(align64(sizes.build_scratch_size_B, KK_AS_SCRATCH_ALIGNMENT),
                 KK_AS_SCRATCH_ALIGNMENT);
         struct kk_ptr scratch = size_B <= UINT32_MAX
                                    ? kk_pool_alloc(cmd, (uint32_t)size_B,
                                                    KK_AS_SCRATCH_ALIGNMENT)
                                    : (struct kk_ptr){0};
         if (scratch.gpu) {
            build_scratch_addr = scratch.gpu;
            update = false;
         }
      }

      const enum mtl_acceleration_structure_usage app_usage = desc.usage;
      dst->refits = update ? src->refits + 1 : 0;
      dst->updatable =
         info->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR &&
         (info->flags & VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR);
      dst->instance_count = desc.instance_count;
      dst->moves = update ? src->moves : p_atomic_read(&dev->as_pool.moves);
      if (!update)
         desc.usage = kk_as_build_usage(cmd, info, ppBuildRangeInfos[i],
                                        desc.usage);

      if (unlikely(dev->rt_log.enabled)) {
         const bool tlas =
            info->type == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
         uint64_t primitives = 0;
         for (uint32_t g = 0; g < info->geometryCount; g++)
            primitives += ppBuildRangeInfos[i][g].primitiveCount;
         const uint64_t key = (uint64_t)info->flags | (uint64_t)tlas << 32 |
                              (uint64_t)asked_update << 33 |
                              (uint64_t)update << 34 |
                              (uint64_t)(desc.usage != app_usage) << 35 |
                              (uint64_t)(primitives < 2000u) << 36;
         if (kk_rt_log_first(dev, key)) {
            char flags[160];
            kk_rt_log_build_flags(info->flags, flags, sizeof(flags));
            fprintf(stderr,
                    "[kk] rt-log: first %s %s, flags %s: %u geometries, %" PRIu64
                    " %s, %s, done as %s%s\n",
                    tlas ? "TLAS" : "BLAS", asked_update ? "update" : "build",
                    flags, info->geometryCount, primitives,
                    tlas ? "instances" : "primitives",
                    !asked_update ? "dst only"
                    : src == dst  ? "in place"
                                  : "src != dst",
                    update ? "a Metal refit" : "a Metal build",
                    desc.usage != app_usage
                       ? " with the forced small-BLAS usage (fast build, no refit)"
                       : "");
         }
      }

      /* A lazily sized destination gets room for what this writes: Metal's
       * size for the geometry, and for a refit from another structure also
       * the size of what is in the source. A refit in place fits as it is. */
      mtl_acceleration_structure *src_handle = src ? src->mtl_handle : NULL;
      if (update && !src_handle) {
         /* An update of a structure that was never built: nothing to refit */
         STACK_ARRAY_FINISH(geometries);
         continue;
      }
      if (unlikely(drop_blas_updates) && asked_update &&
          info->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR) {
         /* How many updates the switch reaches: only those in place */
         static uint32_t dropped, kept;
         const uint32_t d =
            src == dst ? p_atomic_inc_return(&dropped) : p_atomic_read(&dropped);
         const uint32_t k =
            src == dst ? p_atomic_read(&kept) : p_atomic_inc_return(&kept);
         if ((src == dst ? d : k) <= 2 || (d + k) % 100000u == 0)
            fprintf(stderr,
                    "[kk] rt-log (KK_RT_DROP_BLAS_UPDATES): %u updates in "
                    "place left out, %u from another structure done\n",
                    d, k);
         if (src == dst) {
            STACK_ARRAY_FINISH(geometries);
            continue;
         }
      }
      if (dst->generic) {
         if (!update && !need_B) {
            struct mtl_acceleration_structure_sizes sizes;
            mtl_acceleration_structure_get_sizes(dev->mtl_handle, &desc,
                                                 &sizes);
            need_B = sizes.acceleration_structure_size_B;
         }
         if (!update)
            dst->content_size_B = MAX2(dst->content_size_B, need_B);
         else if (src != dst)
            dst->content_size_B =
               MAX2(dst->content_size_B, kk_as_content_size(src));
      }
      const bool renewed =
         asked_update && !update && src == dst && dev->as_pool.rebuild_fresh &&
         info->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR &&
         dst->mtl_handle && need_B && kk_as_renew(dev, dst, need_B);
      if (renewed)
         util_dynarray_append(&moved, dst);
      if (dst->lazy && !renewed && !(update && src == dst)) {
         struct mtl_acceleration_structure_sizes sizes;
         mtl_acceleration_structure_get_sizes(dev->mtl_handle, &desc, &sizes);
         uint64_t room_B = sizes.acceleration_structure_size_B;
         if (update)
            room_B = MAX2(room_B, kk_as_content_size(src));
         bool replaced;
         if (kk_as_back(cmd, dst, room_B, &replaced) != VK_SUCCESS) {
            vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            STACK_ARRAY_FINISH(geometries);
            continue;
         }
         if (replaced)
            encoder = cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT);
      }
      mtl_acceleration_structure *dst_handle = dst->mtl_handle;

      if (update) {
         mtl_refit_acceleration_structure(
            encoder, src_handle, src_handle == dst_handle ? NULL : dst_handle,
            &desc, scratch_addr, 0u);
      } else {
         mtl_build_acceleration_structure(encoder, dst_handle, &desc,
                                          build_scratch_addr, 0u);
      }

      STACK_ARRAY_FINISH(geometries);
   }

   if (own_encoder)
      cs_end(cmd);

   /* Structures that moved (kk_as_renew): their slots change after the
    * builds. The app's barrier after the builds covers this too. */
   if (util_dynarray_num_elements(&moved, struct kk_acceleration_structure *)) {
      const uint8_t reason = kk_split_reason_push(cmd, KK_DRAW_STAT_SPLIT_RT);
      if (!own_encoder)
         mtl_barrier_after_encoder_stages(encoder,
                                          MTL_STAGE_ACCELERATION_STRUCTURE,
                                          MTL_STAGE_DISPATCH);
      util_dynarray_foreach(&moved, struct kk_acceleration_structure *, as)
         libkk_write_u64(cmd, kk_grid_1d(1), false, (*as)->slot_addr,
                         (*as)->resource_id);
      kk_split_reason_pop(cmd, reason);
   }
   util_dynarray_fini(&moved);

   if (unlikely(stats))
      kk_rt_stats_gpu_end(cmd, stats_pair);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdCopyAccelerationStructureKHR(
   VkCommandBuffer commandBuffer,
   const VkCopyAccelerationStructureInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(kk_acceleration_structure, src, pInfo->src);
   VK_FROM_HANDLE(kk_acceleration_structure, dst, pInfo->dst);

   /* A source that was never built has nothing to copy. A lazily sized
    * destination gets the size of what is in the source, capped at what it
    * declares. */
   if (!src->mtl_handle)
      return;
   if (src != dst)
      kk_as_go_home(cmd, dst);
   const uint64_t src_B = kk_as_object_size(src);
   const uint64_t content_B = kk_as_content_size(src);
   if (dst->lazy) {
      bool replaced;
      if (kk_as_back(cmd, dst, MIN2(content_B, dst->vk.size), &replaced) !=
          VK_SUCCESS) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_DEVICE_MEMORY);
         return;
      }
   }
   if (dst->generic)
      dst->content_size_B =
         MAX2(dst->content_size_B, MIN2(content_B, dst->vk.size));
   const uint64_t dst_B = kk_as_object_size(dst);

   const bool stats = kk_cmd_buffer_device(cmd)->rt_stats != NULL;
   int32_t stats_pair = -1;
   if (unlikely(stats)) {
      cmd->rt_stats.counts[pInfo->mode ==
                                 VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR
                              ? KK_RT_STAT_AS_COMPACTIONS
                              : KK_RT_STAT_AS_COPIES]++;
      stats_pair = kk_rt_stats_gpu_begin(cmd, KK_RT_STATS_GPU_AS);
   }

   /* A TLAS copy carries its instance SBT offsets (and a copy over a TLAS
    * drops the destination's own). Encoded before the copy, independent of
    * it. */
   struct kk_device *dev = kk_cmd_buffer_device(cmd);
   if (src->sbt_capacity || dst->sbt_capacity) {
      const uint32_t capacity = src->sbt_capacity;
      const uint64_t dst_table =
         capacity ? kk_as_sbt_table(dev, dst, capacity) : 0;
      const uint8_t reason = kk_split_reason_push(cmd, KK_DRAW_STAT_SPLIT_RT);
      libkk_copy_sbt_table(cmd, kk_grid_1d(MAX2(capacity, 1u)), false,
                           dst_table, src->slot_addr, dst->slot_addr,
                           dst_table ? capacity : 0u);
      kk_split_reason_pop(cmd, reason);
   }

   const bool own_encoder = kk_rt_build_encoder();
   mtl_compute_encoder *encoder =
      own_encoder ? kk_cs_get_own_compute(cmd, KK_DRAW_STAT_SPLIT_RT)
                  : cs_get_compute_for(cmd, KK_DRAW_STAT_SPLIT_RT);
   dst->refits = src->refits;
   dst->instance_count = src->instance_count;
   dst->updatable = src->updatable;
   dst->moves = src->moves;

   /* Updatable BLASes aren't compacted (their compacted size query reports
    * their full size, kk_CmdWriteAccelerationStructuresPropertiesKHR): an
    * update may be a build, or a refit into another structure, and both write
    * the full size; Metal compaction would leave less room than that. */
   const bool full_copy = src->updatable && !dev->as_pool.compact_updatable &&
                          dst_B >= src_B;

   /* A plain Metal copy needs a destination as large as the source object.
    * Vulkan lets a clone of a compacted structure go into a buffer of the
    * compacted size (idTech does this), so clones into a smaller destination
    * compact again, which yields the same structure in the space it needs. */
   if (!full_copy &&
       (pInfo->mode == VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR ||
        dst_B < src_B))
      mtl_copy_and_compact_acceleration_structure(encoder, src->mtl_handle,
                                                  dst->mtl_handle);
   else
      mtl_copy_acceleration_structure(encoder, src->mtl_handle,
                                      dst->mtl_handle);

   if (own_encoder)
      cs_end(cmd);
   if (unlikely(stats))
      kk_rt_stats_gpu_end(cmd, stats_pair);
}

/* Serialized structures start with this header, as the spec requires */
struct kk_as_serialized_header {
   uint8_t driver_uuid[VK_UUID_SIZE];
   uint8_t compat_uuid[VK_UUID_SIZE];
   uint64_t serialized_size_B;
   uint64_t deserialized_size_B;
   uint64_t handle_count;
};

uint64_t
kk_acceleration_structure_serialized_size(
   const struct kk_acceleration_structure *as)
{
   return sizeof(struct kk_as_serialized_header);
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdCopyAccelerationStructureToMemoryKHR(
   VkCommandBuffer commandBuffer,
   const VkCopyAccelerationStructureToMemoryInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(kk_acceleration_structure, src, pInfo->src);
   struct kk_physical_device *pdev =
      kk_device_physical(kk_cmd_buffer_device(cmd));

   /* Metal can't read an acceleration structure back as bytes, so only the
    * header is written for now; deserializing then yields an empty structure.
    * TODO_KOSMICKRISP: record the build inputs and rebuild on deserialize. */
   mesa_logw_once("Crispier: acceleration structure serialization writes "
                  "only the header");

   struct kk_as_serialized_header header = {
      .serialized_size_B = sizeof(header),
      .deserialized_size_B = src->vk.size,
      .handle_count = 0,
   };
   memcpy(header.driver_uuid, pdev->vk.properties.driverUUID, VK_UUID_SIZE);
   memcpy(header.compat_uuid, pdev->vk.properties.driverUUID, VK_UUID_SIZE);

   const uint32_t *words = (const uint32_t *)&header;
   for (uint32_t i = 0; i < sizeof(header) / sizeof(uint32_t); i++)
      kk_cmd_write(cmd, (struct libkk_imm_write){
                           pInfo->dst.deviceAddress + i * sizeof(uint32_t),
                           words[i]});
}

VKAPI_ATTR void VKAPI_CALL
kk_CmdCopyMemoryToAccelerationStructureKHR(
   VkCommandBuffer commandBuffer,
   const VkCopyMemoryToAccelerationStructureInfoKHR *pInfo)
{
   mesa_logw_once("Crispier: acceleration structure deserialization is not "
                  "supported yet");
}

VKAPI_ATTR void VKAPI_CALL
kk_GetDeviceAccelerationStructureCompatibilityKHR(
   VkDevice _device, const VkAccelerationStructureVersionInfoKHR *pVersionInfo,
   VkAccelerationStructureCompatibilityKHR *pCompatibility)
{
   /* Deserialization (CmdCopyMemoryToAccelerationStructure) does nothing yet,
    * so no serialized structure can be used: applications rebuild instead of
    * tracing one that was never built */
   *pCompatibility = VK_ACCELERATION_STRUCTURE_COMPATIBILITY_INCOMPATIBLE_KHR;
}

/* Host commands. accelerationStructureHostCommands is false, so applications
 * must not call these, but they have to resolve: games look them up anyway
 * (DOOM Eternal quits when vkBuildAccelerationStructuresKHR is missing). */

static VkResult
kk_as_host_command_unsupported(struct kk_device *dev, const char *name)
{
   mesa_logw_once("Crispier: %s called, but acceleration structure host "
                  "commands aren't supported",
                  name);
   return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_BuildAccelerationStructuresKHR(
   VkDevice _device, VkDeferredOperationKHR deferredOperation,
   uint32_t infoCount,
   const VkAccelerationStructureBuildGeometryInfoKHR *pInfos,
   const VkAccelerationStructureBuildRangeInfoKHR *const *ppBuildRangeInfos)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   return kk_as_host_command_unsupported(dev,
                                         "vkBuildAccelerationStructuresKHR");
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_CopyAccelerationStructureKHR(VkDevice _device,
                                VkDeferredOperationKHR deferredOperation,
                                const VkCopyAccelerationStructureInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   return kk_as_host_command_unsupported(dev, "vkCopyAccelerationStructureKHR");
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_CopyAccelerationStructureToMemoryKHR(
   VkDevice _device, VkDeferredOperationKHR deferredOperation,
   const VkCopyAccelerationStructureToMemoryInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   return kk_as_host_command_unsupported(
      dev, "vkCopyAccelerationStructureToMemoryKHR");
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_CopyMemoryToAccelerationStructureKHR(
   VkDevice _device, VkDeferredOperationKHR deferredOperation,
   const VkCopyMemoryToAccelerationStructureInfoKHR *pInfo)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   return kk_as_host_command_unsupported(
      dev, "vkCopyMemoryToAccelerationStructureKHR");
}

VKAPI_ATTR VkResult VKAPI_CALL
kk_WriteAccelerationStructuresPropertiesKHR(
   VkDevice _device, uint32_t accelerationStructureCount,
   const VkAccelerationStructureKHR *pAccelerationStructures,
   VkQueryType queryType, size_t dataSize, void *pData, size_t stride)
{
   VK_FROM_HANDLE(kk_device, dev, _device);
   return kk_as_host_command_unsupported(
      dev, "vkWriteAccelerationStructuresPropertiesKHR");
}

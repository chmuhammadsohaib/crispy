/*
 * SPDX-License-Identifier: MIT
 */
#include "compiler/libcl/libcl_vk.h"

#include "kk_accel.h"

/* VkAccelerationStructureInstanceKHR */
struct vk_instance {
   float transform[12];
   uint32_t custom_index_and_mask;
   uint32_t sbt_offset_and_flags;
   uint64_t reference;
};

/* MTLIndirectAccelerationStructureInstanceDescriptor */
struct mtl_instance {
   float transform[12];
   uint32_t options;
   uint32_t mask;
   uint32_t intersection_function_table_offset;
   uint32_t user_id;
   uint64_t acceleration_structure_id;
};

/* MESA_KK_EXPERIMENTAL=generic_as: a BLAS address is a GENERIC structure's
 * buffer address, found in the device's address map (as_map, 0 without it),
 * or else a slot; the result is the address holding its resource ID: the map
 * entry, or with map_slots the slot the map holds. Same
 * layout, hash and probe limit as kk_as_map_insert. */
static uint64_t
kk_as_resolve(uint64_t addr, uint64_t map, uint32_t map_slots)
{
   if (map == 0 || addr == 0)
      return addr;
   global const uint64_t *m = (global const uint64_t *)map;
   const uint64_t mask = m[0];
   uint64_t i = ((addr >> 8) * 0x9E3779B97F4A7C15ul) & mask;
   for (uint n = 0; n < 64; n++) {
      const uint64_t key = m[2 + 2 * i];
      if (key == addr)
         return map_slots ? m[3 + 2 * i] : map + (3 + 2 * i) * 8;
      if (key == 0)
         break;
      i = (i + 1) & mask;
   }
   return addr;
}

/* Converts Vulkan instances to Metal's indirect instance descriptors, right
 * before a TLAS build. Both transforms are row-major 3x4. A Vulkan instance
 * references its BLAS by device address, which is the address of the slot
 * holding the BLAS's Metal resource ID (see kk_acceleration_structure.c), or
 * a GENERIC structure's buffer address (kk_as_resolve).
 *
 * dst_slot is the TLAS's slot; the instances' SBT record
 * offsets go to sbt_table (0 if it couldn't be allocated), which the slot
 * then points at, followed by the instance count (kk_rq_sbt in the MSL).
 *
 * null_id (KK_AS_NULL_INSTANCE_FIX): when not 0, an inactive instance (null
 * reference, or a slot holding resource ID 0) gets this structure, an
 * identity transform and mask 0, so the build never sees resource ID 0 or the
 * app's transform of an inactive instance. Its SBT offset still goes to
 * sbt_table, like every instance's.
 *
 * stats (KK_RT_LOG): when not 0, KK_RT_LOG_* counters. prev_in, when not 0,
 * holds {resource ID, mask | options << 8} per instance of the source's last
 * build, compared with this conversion; prev_out, when not 0, receives them.
 * slot_lo and slot_hi bound the slot memory, for references outside it. */
static bool
kk_transform_finite(global const struct vk_instance *src)
{
   for (uint i = 0; i < 12; i++) {
      if ((as_uint(src->transform[i]) & 0x7f800000u) == 0x7f800000u)
         return false;
   }
   return true;
}

KERNEL(64)
libkk_convert_instances(global struct mtl_instance *dst, uint64_t src_addr,
                        uint32_t array_of_pointers, uint32_t count,
                        uint64_t as_map, uint32_t map_slots,
                        uint64_t sbt_table, uint64_t dst_slot,
                        uint64_t null_id, uint64_t stats, uint64_t prev_in,
                        uint64_t prev_out, uint64_t slot_lo, uint64_t slot_hi)
{
   uint id = cl_global_id.x;
   if (id >= count)
      return;

   if (id == 0 && dst_slot) {
      ((global uint64_t *)dst_slot)[1] = sbt_table;
      ((global uint64_t *)dst_slot)[2] = sbt_table ? count : 0;
   }

   global const struct vk_instance *src;
   if (array_of_pointers)
      src = (global const struct vk_instance *)((global const uint64_t *)src_addr)[id];
   else
      src = ((global const struct vk_instance *)src_addr) + id;

   struct mtl_instance out;
   for (uint i = 0; i < 12; i++)
      out.transform[i] = src->transform[i];

   uint32_t vk_flags = src->sbt_offset_and_flags >> 24;
   uint32_t options = 0;
   if (vk_flags & KK_VK_INSTANCE_TRIANGLE_FACING_CULL_DISABLE)
      options |= KK_INSTANCE_OPTION_DISABLE_TRIANGLE_CULLING;
   bool ccw = KK_VK_FRONT_FACE_IS_CCW;
   if (vk_flags & KK_VK_INSTANCE_TRIANGLE_FLIP_FACING)
      ccw = !ccw;
   if (ccw)
      options |= KK_INSTANCE_OPTION_TRIANGLE_FRONT_FACING_WINDING_CCW;
   if (vk_flags & KK_VK_INSTANCE_FORCE_OPAQUE)
      options |= KK_INSTANCE_OPTION_OPAQUE;
   if (vk_flags & KK_VK_INSTANCE_FORCE_NO_OPAQUE)
      options |= KK_INSTANCE_OPTION_NON_OPAQUE;
   out.options = options;

   out.user_id = src->custom_index_and_mask & 0xffffff;
   out.intersection_function_table_offset = src->sbt_offset_and_flags & 0xffffff;
   if (sbt_table)
      ((global uint32_t *)sbt_table)[id] = out.intersection_function_table_offset;

   const uint64_t reference = src->reference;
   global volatile atomic_uint *counters = (global volatile atomic_uint *)stats;
   if (stats) {
      atomic_fetch_add(&counters[KK_RT_LOG_INSTANCES], 1u);
      if (!kk_transform_finite(src))
         atomic_fetch_add(&counters[KK_RT_LOG_NONFINITE], 1u);
      if (reference && !as_map &&
          (reference < slot_lo || reference >= slot_hi ||
           (reference - slot_lo) % KK_ACCEL_SLOT_STRIDE_B))
         atomic_fetch_add(&counters[KK_RT_LOG_UNKNOWN_REF], 1u);
   }

   /* A null reference makes the instance inactive */
   if (reference) {
      out.mask = src->custom_index_and_mask >> 24;
      out.acceleration_structure_id =
         *(global const uint64_t *)kk_as_resolve(reference, as_map, map_slots);
      if (stats && !out.acceleration_structure_id)
         atomic_fetch_add(&counters[KK_RT_LOG_ZERO_ID], 1u);
   } else {
      out.mask = 0;
      out.acceleration_structure_id = 0;
      if (stats)
         atomic_fetch_add(&counters[KK_RT_LOG_NULL_REF], 1u);
   }

   if (null_id && !out.acceleration_structure_id) {
      for (uint i = 0; i < 12; i++)
         out.transform[i] = (i == 0 || i == 5 || i == 10) ? 1.0f : 0.0f;
      out.mask = 0;
      out.acceleration_structure_id = null_id;
      if (stats)
         atomic_fetch_add(&counters[KK_RT_LOG_NULL_FIXED], 1u);
   }

   const uint32_t mask_options = (out.mask & 0xffu) | (out.options << 8);
   if (stats && prev_in) {
      global const uint64_t *p = (global const uint64_t *)prev_in + 2u * id;
      if (p[0] != out.acceleration_structure_id)
         atomic_fetch_add(&counters[KK_RT_LOG_UPDATE_ID_CHANGED], 1u);
      if ((uint32_t)p[1] != mask_options)
         atomic_fetch_add(&counters[KK_RT_LOG_UPDATE_MASK_CHANGED], 1u);
   }
   if (prev_out) {
      global uint64_t *p = (global uint64_t *)prev_out + 2u * id;
      p[0] = out.acceleration_structure_id;
      p[1] = mask_options;
   }

   dst[id] = out;
}

/* A TLAS copy (clone or compaction) carries the source's
 * instance SBT offset table (see libkk_convert_instances) into the
 * destination's, of capacity entries (0 if it couldn't be allocated), and
 * points the destination's slot at it. The source's table and count are read
 * when the copy runs. */
KERNEL(64)
libkk_copy_sbt_table(uint64_t dst_table, uint64_t src_slot, uint64_t dst_slot,
                     uint32_t capacity)
{
   uint id = cl_global_id.x;
   global const uint64_t *src = (global const uint64_t *)src_slot;
   const uint64_t src_table = src[1];
   const uint64_t count = min(src[2], (uint64_t)capacity);

   if (id == 0) {
      ((global uint64_t *)dst_slot)[1] = dst_table;
      ((global uint64_t *)dst_slot)[2] = (dst_table && src_table) ? count : 0;
   }
   if (dst_table && src_table && id < count)
      ((global uint32_t *)dst_table)[id] =
         ((global const uint32_t *)src_table)[id];
}

/* Rounds a compacted size Metal wrote up to the placement alignment, so
 * compacted structures packed at their reported sizes stay placeable (see
 * kk_acceleration_structure.c) */
KERNEL(1)
libkk_align_u64(global uint64_t *address, uint64_t alignment)
{
   *address = (*address + alignment - 1) & ~(alignment - 1);
}

/* Stores one 64-bit value: a slot's resource ID when a structure's pooled
 * memory is replaced (kk_as_back), so the change takes effect in command
 * order */
KERNEL(1)
libkk_write_u64(global uint64_t *address, uint64_t value)
{
   *address = value;
}

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef KK_ACCELERATION_STRUCTURE_H
#define KK_ACCELERATION_STRUCTURE_H 1

#include "kk_private.h"

#include "kosmickrisp/bridge/mtl_types.h"

#include "vk_acceleration_structure.h"
#include "util/u_dynarray.h"

#define KK_AS_SLOTS_PER_BO 8192u
/* Acceleration structure device addresses must be multiples of 256; a slot
 * holds the structure's resource ID in its first 8 bytes, then (top-level
 * structures) the address of its instance SBT offset table and the instance
 * count it holds */
#define KK_AS_SLOT_STRIDE_B 256u

/* Metal needs no alignment beyond this for scratch and instance data */
#define KK_AS_SCRATCH_ALIGNMENT 256u

struct kk_as_chunk;

struct kk_acceleration_structure {
   struct vk_acceleration_structure vk;

   mtl_acceleration_structure *mtl_handle;
   uint64_t resource_id;

   /* Placed in its buffer's memory, or else suballocated from chunk
    * (pool_size_B bytes of it) */
   bool placed;
   struct kk_as_chunk *chunk;
   uint64_t chunk_offset;
   uint64_t pool_size_B;

   /* Created as GENERIC: vk.size says nothing about what is in it
    * (vkd3d-proton declares the rest of the buffer) */
   bool generic;
   /* The most that anything built or copied into a GENERIC structure needed,
    * 0 when not known. It never shrinks: commands can be recorded in another
    * order than they are submitted. Pool memory for a copy or an update of
    * the structure goes by this (kk_as_content_size). */
   uint64_t content_size_B;

   /* A GENERIC structure that couldn't be placed: its pooled memory is sized
    * by what is built or copied into it, not by the size it was created with.
    * D3D12 has no structure objects, so vkd3d-proton creates every structure
    * as "the rest of its buffer"; that much pool memory each exhausted the GPU
    * (576 structures took 6.4 GiB in Marvel's Spider-Man Remastered). There
    * is no Metal structure until the first build or copy into it; one that
    * needs more room later replaces it (kk_as_back), and the ones replaced
    * stay until the structure is destroyed, since recorded commands and
    * top-level structures built earlier use them. */
   bool lazy;
   struct util_dynarray retired; /* struct kk_as_backing */

   /* Memory this structure was in before updates done as builds moved it
    * (kk_as_renew), used again once the GPU is done with it */
   struct util_dynarray spares; /* struct kk_as_spare */
   /* A placed structure's Metal structure in its buffer while it is in pool
    * memory; NULL when that is the current one */
   mtl_acceleration_structure *home_handle;
   struct {
      uint64_t time_ns;
      uint32_t commits[1 + KK_MAX_EXTRA_QUEUES];
      bool confirmed;
   } home_stamp; /* when it moved out, see kk_as_stamp */

   /* Top level: kk_device::as_pool.moves when it was last built */
   uint32_t moves;

   /* Bottom-level structure last built with ALLOW_UPDATE (as recorded): it is
    * updated later, and an update may be a build (kk_as_rebuild_instead) or a
    * refit into another structure, both of which need its full size */
   bool updatable;

   /* Refits since the last build, counted as commands are recorded */
   uint32_t refits;

   /* Instances of the last top-level build, counted as commands are recorded,
    * for bottom-level pointer queries */
   uint32_t instance_count;

   /* The structure's device address is the GPU address of an 8-byte slot
    * holding resource_id, so shaders and instances get a handle with one load.
    */
   uint32_t slot;
   uint64_t slot_addr;

   /* What its descriptors and its generic_as map entry hold: slot_addr
    * (descriptor loads then read the slot address, so ray queries reach the
    * slot's SBT offset table), resource_id for the null-instance structure */
   uint64_t descriptor;

   /* Top-level builds: a table of each instance's SBT
    * record offset, for ray queries (Metal can't return it). The build's
    * instance conversion fills it and points the slot at it. Grown tables are
    * kept until the structure is destroyed, since recorded commands use them.
    */
   struct util_dynarray sbt_bos;
   uint32_t sbt_capacity;

   /* GENERIC structures with MESA_KK_EXPERIMENTAL=generic_as: the buffer
    * address, which is their device address then (in dev->as_map); else 0 */
   uint64_t generic_addr;

   /* KK_RT_LOG: {resource ID, mask | options << 8} per instance of the last
    * top-level build, written by the GPU, for spotting updates that change
    * them; capacity in instances */
   struct kk_bo *log_prev;
   uint32_t log_prev_capacity;
   bool log_prev_valid;
};

/* MESA_KK_EXPERIMENTAL=generic_as address map (kk_acceleration_structure.c);
 * the MSL's kk_as_resolve and libkk_convert_instances use the same layout */
#define KK_AS_MAP_HEADER_B 16u
#define KK_AS_MAP_ENTRIES  (1u << 17)
#define KK_AS_MAP_PROBES   64u

VK_DEFINE_NONDISP_HANDLE_CASTS(kk_acceleration_structure, vk.base,
                               VkAccelerationStructureKHR,
                               VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR)

static inline uint64_t
kk_acceleration_structure_resource_id(VkAccelerationStructureKHR handle)
{
   VK_FROM_HANDLE(kk_acceleration_structure, as, handle);
   return as ? as->resource_id : 0u;
}

/* The value an acceleration structure descriptor holds (0 for none) */
static inline uint64_t
kk_acceleration_structure_descriptor_value(VkAccelerationStructureKHR handle)
{
   VK_FROM_HANDLE(kk_acceleration_structure, as, handle);
   return as ? as->descriptor : 0u;
}

bool kk_acceleration_structure_vertex_format_supported(VkFormat format);

struct kk_device;
void kk_device_init_as_pool(struct kk_device *dev);
void kk_device_finish_as_pool(struct kk_device *dev);

uint64_t kk_acceleration_structure_serialized_size(
   const struct kk_acceleration_structure *as);

#endif /* KK_ACCELERATION_STRUCTURE_H */

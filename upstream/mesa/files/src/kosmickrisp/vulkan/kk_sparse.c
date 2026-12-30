/*
 * SPDX-License-Identifier: MIT
 */

#include "kk_sparse.h"

#include "kk_bo.h"
#include "kk_buffer.h"
#include "kk_buffer_view.h"
#include "kk_device.h"
#include "kk_device_memory.h"
#include "kk_format.h"
#include "kk_image.h"
#include "kk_physical_device.h"
#include "kk_queue.h"

#include "kosmickrisp/bridge/mtl_bridge.h"

#include "util/hash_table.h"
#include "util/log.h"
#include "util/ralloc.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"
#include "util/u_dynarray.h"
#include "util/u_math.h"
#include "vk_format.h"

/* Sparse resources are Metal placement sparse buffers and textures. They map
 * pages (16 KiB, or 64 KiB with sparse_64k) of private placement heaps, the memory of the sparse memory
 * type (kk_alloc_private_bo), with MTL4CommandQueue mapping updates, which
 * vkQueueBindSparse issues in order with the queue's other work.
 *
 * A sparse image's opaque address space, used by opaque binds and its memory
 * requirements, holds each array layer in turn: the tiles of every level
 * before the mip tail in X, Y, Z order, then the layer's mip tail. */

static uint32_t
div_round_up(uint32_t value, uint32_t divisor)
{
   return (value + divisor - 1) / divisor;
}

static bool
kk_sparse_image_supported(const struct kk_physical_device *pdev,
                          VkFormat format, VkImageType type,
                          VkSampleCountFlagBits samples, VkImageTiling tiling)
{
   if (type != VK_IMAGE_TYPE_2D ||
       samples != VK_SAMPLE_COUNT_1_BIT || tiling != VK_IMAGE_TILING_OPTIMAL)
      return false;

   const enum pipe_format p_format = vk_format_to_pipe_format(format);
   if (p_format == PIPE_FORMAT_NONE || !kk_get_va_format(p_format) ||
       util_format_is_depth_or_stencil(p_format) ||
       vk_format_get_plane_count(format) != 1)
      return false;

   /* Metal has no sparse tile for some formats (4:2:2 and the like) */
   struct kk_image_layout layout = {
      .type = MTL_TEXTURE_TYPE_2D,
      .sample_count_sa = 1,
   };
   layout.format.mtl = kk_get_va_format(p_format)->mtl_pixel_format;
   const struct mtl_size tile =
      mtl_placement_sparse_tile_size(pdev->mtl_dev_handle, &layout);
   return tile.x != 0 && tile.y != 0;
}

bool
kk_sparse_image_create_supported(const struct kk_physical_device *pdev,
                                 const VkPhysicalDeviceImageFormatInfo2 *info)
{
   /* Views with another texel layout and aliasing need the image's own
    * memory (kk_image_plane_create_texture), which sparse images don't have */
   if (info->flags & (VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
                      VK_IMAGE_CREATE_ALIAS_BIT))
      return false;
   return kk_sparse_image_supported(pdev, info->format, info->type,
                                    VK_SAMPLE_COUNT_1_BIT, info->tiling);
}

void
kk_sparse_image_format_properties(
   struct kk_physical_device *pdev,
   const VkPhysicalDeviceSparseImageFormatInfo2 *info, uint32_t *count,
   VkSparseImageFormatProperties2 *properties)
{
   if (!kk_sparse_image_supported(pdev, info->format, info->type,
                                  info->samples, info->tiling)) {
      *count = 0;
      return;
   }

   if (!properties) {
      *count = 1;
      return;
   }
   if (*count == 0)
      return;
   *count = 1;

   struct kk_image_layout layout = {
      .type = MTL_TEXTURE_TYPE_2D,
      .sample_count_sa = 1,
   };
   layout.format.mtl =
      kk_get_va_format(vk_format_to_pipe_format(info->format))->mtl_pixel_format;
   const struct mtl_size tile = mtl_placement_sparse_tile_size(pdev->mtl_dev_handle, &layout);
   /* Formats Metal can't make sparse have no tile */
   if (tile.x == 0 || tile.y == 0) {
      *count = 0;
      return;
   }

   /* 16 KiB tiles aren't the standard 64 KiB block shapes; Metal's 64 KiB
    * tiles are exactly them (sparse_64k) */
   properties->properties = (VkSparseImageFormatProperties){
      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      .imageGranularity = {tile.x, tile.y, tile.z},
      .flags = pdev->settings.sparse_64k
                  ? 0
                  : VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT,
   };
}

VkResult
kk_image_init_sparse(struct kk_device *dev, struct kk_image *image)
{
   struct kk_image_plane *plane = &image->planes[0];
   struct kk_image_sparse *sparse = &image->sparse_info;

   plane->mtl_handle =
      mtl_new_placement_sparse_texture(dev->mtl_handle, &plane->layout);
   if (!plane->mtl_handle)
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   kk_device_add_buffer_to_residency_set(dev, plane->mtl_handle);
   image->sparse = true;

   sparse->tile = mtl_placement_sparse_tile_size(dev->mtl_handle, &plane->layout);
   sparse->first_tail_level =
      MIN2(mtl_texture_first_mipmap_in_tail(plane->mtl_handle),
           plane->layout.levels);
   sparse->tail_pages =
      sparse->first_tail_level < plane->layout.levels
         ? div_round_up(mtl_texture_tail_size(plane->mtl_handle),
                        MTL_SPARSE_PAGE_SIZE_B)
         : 0;

   /* Report the tail from the first level that no longer fills a whole tile
    * in width or height; we don't set ALIGNED_MIP_SIZE, and D3D12 titles
    * expect packed mips to begin there. Metal packs later for textures with
    * shader write, so a few levels of one tile each sit inside the reported
    * tail; kk_image_opaque_page maps them like any other opaque page. */
   sparse->packed_level = sparse->first_tail_level;
   sparse->packed_page = 0;
   sparse->layer_pages = 0;
   for (uint32_t level = 0; level < sparse->first_tail_level; level++) {
      const uint32_t width = u_minify(plane->layout.width_px, level);
      const uint32_t height = u_minify(plane->layout.height_px, level);
      if (sparse->packed_level == sparse->first_tail_level &&
          (width < sparse->tile.x || height < sparse->tile.y)) {
         sparse->packed_level = level;
         sparse->packed_page = sparse->layer_pages;
      }
      sparse->level_tiles[level] = (struct mtl_size){
         div_round_up(width, sparse->tile.x),
         div_round_up(height, sparse->tile.y),
         1,
      };
      sparse->layer_pages +=
         sparse->level_tiles[level].x * sparse->level_tiles[level].y;
   }
   if (sparse->packed_level == sparse->first_tail_level)
      sparse->packed_page = sparse->layer_pages;
   sparse->layer_pages += sparse->tail_pages;

   return VK_SUCCESS;
}

void
kk_image_finish_sparse(struct kk_device *dev, struct kk_image *image)
{
   if (image->sparse && image->planes[0].mtl_handle) {
      kk_sparse_track_destroy(dev, image->planes[0].mtl_handle);
      kk_device_remove_buffer_from_residency_set(dev,
                                                 image->planes[0].mtl_handle);
   }
}

uint64_t
kk_image_sparse_size_B(const struct kk_image *image)
{
   return (uint64_t)image->sparse_info.layer_pages *
          image->planes[0].layout.layers * MTL_SPARSE_PAGE_SIZE_B;
}

void
kk_image_sparse_memory_requirements(const struct kk_image *image,
                                    VkSparseImageMemoryRequirements *req)
{
   const struct kk_image_sparse *sparse = &image->sparse_info;
   const struct kk_image_layout *layout = &image->planes[0].layout;
   /* Reported tail = Metal's packed tail plus any one-tile levels in front
    * of it (see kk_image_init_sparse) */
   const uint64_t tail_offset_B =
      (uint64_t)sparse->packed_page * MTL_SPARSE_PAGE_SIZE_B;
   const uint64_t tail_size_B =
      (uint64_t)(sparse->layer_pages - sparse->packed_page) *
      MTL_SPARSE_PAGE_SIZE_B;

   *req = (VkSparseImageMemoryRequirements){
      .formatProperties = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .imageGranularity = {sparse->tile.x, sparse->tile.y, sparse->tile.z},
         .flags = MTL_SPARSE_PAGE_SIZE_B == 64u * 1024u
                     ? 0
                     : VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT,
      },
      .imageMipTailFirstLod = sparse->packed_level,
      .imageMipTailSize = tail_size_B,
      .imageMipTailOffset = tail_offset_B,
      .imageMipTailStride =
         layout->layers > 1
            ? (uint64_t)sparse->layer_pages * MTL_SPARSE_PAGE_SIZE_B
            : 0,
   };
}

/* Binds */

/* KK_SPARSE_DEBUG=1: log the Metal mapping updates sparse binds turn into */
static bool
kk_sparse_debug(void)
{
   static int enabled = -1;
   if (enabled < 0)
      enabled = debug_get_bool_option("KK_SPARSE_DEBUG", false);
   return enabled;
}

/* The memory a bind maps pages of, NULL when it unmaps. Imported host
 * pointers have no heap to map pages of: binds to them unmap instead. */
static struct kk_bo *
kk_sparse_bind_bo(VkDeviceMemory memory)
{
   VK_FROM_HANDLE(kk_device_memory, mem, memory);
   if (!mem)
      return NULL;
   if (!mem->bo->mtl_handle) {
      mesa_logw_once("Crispier: sparse binds to imported host memory "
                     "unmap instead");
      return NULL;
   }
   return mem->bo;
}

/* The heap a Metal mapping call gets. Unmapping ignores it, but Metal still
 * needs one. */
static mtl_heap *
kk_sparse_call_heap(struct kk_queue *queue, const struct kk_bo *bo)
{
   return bo ? bo->mtl_handle
             : kk_queue_device(queue)->sparse_unmap_bo->mtl_handle;
}

/* Pages mapped twice.
 *
 * Every mapping update passes kk_sparse_issue_*_ops, which note here which
 * heap page each page of each Metal resource maps, and how many map a heap
 * page. The count is looked at after a submit's updates
 * (kk_sparse_track_check): a page that moves may be mapped at its new place
 * before the old one lets go of it. */
struct kk_sparse_track_res {
   struct hash_table_u64 *pages; /* resource page: heap page's key */
};

/* The key of a heap's page: the address is spread so that no two live heaps'
 * keys meet. Never 0 in practice; a 0 would only not be tracked. */
static uint64_t
kk_sparse_heap_key(const mtl_heap *heap, uint64_t page)
{
   return ((uint64_t)(uintptr_t)heap * 0x9e3779b97f4a7c15ull) ^ page;
}

static uint64_t
kk_sparse_tile_key(const struct mtl_sparse_texture_mapping *m, uint64_t dx,
                   uint64_t dy)
{
   return ((uint64_t)m->slice << 48) | ((uint64_t)m->level << 42) |
          ((uint64_t)(m->origin.y + dy) << 21) | (uint64_t)(m->origin.x + dx);
}

void
kk_sparse_use_alias_barriers(struct kk_device *dev, const char *reason)
{
   if (p_atomic_xchg(&dev->sparse_track.aliased, true))
      return;
   mtl_use_alias_barriers();
   fprintf(stderr, "[kk] sparse: %s: barriers order aliased memory from now on\n",
           reason);
}

/* Adds to the number of resource pages that map a heap page. Under
 * sparse_track.lock */
static void
kk_sparse_track_count(struct kk_device *dev, uint64_t heap_key, int change)
{
   struct hash_table_u64 *counts = dev->sparse_track.counts;
   const intptr_t before =
      (intptr_t)_mesa_hash_table_u64_search(counts, heap_key);
   const intptr_t after = before + change;
   if (after <= 0)
      _mesa_hash_table_u64_remove(counts, heap_key);
   else
      _mesa_hash_table_u64_insert(counts, heap_key, (void *)after);
   if (before == 1 && after == 2)
      dev->sparse_track.shared_pages++;
   else if (before == 2 && after == 1)
      dev->sparse_track.shared_pages--;
}

/* Under sparse_track.lock */
static void
kk_sparse_track_page(struct kk_device *dev, const void *handle, uint64_t page,
                     bool map, uint64_t heap_key)
{
   struct kk_sparse_track_res *res = _mesa_hash_table_u64_search(
      dev->sparse_track.resources, (uint64_t)(uintptr_t)handle);
   if (!res) {
      if (!map)
         return;
      res = rzalloc(NULL, struct kk_sparse_track_res);
      res->pages = _mesa_hash_table_u64_create(res);
      _mesa_hash_table_u64_insert(dev->sparse_track.resources,
                                  (uint64_t)(uintptr_t)handle, res);
   }

   const uint64_t old =
      (uint64_t)(uintptr_t)_mesa_hash_table_u64_search(res->pages, page);
   if (old)
      kk_sparse_track_count(dev, old, -1);
   if (map) {
      _mesa_hash_table_u64_insert(res->pages, page,
                                  (void *)(uintptr_t)heap_key);
      kk_sparse_track_count(dev, heap_key, 1);
   } else if (old) {
      _mesa_hash_table_u64_remove(res->pages, page);
   }
}

/* After a submit's mapping updates */
static void
kk_sparse_track_check(struct kk_device *dev)
{
   if (p_atomic_read(&dev->sparse_track.aliased))
      return;
   simple_mtx_lock(&dev->sparse_track.lock);
   const bool shared = dev->sparse_track.shared_pages > 0;
   simple_mtx_unlock(&dev->sparse_track.lock);
   if (shared)
      kk_sparse_use_alias_barriers(dev, "a page is mapped at two addresses");
}

void
kk_sparse_track_destroy(struct kk_device *dev, const void *handle)
{
   if (!handle || p_atomic_read(&dev->sparse_track.aliased))
      return;
   simple_mtx_lock(&dev->sparse_track.lock);
   struct kk_sparse_track_res *res = _mesa_hash_table_u64_search(
      dev->sparse_track.resources, (uint64_t)(uintptr_t)handle);
   if (res) {
      hash_table_u64_foreach(res->pages, entry)
         kk_sparse_track_count(dev, (uint64_t)(uintptr_t)entry.data, -1);
      _mesa_hash_table_u64_remove(dev->sparse_track.resources,
                                  (uint64_t)(uintptr_t)handle);
      ralloc_free(res);
   }
   simple_mtx_unlock(&dev->sparse_track.lock);
}

/* Metal mapping update order.
 *
 * Metal can crash in updateTextureMappings when one queue gets a texture
 * mapping update, then a buffer-like one (a buffer, a texture buffer or a
 * shader-writable texture), then a texture one
 * again, with nothing else in between. Each queue
 * tracks the classes of its updates since its last separator, a signal and
 * wait of its own event, and puts one in before a texture update that would
 * complete that sequence. kk_queue_bind_sparse issues a submit's buffer-like
 * updates before its texture ones, so a submit needs at most one separator.
 * Separators keep the queue's order and need no host wait. */
enum kk_sparse_order {
   KK_SPARSE_ORDER_NONE = 0,
   KK_SPARSE_ORDER_TEXTURE,
   KK_SPARSE_ORDER_TEXTURE_THEN_BUFFER,
};

/* Whether the image's updates are in the texture class: mapping updates of
 * shader-writable sparse textures count as buffer-like */
static bool
kk_sparse_image_texture_class(const struct kk_device *dev,
                              const struct kk_image *image)
{
   return !(image->planes[0].layout.usage & MTL_TEXTURE_USAGE_SHADER_WRITE);
}

static void
kk_sparse_note_update(struct kk_queue *queue, bool texture_class)
{
   if (!texture_class) {
      if (queue->sparse_order == KK_SPARSE_ORDER_TEXTURE)
         queue->sparse_order = KK_SPARSE_ORDER_TEXTURE_THEN_BUFFER;
      return;
   }
   if (queue->sparse_order == KK_SPARSE_ORDER_TEXTURE_THEN_BUFFER &&
       queue->sparse_order_event) {
      const uint64_t value = ++queue->sparse_order_value;
      mtl_signal_event(queue->mtl_handle, queue->sparse_order_event, value);
      mtl_wait_for_event(queue->mtl_handle, queue->sparse_order_event, value);
      if (unlikely(kk_sparse_debug()))
         fprintf(stderr, "[kk sparse] queue %p: separator %" PRIu64 "\n",
                 queue, value);
   }
   queue->sparse_order = KK_SPARSE_ORDER_TEXTURE;
}

static void
kk_sparse_issue_buffer_ops(struct kk_queue *queue, mtl_buffer *buffer,
                        mtl_heap *heap,
                        const struct mtl_sparse_buffer_mapping *mappings,
                        uint32_t count)
{
   kk_sparse_note_update(queue, false);
   if (unlikely(kk_sparse_debug())) {
      for (uint32_t i = 0; i < count; i++)
         fprintf(stderr, "[kk sparse] buffer %p heap %p: %s pages %" PRIu64
                 "+%" PRIu64 " -> heap page %" PRIu64 "\n",
                 buffer, heap, mappings[i].map ? "map" : "unmap",
                 (uint64_t)mappings[i].first_page,
                 (uint64_t)mappings[i].page_count,
                 (uint64_t)mappings[i].heap_page);
   }
   struct kk_device *dev = kk_queue_device(queue);
   if (buffer != queue->sparse_flush_buffer &&
       !p_atomic_read(&dev->sparse_track.aliased)) {
      simple_mtx_lock(&dev->sparse_track.lock);
      for (uint32_t i = 0; i < count; i++) {
         for (uint64_t p = 0; p < mappings[i].page_count; p++)
            kk_sparse_track_page(
               dev, buffer, mappings[i].first_page + p, mappings[i].map,
               kk_sparse_heap_key(heap, mappings[i].heap_page + p));
      }
      simple_mtx_unlock(&dev->sparse_track.lock);
   }
   mtl_command_queue_update_buffer_mappings(queue->mtl_handle, buffer, heap,
                                            mappings, count);
}

static void
kk_sparse_issue_texture_ops(struct kk_queue *queue, mtl_texture *texture,
                         mtl_heap *heap,
                         const struct mtl_sparse_texture_mapping *mappings,
                         uint32_t count, bool texture_class)
{
   kk_sparse_note_update(queue, texture_class);
   struct kk_device *dev = kk_queue_device(queue);
   if (!p_atomic_read(&dev->sparse_track.aliased)) {
      simple_mtx_lock(&dev->sparse_track.lock);
      for (uint32_t i = 0; i < count; i++) {
         const struct mtl_sparse_texture_mapping *m = &mappings[i];
         for (uint64_t y = 0; y < m->size.y; y++) {
            for (uint64_t x = 0; x < m->size.x; x++)
               kk_sparse_track_page(
                  dev, texture, kk_sparse_tile_key(m, x, y), m->map,
                  kk_sparse_heap_key(heap,
                                     m->heap_page + y * m->size.x + x));
         }
      }
      simple_mtx_unlock(&dev->sparse_track.lock);
   }
   mtl_command_queue_update_texture_mappings(queue->mtl_handle, texture, heap,
                                             mappings, count);
}

/* Page tables */

struct kk_sparse_slot {
   uint64_t heap_page;
   struct kk_bo *bo; /* NULL when the page maps nothing */
};

struct kk_sparse_pagemap {
   uint64_t page_count;
   /* One for the buffer, one per texel view */
   uint32_t refs;
   /* Texel views following these pages (struct kk_buffer_view, sparse.link) */
   struct list_head views;
   simple_mtx_t lock;
   struct kk_sparse_slot slot[];
};

struct kk_sparse_retired {
   struct kk_bo *bo;
   uint64_t value;
};

/* Drops a page's memory reference once the queue is past the current bind
 * submit (kk_queue_bind_sparse signals the value). */
static void
kk_sparse_retire(struct kk_queue *queue, struct kk_bo *bo)
{
   if (!queue->sparse_retire_event) {
      kk_bo_unref(kk_queue_device(queue), bo);
      return;
   }
   const struct kk_sparse_retired retired = {
      .bo = bo,
      .value = queue->sparse_retire_value + 1,
   };
   util_dynarray_append(&queue->sparse_retired, retired);
}

static void
kk_sparse_release_retired(struct kk_queue *queue, bool all)
{
   const uint32_t count =
      util_dynarray_num_elements(&queue->sparse_retired,
                                 struct kk_sparse_retired);
   if (!count)
      return;
   const uint64_t done =
      all ? UINT64_MAX
          : mtl_shared_event_get_signaled_value(queue->sparse_retire_event);
   struct kk_sparse_retired *entries =
      util_dynarray_begin(&queue->sparse_retired);
   uint32_t kept = 0;
   for (uint32_t i = 0; i < count; i++) {
      if (entries[i].value <= done)
         kk_bo_unref(kk_queue_device(queue), entries[i].bo);
      else
         entries[kept++] = entries[i];
   }
   /* Shrinking: no allocation */
   queue->sparse_retired.size = kept * sizeof(struct kk_sparse_retired);
}

static void
kk_sparse_pagemap_unref(struct kk_device *dev, struct kk_sparse_pagemap *table)
{
   if (p_atomic_dec_return(&table->refs))
      return;
   /* Destroying the buffer and its views means the GPU is done with them */
   for (uint64_t p = 0; p < table->page_count; p++) {
      if (table->slot[p].bo)
         kk_bo_unref(dev, table->slot[p].bo);
   }
   simple_mtx_destroy(&table->lock);
   free(table);
}

void
kk_sparse_pages_attach(struct kk_device *dev, struct kk_buffer *buffer)
{
   const uint64_t page_count =
      DIV_ROUND_UP(buffer->vk.size, MTL_SPARSE_PAGE_SIZE_B);
   struct kk_sparse_pagemap *table =
      calloc(1, sizeof(*table) + page_count * sizeof(table->slot[0]));
   if (!table) {
      mesa_logw_once("Crispier: no memory for a sparse buffer's page "
                     "table: its texel views read as null");
      buffer->page_map = NULL;
      return;
   }
   table->refs = 1;
   simple_mtx_init(&table->lock, mtx_plain);
   list_inithead(&table->views);
   table->page_count = page_count;
   buffer->page_map = table;
}

void
kk_sparse_pages_detach(struct kk_device *dev, struct kk_buffer *buffer)
{
   if (buffer->page_map)
      kk_sparse_pagemap_unref(dev, buffer->page_map);
   buffer->page_map = NULL;
}

/* Texel views */

bool
kk_sparse_view_create(struct kk_device *dev, struct kk_buffer_view *view,
                           struct kk_buffer *buffer, uint32_t elements,
                           uint32_t mtl_format, uint32_t usage)
{
   struct kk_sparse_pagemap *table = buffer->page_map;
   const uint64_t page_B = MTL_SPARSE_PAGE_SIZE_B;
   const uint64_t offset_B = kk_buffer_mtl_offset(buffer, view->vk.offset);
   const uint32_t texel_B =
      util_format_get_blocksize(vk_format_to_pipe_format(view->vk.format));
   if (!table || elements == 0)
      return false;
   if (offset_B % page_B || page_B % texel_B) {
      mesa_logw_once("Crispier: a texel buffer view of a sparse buffer "
                     "that doesn't start on a sparse page, or whose texel "
                     "size doesn't divide the page, reads as null");
      return false;
   }

   /* A placement sparse texture buffer's tile t is the t-th page worth of
    * texels (measured: the texture-type tile query reports 2D shapes for
    * texture buffers, which don't apply), so tile t maps buffer page
    * first_page + t one to one */
   const uint64_t tile_texels = page_B / texel_B;

   mtl_texture *texture = mtl_new_placement_sparse_texture_buffer(
      dev->mtl_handle, mtl_format, elements, usage);
   if (!texture) {
      mesa_logw_once("Crispier: Metal made no sparse texture buffer for a "
                     "texel buffer view of a sparse buffer: it reads as "
                     "null");
      return false;
   }
   kk_device_add_buffer_to_residency_set(dev, texture);
   /* The view's tiles are at other addresses than the buffer's pages. Now, not
    * when they are mapped: command buffers recorded before that use both */
   kk_sparse_use_alias_barriers(dev, "a texel view of a sparse buffer");

   view->mtl_texel_buffer_handle = texture;
   view->texel_buffer_gpu_id = mtl_texture_get_gpu_resource_id(texture);
   view->sparse.table = table;
   view->sparse.first_page = offset_B / page_B;
   view->sparse.tile_count =
      MIN2(DIV_ROUND_UP((uint64_t)elements, tile_texels),
           table->page_count - MIN2(view->sparse.first_page,
                                    table->page_count));
   view->sparse.queues_mapped = 0;
   view->sparse.is_pending = false;
   p_atomic_inc(&table->refs);

   /* Later binds update it from now on; mappings already in the table go
    * out at each queue's next submit (kk_sparse_queue_pre_submit) */
   bool mapped = false;
   simple_mtx_lock(&table->lock);
   list_addtail(&view->sparse.link, &table->views);
   for (uint64_t t = 0; t < view->sparse.tile_count && !mapped; t++)
      mapped = table->slot[view->sparse.first_page + t].bo != NULL;
   simple_mtx_unlock(&table->lock);

   if (mapped) {
      simple_mtx_lock(&dev->sparse_views.lock);
      list_addtail(&view->sparse.pending, &dev->sparse_views.pending);
      view->sparse.is_pending = true;
      p_atomic_inc(&dev->sparse_views.pending_count);
      simple_mtx_unlock(&dev->sparse_views.lock);
   }
   return true;
}

void
kk_sparse_view_destroy(struct kk_device *dev,
                             struct kk_buffer_view *view)
{
   struct kk_sparse_pagemap *table = view->sparse.table;
   if (!table)
      return;

   simple_mtx_lock(&dev->sparse_views.lock);
   if (view->sparse.is_pending) {
      list_del(&view->sparse.pending);
      view->sparse.is_pending = false;
      p_atomic_dec(&dev->sparse_views.pending_count);
   }
   simple_mtx_unlock(&dev->sparse_views.lock);

   simple_mtx_lock(&table->lock);
   list_del(&view->sparse.link);
   simple_mtx_unlock(&table->lock);

   kk_sparse_track_destroy(dev, view->mtl_texel_buffer_handle);
   kk_device_remove_buffer_from_residency_set(dev,
                                              view->mtl_texel_buffer_handle);
   view->sparse.table = NULL;
   kk_sparse_pagemap_unref(dev, table);
}

/* Appends the mapping of a view's tiles over the pages [first, first + count)
 * of a run that maps them from heap_page on, merging it into the last
 * operation where tiles and heap pages continue it */
static void
kk_sparse_view_append(struct util_dynarray *ops,
                      const struct kk_buffer_view *view, uint64_t first,
                      uint64_t count, bool map, uint64_t heap_page)
{
   const uint64_t lo = MAX2(first, view->sparse.first_page);
   const uint64_t hi =
      MIN2(first + count, view->sparse.first_page + view->sparse.tile_count);
   if (lo >= hi)
      return;
   const struct mtl_sparse_texture_mapping op = {
      .map = map,
      .origin = {lo - view->sparse.first_page, 0, 0},
      .size = {hi - lo, 1, 1},
      .heap_page = map ? heap_page + (lo - first) : 0,
   };
   struct mtl_sparse_texture_mapping *last =
      util_dynarray_num_elements(ops, struct mtl_sparse_texture_mapping)
         ? util_dynarray_top_ptr(ops, struct mtl_sparse_texture_mapping)
         : NULL;
   if (last && last->map == op.map &&
       last->origin.x + last->size.x == op.origin.x &&
       (!op.map || last->heap_page + last->size.x == op.heap_page)) {
      last->size.x += op.size.x;
      return;
   }
   util_dynarray_append(ops, op);
}

/* One page run of a buffer bind, as the view updates replay it */
struct kk_sparse_run {
   uint64_t first_page;
   uint64_t page_count;
   uint64_t heap_page;
   struct kk_bo *bo; /* NULL: unmap */
};

/* Replays a buffer bind's runs, in order, on one view: one Metal call per
 * stretch of runs on the same heap. Under the table's lock. */
static void
kk_sparse_view_apply(struct kk_queue *queue, const struct kk_buffer_view *view,
                     const struct kk_sparse_run *runs, uint32_t run_count,
                     struct util_dynarray *ops)
{
   const struct kk_bo *call_bo = NULL;
   util_dynarray_clear(ops);
   for (uint32_t i = 0; i <= run_count; i++) {
      const struct kk_sparse_run *run = i < run_count ? &runs[i] : NULL;
      if ((!run || run->bo != call_bo) && ops->size) {
         if (unlikely(kk_sparse_debug()))
            fprintf(stderr, "[kk sparse] view %p: %u tile ops\n", view,
                    (unsigned)util_dynarray_num_elements(
                       ops, struct mtl_sparse_texture_mapping));
         kk_sparse_issue_texture_ops(
            queue, view->mtl_texel_buffer_handle,
            kk_sparse_call_heap(queue, call_bo), util_dynarray_begin(ops),
            util_dynarray_num_elements(ops, struct mtl_sparse_texture_mapping),
            false);
         util_dynarray_clear(ops);
      }
      if (!run)
         break;
      call_bo = run->bo;
      kk_sparse_view_append(ops, view, run->first_page, run->page_count,
                            run->bo != NULL, run->heap_page);
   }
}

/* Returns whether any of the binds unmapped pages */
static bool
kk_bind_sparse_buffer(struct kk_queue *queue,
                      const VkSparseBufferMemoryBindInfo *info)
{
   VK_FROM_HANDLE(kk_buffer, buffer, info->buffer);
   struct kk_sparse_pagemap *table = buffer->page_map;
   const uint64_t page_B = MTL_SPARSE_PAGE_SIZE_B;

   /* Consecutive binds to the same heap go in one Metal call (games often bind
    * a tile at a time); pages contiguous in both buffer and heap merge */
   struct util_dynarray mappings = UTIL_DYNARRAY_INIT;
   struct util_dynarray runs = UTIL_DYNARRAY_INIT;
   const struct kk_bo *call_bo = NULL;
   bool any_unmap = false;

   if (table)
      simple_mtx_lock(&table->lock);

   for (uint32_t i = 0; i <= info->bindCount; i++) {
      const VkSparseMemoryBind *bind = i < info->bindCount ? &info->pBinds[i] : NULL;
      struct kk_bo *bo = bind ? kk_sparse_bind_bo(bind->memory) : NULL;
      if ((!bind || bo != call_bo) && mappings.size) {
         kk_sparse_issue_buffer_ops(
            queue, buffer->metal.handle, kk_sparse_call_heap(queue, call_bo),
            util_dynarray_begin(&mappings),
            util_dynarray_num_elements(&mappings,
                                       struct mtl_sparse_buffer_mapping));
         util_dynarray_clear(&mappings);
      }
      if (!bind)
         break;
      call_bo = bo;
      const struct mtl_sparse_buffer_mapping mapping = {
         .map = bo != NULL,
         .first_page = bind->resourceOffset / page_B,
         .page_count = div_round_up(bind->size, page_B),
         .heap_page = bo ? bind->memoryOffset / page_B : 0,
      };
      any_unmap |= !mapping.map;

      if (table) {
         /* The table, and the run the views replay */
         const uint64_t end =
            MIN2(mapping.first_page + mapping.page_count, table->page_count);
         for (uint64_t p = mapping.first_page; p < end; p++) {
            struct kk_sparse_slot *page = &table->slot[p];
            if (bo)
               kk_bo_ref(bo);
            if (page->bo)
               kk_sparse_retire(queue, page->bo);
            page->bo = bo;
            page->heap_page = bo ? mapping.heap_page + (p - mapping.first_page)
                                 : 0;
         }
         const struct kk_sparse_run run = {
            .first_page = mapping.first_page,
            .page_count = mapping.page_count,
            .heap_page = mapping.heap_page,
            .bo = bo,
         };
         util_dynarray_append(&runs, run);
      }

      struct mtl_sparse_buffer_mapping *last =
         mappings.size ? util_dynarray_top_ptr(&mappings,
                                               struct mtl_sparse_buffer_mapping)
                       : NULL;
      if (last && last->map == mapping.map &&
          last->first_page + last->page_count == mapping.first_page &&
          (!mapping.map ||
           last->heap_page + last->page_count == mapping.heap_page)) {
         last->page_count += mapping.page_count;
         continue;
      }
      util_dynarray_append(&mappings, mapping);
   }

   if (table) {
      struct util_dynarray ops = UTIL_DYNARRAY_INIT;
      list_for_each_entry(struct kk_buffer_view, view, &table->views,
                          sparse.link) {
         kk_sparse_view_apply(
            queue, view, util_dynarray_begin(&runs),
            util_dynarray_num_elements(&runs, struct kk_sparse_run), &ops);
      }
      util_dynarray_fini(&ops);
      simple_mtx_unlock(&table->lock);
   }

   util_dynarray_fini(&runs);
   util_dynarray_fini(&mappings);
   return any_unmap;
}

/* Metal can leave the unmaps of a buffer mapping update pending as long as no
 * other mapping operation follows them on the queue: reads after the bind
 * still see the old memory. Unmap and map again the queue's own one-page
 * sparse buffer to make it apply them. One Metal call per bind submit with
 * buffer unmaps, none otherwise. */
static void
kk_sparse_flush_unmaps(struct kk_queue *queue)
{
   if (!queue->sparse_flush_buffer)
      return;
   const struct mtl_sparse_buffer_mapping ops[] = {
      {.map = false, .first_page = 0, .page_count = 1, .heap_page = 0},
      {.map = true, .first_page = 0, .page_count = 1, .heap_page = 0},
   };
   if (unlikely(kk_sparse_debug()))
      fprintf(stderr, "[kk sparse] queue %p: unmap flush\n", queue);
   kk_sparse_issue_buffer_ops(queue, queue->sparse_flush_buffer,
                           kk_queue_device(queue)->sparse_unmap_bo->mtl_handle,
                           ops, ARRAY_SIZE(ops));
}

/* Mapping of one page of a sparse image's opaque address space */
static struct mtl_sparse_texture_mapping
kk_image_opaque_page(const struct kk_image *image, uint64_t page)
{
   const struct kk_image_sparse *sparse = &image->sparse_info;
   struct mtl_sparse_texture_mapping mapping = {
      .size = {1, 1, 1},
      .slice = page / sparse->layer_pages,
   };

   uint64_t in_layer = page % sparse->layer_pages;
   for (uint32_t level = 0; level < sparse->first_tail_level; level++) {
      const struct mtl_size tiles = sparse->level_tiles[level];
      const uint64_t level_pages = (uint64_t)tiles.x * tiles.y;
      if (in_layer < level_pages) {
         mapping.level = level;
         mapping.origin = (struct mtl_origin){in_layer % tiles.x,
                                              in_layer / tiles.x, 0};
         return mapping;
      }
      in_layer -= level_pages;
   }

   /* Mip tail: Metal counts its tiles along X */
   mapping.level = sparse->first_tail_level;
   mapping.origin = (struct mtl_origin){in_layer, 0, 0};
   return mapping;
}

static void
kk_bind_sparse_image_opaque(struct kk_queue *queue,
                            const VkSparseImageOpaqueMemoryBindInfo *info)
{
   VK_FROM_HANDLE(kk_image, image, info->image);
   const bool texture_class =
      kk_sparse_image_texture_class(kk_queue_device(queue), image);
   struct util_dynarray mappings = UTIL_DYNARRAY_INIT;

   for (uint32_t i = 0; i < info->bindCount; i++) {
      const VkSparseMemoryBind *bind = &info->pBinds[i];
      struct kk_bo *bo = kk_sparse_bind_bo(bind->memory);
      const uint64_t first = bind->resourceOffset / MTL_SPARSE_PAGE_SIZE_B;
      const uint64_t count = div_round_up(bind->size, MTL_SPARSE_PAGE_SIZE_B);

      util_dynarray_clear(&mappings);
      for (uint64_t p = 0; p < count; p++) {
         struct mtl_sparse_texture_mapping mapping =
            kk_image_opaque_page(image, first + p);
         mapping.map = bo != NULL;
         mapping.heap_page = bind->memoryOffset / MTL_SPARSE_PAGE_SIZE_B + p;

         /* Pages along a row of a level's tiles join the previous region:
          * Metal gives a region's tiles heap pages in X order, so they stay
          * consecutive. One operation per row instead of one per page. */
         struct mtl_sparse_texture_mapping *last =
            util_dynarray_num_elements(&mappings,
                                       struct mtl_sparse_texture_mapping)
               ? util_dynarray_top_ptr(&mappings,
                                       struct mtl_sparse_texture_mapping)
               : NULL;
         if (last && mapping.level < image->sparse_info.first_tail_level &&
             last->level == mapping.level && last->slice == mapping.slice &&
             last->size.y == 1 && last->origin.y == mapping.origin.y &&
             last->origin.x + last->size.x == mapping.origin.x &&
             last->heap_page + last->size.x == mapping.heap_page) {
            last->size.x++;
            continue;
         }
         util_dynarray_append(&mappings, mapping);
      }

      kk_sparse_issue_texture_ops(
         queue, image->planes[0].mtl_handle, kk_sparse_call_heap(queue, bo),
         util_dynarray_begin(&mappings),
         util_dynarray_num_elements(&mappings,
                                    struct mtl_sparse_texture_mapping),
         texture_class);
   }

   util_dynarray_fini(&mappings);
}

static void
kk_bind_sparse_image(struct kk_queue *queue,
                     const VkSparseImageMemoryBindInfo *info)
{
   VK_FROM_HANDLE(kk_image, image, info->image);
   const struct mtl_size tile = image->sparse_info.tile;
   const bool texture_class =
      kk_sparse_image_texture_class(kk_queue_device(queue), image);

   /* Consecutive binds to the same heap go in one Metal call */
   struct util_dynarray mappings = UTIL_DYNARRAY_INIT;
   const struct kk_bo *call_bo = NULL;
   for (uint32_t i = 0; i <= info->bindCount; i++) {
      const VkSparseImageMemoryBind *bind = i < info->bindCount ? &info->pBinds[i] : NULL;
      struct kk_bo *bo = bind ? kk_sparse_bind_bo(bind->memory) : NULL;
      if ((!bind || bo != call_bo) && mappings.size) {
         kk_sparse_issue_texture_ops(
            queue, image->planes[0].mtl_handle,
            kk_sparse_call_heap(queue, call_bo),
            util_dynarray_begin(&mappings),
            util_dynarray_num_elements(&mappings,
                                       struct mtl_sparse_texture_mapping),
            texture_class);
         util_dynarray_clear(&mappings);
      }
      if (!bind)
         break;
      call_bo = bo;

      /* Metal assigns heap pages to the region's tiles in X, Y, Z order */
      const struct mtl_sparse_texture_mapping mapping = {
         .map = bo != NULL,
         .origin = {bind->offset.x / tile.x, bind->offset.y / tile.y,
                    bind->offset.z / tile.z},
         .size = {div_round_up(bind->extent.width, tile.x),
                  div_round_up(bind->extent.height, tile.y),
                  div_round_up(bind->extent.depth, tile.z)},
         .level = bind->subresource.mipLevel,
         .slice = bind->subresource.arrayLayer,
         .heap_page = bind->memoryOffset / MTL_SPARSE_PAGE_SIZE_B,
      };
      util_dynarray_append(&mappings, mapping);
   }
   util_dynarray_fini(&mappings);
}

void
kk_queue_bind_sparse(struct kk_queue *queue,
                     const struct vk_queue_submit *submit)
{
   struct kk_device *dev = kk_queue_device(queue);
   const uint32_t retired_before =
      util_dynarray_num_elements(&queue->sparse_retired,
                                 struct kk_sparse_retired);

   /* Buffer-like updates first (buffers, their views, the unmap flush), then
    * images: writable ones (buffer-like) before
    * the rest. Different resources don't order against each other; each
    * resource keeps its binds' order. */
   bool buffer_unmaps = false;
   for (uint32_t i = 0; i < submit->buffer_bind_count; i++)
      buffer_unmaps |= kk_bind_sparse_buffer(queue, &submit->buffer_binds[i]);
   if (buffer_unmaps)
      kk_sparse_flush_unmaps(queue);

   for (uint32_t pass = 0; pass < 2; pass++) {
      const bool texture_class = pass == 1;
      for (uint32_t i = 0; i < submit->image_opaque_bind_count; i++) {
         VK_FROM_HANDLE(kk_image, image, submit->image_opaque_binds[i].image);
         if (kk_sparse_image_texture_class(dev, image) == texture_class)
            kk_bind_sparse_image_opaque(queue, &submit->image_opaque_binds[i]);
      }
      for (uint32_t i = 0; i < submit->image_bind_count; i++) {
         VK_FROM_HANDLE(kk_image, image, submit->image_binds[i].image);
         if (kk_sparse_image_texture_class(dev, image) == texture_class)
            kk_bind_sparse_image(queue, &submit->image_binds[i]);
      }
   }

   kk_sparse_track_check(dev);

   /* Pages that stopped mapping memory: their references go once the queue
    * signals past this point */
   if (util_dynarray_num_elements(&queue->sparse_retired,
                                  struct kk_sparse_retired) > retired_before) {
      queue->sparse_retire_value++;
      mtl_signal_event(queue->mtl_handle, queue->sparse_retire_event,
                       queue->sparse_retire_value);
   }
}

/* Issues the table's mappings of a view created since this queue's last
 * submit. Under dev->sparse_views.lock. */
static bool
kk_sparse_view_map_table(struct kk_queue *queue, struct kk_buffer_view *view)
{
   struct kk_sparse_pagemap *table = view->sparse.table;
   struct util_dynarray ops = UTIL_DYNARRAY_INIT;
   const struct kk_bo *call_bo = NULL;
   bool issued = false;

   simple_mtx_lock(&table->lock);
   for (uint64_t t = 0; t <= view->sparse.tile_count; t++) {
      const struct kk_sparse_slot *page =
         t < view->sparse.tile_count
            ? &table->slot[view->sparse.first_page + t]
            : NULL;
      if ((!page || page->bo != call_bo) && ops.size) {
         kk_sparse_issue_texture_ops(
            queue, view->mtl_texel_buffer_handle, call_bo->mtl_handle,
            util_dynarray_begin(&ops),
            util_dynarray_num_elements(&ops, struct mtl_sparse_texture_mapping),
            false);
         util_dynarray_clear(&ops);
         issued = true;
      }
      if (!page)
         break;
      if (!page->bo)
         continue;
      call_bo = page->bo;
      kk_sparse_view_append(&ops, view, view->sparse.first_page + t, 1, true,
                            page->heap_page);
   }
   simple_mtx_unlock(&table->lock);
   util_dynarray_fini(&ops);
   return issued;
}

bool
kk_sparse_queue_pre_submit(struct kk_queue *queue)
{
   struct kk_device *dev = kk_queue_device(queue);
   if (!queue->sparse_retire_event)
      return false;

   kk_sparse_release_retired(queue, false);

   if (!p_atomic_read(&dev->sparse_views.pending_count))
      return false;

   bool issued = false;
   simple_mtx_lock(&dev->sparse_views.lock);
   list_for_each_entry_safe(struct kk_buffer_view, view,
                            &dev->sparse_views.pending, sparse.pending) {
      if (view->sparse.queues_mapped & queue->sparse_bit)
         continue;
      issued |= kk_sparse_view_map_table(queue, view);
      view->sparse.queues_mapped |= queue->sparse_bit;
      if ((view->sparse.queues_mapped & dev->sparse_views.all_queues) ==
          dev->sparse_views.all_queues) {
         list_del(&view->sparse.pending);
         view->sparse.is_pending = false;
         p_atomic_dec(&dev->sparse_views.pending_count);
      }
   }
   simple_mtx_unlock(&dev->sparse_views.lock);
   return issued;
}

VkResult
kk_sparse_queue_setup(struct kk_device *dev, struct kk_queue *queue)
{
   queue->sparse_flush_buffer = NULL;
   queue->sparse_order = KK_SPARSE_ORDER_NONE;
   queue->sparse_order_event = NULL;
   queue->sparse_order_value = 0;
   queue->sparse_retire_event = NULL;
   queue->sparse_retire_value = 0;
   queue->sparse_retired = (struct util_dynarray)UTIL_DYNARRAY_INIT;

   if (!dev->sparse_unmap_bo || !dev->vk.enabled_features.sparseBinding)
      return VK_SUCCESS;

   queue->sparse_flush_buffer =
      mtl_new_placement_sparse_buffer(dev->mtl_handle, MTL_SPARSE_PAGE_SIZE_B);
   queue->sparse_order_event = mtl_new_event(dev->mtl_handle);
   queue->sparse_retire_event = mtl_new_shared_event(dev->mtl_handle);
   if (queue->sparse_flush_buffer)
      kk_device_add_buffer_to_residency_set(dev, queue->sparse_flush_buffer);
   if (!queue->sparse_flush_buffer || !queue->sparse_order_event ||
       !queue->sparse_retire_event) {
      kk_sparse_queue_teardown(dev, queue);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   return VK_SUCCESS;
}

void
kk_sparse_queue_teardown(struct kk_device *dev, struct kk_queue *queue)
{
   if (queue->sparse_retire_event && queue->sparse_retire_value) {
      /* Bounded: a lost device never signals */
      mtl_shared_event_wait_until_signaled_value(
         queue->sparse_retire_event, queue->sparse_retire_value, 2000);
   }
   kk_sparse_release_retired(queue, true);
   util_dynarray_fini(&queue->sparse_retired);

   if (queue->sparse_flush_buffer) {
      kk_device_remove_buffer_from_residency_set(dev,
                                                 queue->sparse_flush_buffer);
      mtl_release(queue->sparse_flush_buffer);
      queue->sparse_flush_buffer = NULL;
   }
   if (queue->sparse_order_event)
      mtl_release(queue->sparse_order_event);
   queue->sparse_order_event = NULL;
   if (queue->sparse_retire_event)
      mtl_release(queue->sparse_retire_event);
   queue->sparse_retire_event = NULL;
}

void
kk_sparse_device_setup(struct kk_device *dev)
{
   simple_mtx_init(&dev->sparse_views.lock, mtx_plain);
   list_inithead(&dev->sparse_views.pending);
   dev->sparse_views.pending_count = 0;
   dev->sparse_views.all_queues = 0;
   simple_mtx_init(&dev->sparse_track.lock, mtx_plain);
   dev->sparse_track.resources = _mesa_hash_table_u64_create(NULL);
   dev->sparse_track.counts = _mesa_hash_table_u64_create(NULL);
   dev->sparse_track.shared_pages = 0;
   dev->sparse_track.aliased = false;
}

void
kk_sparse_device_teardown(struct kk_device *dev)
{
   simple_mtx_destroy(&dev->sparse_views.lock);
   hash_table_u64_foreach(dev->sparse_track.resources, entry)
      ralloc_free(entry.data);
   _mesa_hash_table_u64_destroy(dev->sparse_track.resources);
   _mesa_hash_table_u64_destroy(dev->sparse_track.counts);
   simple_mtx_destroy(&dev->sparse_track.lock);
}

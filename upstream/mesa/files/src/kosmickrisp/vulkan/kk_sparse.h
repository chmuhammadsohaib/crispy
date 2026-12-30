/*
 * SPDX-License-Identifier: MIT
 */

#ifndef KK_SPARSE_H
#define KK_SPARSE_H 1

#include "kk_private.h"

struct kk_buffer;
struct kk_buffer_view;
struct kk_device;
struct kk_image;
struct kk_physical_device;
struct kk_queue;
struct vk_queue_submit;

bool kk_sparse_image_create_supported(
   const struct kk_physical_device *pdev,
   const VkPhysicalDeviceImageFormatInfo2 *info);

void kk_sparse_image_format_properties(
   struct kk_physical_device *pdev,
   const VkPhysicalDeviceSparseImageFormatInfo2 *info, uint32_t *count,
   VkSparseImageFormatProperties2 *properties);

VkResult kk_image_init_sparse(struct kk_device *dev, struct kk_image *image);
void kk_image_finish_sparse(struct kk_device *dev, struct kk_image *image);
uint64_t kk_image_sparse_size_B(const struct kk_image *image);
void kk_image_sparse_memory_requirements(const struct kk_image *image,
                                         VkSparseImageMemoryRequirements *req);

void kk_queue_bind_sparse(struct kk_queue *queue,
                          const struct vk_queue_submit *submit);

/* Sparse buffers keep a table of what each page maps (struct
 * kk_sparse_pagemap): the memory, with a reference that keeps its heap alive
 * past vkFreeMemory, and the heap page. Texel buffer views of a sparse buffer
 * are placement sparse texture buffers whose tiles get the same mappings as
 * the buffer pages they cover, by every bind and, for views created after
 * binds, from the table. */
void kk_sparse_pages_attach(struct kk_device *dev, struct kk_buffer *buffer);
void kk_sparse_pages_detach(struct kk_device *dev, struct kk_buffer *buffer);

/* Gives a view of a sparse buffer its sparse texture buffer. False when the
 * view can't follow the buffer's pages (start not on a page, a texel size
 * that doesn't divide the page, no table or no texture): it reads as null
 * then (kk_CreateBufferView). */
bool kk_sparse_view_create(struct kk_device *dev,
                                struct kk_buffer_view *view,
                                struct kk_buffer *buffer, uint32_t elements,
                                uint32_t mtl_format, uint32_t usage);
void kk_sparse_view_destroy(struct kk_device *dev,
                                  struct kk_buffer_view *view);

/* Per-queue sparse state (kk_queue_init, kk_queue_finish), with
 * sparseBinding */
VkResult kk_sparse_queue_setup(struct kk_device *dev, struct kk_queue *queue);
void kk_sparse_queue_teardown(struct kk_device *dev, struct kk_queue *queue);

/* Start of every submit, before its waits: drops the memory references of
 * pages whose old mappings the GPU is done with, and maps the texel views
 * created since this queue's last submit. True if it issued mapping
 * updates, which then need the bind barrier. */
bool kk_sparse_queue_pre_submit(struct kk_queue *queue);

/* Barriers only order memory seen at two addresses once they are told to
 * (mtl_use_alias_barriers), which happens when a bind maps a heap page that
 * is still mapped elsewhere, or when an app says it will (`reason`). A sparse
 * resource's destruction drops its mappings (`handle`: its Metal object). */
void kk_sparse_use_alias_barriers(struct kk_device *dev, const char *reason);
void kk_sparse_track_destroy(struct kk_device *dev, const void *handle);

void kk_sparse_device_setup(struct kk_device *dev);
void kk_sparse_device_teardown(struct kk_device *dev);

#endif /* KK_SPARSE_H */

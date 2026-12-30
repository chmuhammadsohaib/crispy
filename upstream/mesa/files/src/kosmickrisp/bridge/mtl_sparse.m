/*
 * SPDX-License-Identifier: MIT
 */

#include "mtl_sparse.h"

#include "kk_private.h"

#include <Metal/MTL4CommandQueue.h>
#include <Metal/MTLDevice.h>
#include <Metal/MTLHeap.h>
#include <Metal/MTLTexture.h>

static uint32_t sparse_page_size_B = 16u * 1024u;

uint32_t
mtl_sparse_page_size_B(void)
{
   return sparse_page_size_B;
}

void
mtl_sparse_set_page_size_B(uint32_t size_B)
{
   sparse_page_size_B = size_B;
}

MTLSparsePageSize
mtl_sparse_page_size(void)
{
   return sparse_page_size_B == 64u * 1024u ? MTLSparsePageSize64
                                           : MTLSparsePageSize16;
}

mtl_heap *
mtl_new_sparse_backing_heap(mtl_device *device, uint64_t size_B)
{
   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      MTLHeapDescriptor *descriptor = [[MTLHeapDescriptor new] autorelease];
      descriptor.type = MTLHeapTypePlacement;
      descriptor.storageMode = MTLStorageModePrivate;
      descriptor.hazardTrackingMode = MTLHazardTrackingModeUntracked;
      descriptor.size = size_B;
      descriptor.maxCompatiblePlacementSparsePageSize = mtl_sparse_page_size();
      return [dev newHeapWithDescriptor:descriptor];
   }
}

mtl_buffer *
mtl_new_placement_sparse_buffer(mtl_device *device, uint64_t size_B)
{
   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      return [dev newBufferWithLength:size_B
                              options:MTLResourceStorageModePrivate |
                                      MTLResourceHazardTrackingModeUntracked
              placementSparsePageSize:mtl_sparse_page_size()];
   }
}

mtl_texture *
mtl_new_placement_sparse_texture_buffer(mtl_device *device, uint32_t format,
                                        uint64_t width, uint32_t usage)
{
   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
         textureBufferDescriptorWithPixelFormat:(MTLPixelFormat)format
                                          width:width
                                resourceOptions:MTLResourceStorageModePrivate
                                          usage:(MTLTextureUsage)usage];
      descriptor.hazardTrackingMode = MTLHazardTrackingModeUntracked;
      descriptor.placementSparsePageSize = mtl_sparse_page_size();
      return [dev newTextureWithDescriptor:descriptor];
   }
}

uint64_t
mtl_texture_tail_size(mtl_texture *texture)
{
   @autoreleasepool {
      return ((id<MTLTexture>)texture).tailSizeInBytes;
   }
}

void
mtl_command_queue_update_buffer_mappings(
   mtl_command_queue *queue, mtl_buffer *buffer, mtl_heap *heap,
   const struct mtl_sparse_buffer_mapping *mappings, uint32_t count)
{
   @autoreleasepool {
      MTL4UpdateSparseBufferMappingOperation *ops =
         malloc(count * sizeof(*ops));
      if (!ops)
         return;
      for (uint32_t i = 0; i < count; i++) {
         ops[i] = (MTL4UpdateSparseBufferMappingOperation){
            .mode = mappings[i].map ? MTLSparseTextureMappingModeMap
                                    : MTLSparseTextureMappingModeUnmap,
            .bufferRange = NSMakeRange(mappings[i].first_page, mappings[i].page_count),
            .heapOffset = mappings[i].heap_page,
         };
      }
      [(id<MTL4CommandQueue>)queue updateBufferMappings:(id<MTLBuffer>)buffer
                                                   heap:(id<MTLHeap>)heap
                                             operations:ops
                                                  count:count];
      free(ops);
   }
}

void
mtl_command_queue_update_texture_mappings(
   mtl_command_queue *queue, mtl_texture *texture, mtl_heap *heap,
   const struct mtl_sparse_texture_mapping *mappings, uint32_t count)
{
   @autoreleasepool {
      MTL4UpdateSparseTextureMappingOperation *ops =
         malloc(count * sizeof(*ops));
      if (!ops)
         return;
      for (uint32_t i = 0; i < count; i++) {
         const struct mtl_sparse_texture_mapping *m = &mappings[i];
         ops[i] = (MTL4UpdateSparseTextureMappingOperation){
            .mode = m->map ? MTLSparseTextureMappingModeMap
                           : MTLSparseTextureMappingModeUnmap,
            .textureRegion = MTLRegionMake3D(m->origin.x, m->origin.y, m->origin.z,
                                             m->size.x, m->size.y, m->size.z),
            .textureLevel = m->level,
            .textureSlice = m->slice,
            .heapOffset = m->heap_page,
         };
      }
      [(id<MTL4CommandQueue>)queue updateTextureMappings:(id<MTLTexture>)texture
                                                    heap:(id<MTLHeap>)heap
                                              operations:ops
                                                   count:count];
      free(ops);
   }
}

void
mtl_command_queue_sparse_barrier(mtl_command_queue *queue, mtl_device *device,
                                 mtl_buffer *zeros)
{
   @autoreleasepool {
      id<MTLDevice> dev = (id<MTLDevice>)device;
      id<MTL4CommandQueue> q = (id<MTL4CommandQueue>)queue;
      id<MTL4CommandAllocator> allocator = [dev newCommandAllocator];
      id<MTL4CommandBuffer> cmd = [dev newCommandBuffer];
      if (!allocator || !cmd) {
         [allocator release];
         [cmd release];
         return;
      }
      [cmd beginCommandBufferWithAllocator:allocator];
      id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
      /* Wait for the mapping updates, do some blit work (the stage needs
       * work to wait on), and make everything after wait for it */
      [enc barrierAfterQueueStages:MTLStageResourceState
                      beforeStages:MTLStageBlit
                 visibilityOptions:MTL4VisibilityOptionDevice];
      [enc fillBuffer:(id<MTLBuffer>)zeros range:NSMakeRange(0, 4) value:0];
      [enc barrierAfterStages:MTLStageBlit
            beforeQueueStages:MTLStageAll
            visibilityOptions:MTL4VisibilityOptionDevice];
      [enc endEncoding];
      [cmd endCommandBuffer];

      /* KK_SPARSE_SYNC=1: the CPU waits for the barrier. vkd3d-proton's
       * remap tests intermittently read a mapping from before the last
       * update without it (GPU-side ordering alone isn't enough); off by
       * default since it stalls the binding thread on every bind. */
      static int sync = -1;
      if (sync < 0) {
         const char *env = getenv("KK_SPARSE_SYNC");
         sync = env && env[0] == '1';
      }
      dispatch_semaphore_t done = sync ? dispatch_semaphore_create(0) : NULL;
      MTL4CommitOptions *options = [[MTL4CommitOptions new] autorelease];
      [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
         [cmd release];
         [allocator release];
         if (done)
            dispatch_semaphore_signal(done);
      }];
      [q commit:&cmd count:1 options:options];
      if (done) {
         /* Bounded: the barrier waits behind the submit's own waits, and a
          * wait-before-signal on this thread would never be satisfied */
         if (dispatch_semaphore_wait(
                done, dispatch_time(DISPATCH_TIME_NOW, 2ll * NSEC_PER_SEC)))
            fprintf(stderr, "KK_SPARSE_SYNC: bind barrier not done after 2 s, "
                            "continuing\n");
         dispatch_release(done);
      }
   }
}

/*
 * kk_vkd3d.h: the Vulkan objects behind a vkd3d-proton D3D12 device, for crispier-ngx and crispier-ffx in D3D12 games.
 *
 * vkd3d-proton exposes them through ID3D12DXVKInteropDevice1 (vkd3d-proton include/vkd3d_device_vkd3d_ext.idl). The
 * interface is declared here against mingw's d3d12.h, slot for slot as widl generates it, so users need no vkd3d
 * headers. Header-only; include it after <d3d12.h> and <vulkan/vulkan.h>.
 *
 *   kkv_open(device, &kkv)            QueryInterface + GetVulkanHandles; FALSE when the device isn't vkd3d-proton's
 *   kkv_begin(&kkv, list)             the list's current VkCommandBuffer; vkd3d ends its render pass and forgets its
 *                                     bound state. Call it for every recording (vkd3d can switch buffers mid-list).
 *   kkv_end(&kkv, list)               hand the list back to vkd3d
 *   kkv_image(&kkv, resource, &info)  VkImage, vkd3d's VkFormat, size and DXGI format of a texture
 *   kkv_layout(&kkv, resource, state) the VkImageLayout vkd3d keeps the resource in for a D3D12 state
 *   kkv_close(&kkv)                   release the interface
 */
#ifndef KK_VKD3D_H
#define KK_VKD3D_H

typedef struct ID3D12DXVKInteropDevice1 ID3D12DXVKInteropDevice1;

typedef struct ID3D12DXVKInteropDevice1Vtbl {
   /* IUnknown */
   HRESULT(STDMETHODCALLTYPE *QueryInterface)(ID3D12DXVKInteropDevice1 *This, REFIID riid, void **object);
   ULONG(STDMETHODCALLTYPE *AddRef)(ID3D12DXVKInteropDevice1 *This);
   ULONG(STDMETHODCALLTYPE *Release)(ID3D12DXVKInteropDevice1 *This);
   /* ID3D12DXVKInteropDevice */
   HRESULT(STDMETHODCALLTYPE *GetDXGIAdapter)(ID3D12DXVKInteropDevice1 *This, REFIID iid, void **object);
   HRESULT(STDMETHODCALLTYPE *GetInstanceExtensions)(ID3D12DXVKInteropDevice1 *This, UINT *count, const char **extensions);
   HRESULT(STDMETHODCALLTYPE *GetDeviceExtensions)(ID3D12DXVKInteropDevice1 *This, UINT *count, const char **extensions);
   HRESULT(STDMETHODCALLTYPE *GetDeviceFeatures)(ID3D12DXVKInteropDevice1 *This, const VkPhysicalDeviceFeatures2 **features);
   HRESULT(STDMETHODCALLTYPE *GetVulkanHandles)(ID3D12DXVKInteropDevice1 *This, VkInstance *instance,
                                                VkPhysicalDevice *physicalDevice, VkDevice *device);
   HRESULT(STDMETHODCALLTYPE *GetVulkanQueueInfo)(ID3D12DXVKInteropDevice1 *This, ID3D12CommandQueue *queue,
                                                  VkQueue *vkQueue, UINT32 *queueFamily);
   void(STDMETHODCALLTYPE *GetVulkanImageLayout)(ID3D12DXVKInteropDevice1 *This, ID3D12Resource *resource,
                                                 D3D12_RESOURCE_STATES state, VkImageLayout *layout);
   HRESULT(STDMETHODCALLTYPE *GetVulkanResourceInfo)(ID3D12DXVKInteropDevice1 *This, ID3D12Resource *resource,
                                                     UINT64 *handle, UINT64 *bufferOffset);
   HRESULT(STDMETHODCALLTYPE *LockCommandQueue)(ID3D12DXVKInteropDevice1 *This, ID3D12CommandQueue *queue);
   HRESULT(STDMETHODCALLTYPE *UnlockCommandQueue)(ID3D12DXVKInteropDevice1 *This, ID3D12CommandQueue *queue);
   /* ID3D12DXVKInteropDevice1 */
   HRESULT(STDMETHODCALLTYPE *GetVulkanResourceInfo1)(ID3D12DXVKInteropDevice1 *This, ID3D12Resource *resource,
                                                      UINT64 *handle, UINT64 *bufferOffset, VkFormat *format);
   HRESULT(STDMETHODCALLTYPE *CreateInteropCommandQueue)(ID3D12DXVKInteropDevice1 *This,
                                                         const D3D12_COMMAND_QUEUE_DESC *desc, UINT32 queueFamily,
                                                         ID3D12CommandQueue **queue);
   HRESULT(STDMETHODCALLTYPE *CreateInteropCommandAllocator)(ID3D12DXVKInteropDevice1 *This,
                                                             D3D12_COMMAND_LIST_TYPE type, UINT32 queueFamily,
                                                             ID3D12CommandAllocator **allocator);
   HRESULT(STDMETHODCALLTYPE *BeginVkCommandBufferInterop)(ID3D12DXVKInteropDevice1 *This, ID3D12CommandList *list,
                                                           VkCommandBuffer *commandBuffer);
   HRESULT(STDMETHODCALLTYPE *EndVkCommandBufferInterop)(ID3D12DXVKInteropDevice1 *This, ID3D12CommandList *list);
} ID3D12DXVKInteropDevice1Vtbl;

struct ID3D12DXVKInteropDevice1 {
   const ID3D12DXVKInteropDevice1Vtbl *lpVtbl;
};

/* 902d8115-59eb-4406-9518-fe00f991ee65 */
static const GUID kkv_IID_ID3D12DXVKInteropDevice1 = {
   0x902d8115, 0x59eb, 0x4406, {0x95, 0x18, 0xfe, 0x00, 0xf9, 0x91, 0xee, 0x65}};

typedef struct {
   ID3D12DXVKInteropDevice1 *interop;
   ID3D12Device *device;
   VkInstance instance;
   VkPhysicalDevice physicalDevice;
   VkDevice vkDevice;
} KkVkd3d;

typedef struct {
   VkImage image;
   VkFormat format;     /* the format vkd3d created the image with */
   DXGI_FORMAT dxgiFormat;
   UINT64 width;
   UINT height;
   UINT16 depthOrArraySize;
   UINT16 mipLevels;
   D3D12_RESOURCE_FLAGS flags;
} KkVkd3dImage;

static inline BOOL kkv_open(ID3D12Device *device, KkVkd3d *kkv)
{
   memset(kkv, 0, sizeof(*kkv));
   if (!device)
      return FALSE;
   void *interop = NULL;
   if (FAILED(device->lpVtbl->QueryInterface(device, &kkv_IID_ID3D12DXVKInteropDevice1, &interop)) || !interop)
      return FALSE;
   kkv->interop = interop;
   kkv->device = device;
   if (FAILED(kkv->interop->lpVtbl->GetVulkanHandles(kkv->interop, &kkv->instance, &kkv->physicalDevice,
                                                     &kkv->vkDevice)) || !kkv->vkDevice) {
      kkv->interop->lpVtbl->Release(kkv->interop);
      memset(kkv, 0, sizeof(*kkv));
      return FALSE;
   }
   return TRUE;
}

static inline void kkv_close(KkVkd3d *kkv)
{
   if (kkv->interop)
      kkv->interop->lpVtbl->Release(kkv->interop);
   memset(kkv, 0, sizeof(*kkv));
}

static inline VkCommandBuffer kkv_begin(KkVkd3d *kkv, ID3D12GraphicsCommandList *list)
{
   VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
   if (!kkv->interop || !list ||
       FAILED(kkv->interop->lpVtbl->BeginVkCommandBufferInterop(kkv->interop, (ID3D12CommandList *)list,
                                                                &commandBuffer)))
      return VK_NULL_HANDLE;
   return commandBuffer;
}

static inline void kkv_end(KkVkd3d *kkv, ID3D12GraphicsCommandList *list)
{
   if (kkv->interop && list)
      kkv->interop->lpVtbl->EndVkCommandBufferInterop(kkv->interop, (ID3D12CommandList *)list);
}

/* Textures only: buffers (and anything vkd3d doesn't know) return FALSE. */
static inline BOOL kkv_image(KkVkd3d *kkv, ID3D12Resource *resource, KkVkd3dImage *info)
{
   memset(info, 0, sizeof(*info));
   if (!kkv->interop || !resource)
      return FALSE;
   UINT64 handle = 0, offset = 0;
   VkFormat format = VK_FORMAT_UNDEFINED;
   if (FAILED(kkv->interop->lpVtbl->GetVulkanResourceInfo1(kkv->interop, resource, &handle, &offset, &format)) ||
       !handle || format == VK_FORMAT_UNDEFINED)
      return FALSE;
   D3D12_RESOURCE_DESC desc;
   resource->lpVtbl->GetDesc(resource, &desc);
   if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || desc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)
      return FALSE;
   info->image = (VkImage)(uintptr_t)handle;
   info->format = format;
   info->dxgiFormat = desc.Format;
   info->width = desc.Width;
   info->height = desc.Height;
   info->depthOrArraySize = desc.DepthOrArraySize;
   info->mipLevels = desc.MipLevels;
   info->flags = desc.Flags;
   return TRUE;
}

static inline VkImageLayout kkv_layout(KkVkd3d *kkv, ID3D12Resource *resource, D3D12_RESOURCE_STATES state)
{
   VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
   if (kkv->interop && resource)
      kkv->interop->lpVtbl->GetVulkanImageLayout(kkv->interop, resource, state, &layout);
   return layout;
}

/* A format to view a vkd3d image with: vkd3d's own, except that typeless 32-bit color comes back as UINT (D3D12
 * typeless R32 color is almost always float data) and depth/stencil formats view their depth. */
static inline VkFormat kkv_view_format(const KkVkd3dImage *info)
{
   switch (info->dxgiFormat) {
   case DXGI_FORMAT_R32_TYPELESS:
      return info->format == VK_FORMAT_R32_UINT ? VK_FORMAT_R32_SFLOAT : info->format;
   case DXGI_FORMAT_R32G32_TYPELESS:
      return info->format == VK_FORMAT_R32G32_UINT ? VK_FORMAT_R32G32_SFLOAT : info->format;
   case DXGI_FORMAT_R32G32B32A32_TYPELESS:
      return info->format == VK_FORMAT_R32G32B32A32_UINT ? VK_FORMAT_R32G32B32A32_SFLOAT : info->format;
   default:
      return info->format;
   }
}

static inline VkImageAspectFlags kkv_view_aspect(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_D32_SFLOAT:
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D16_UNORM_S8_UINT:
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return VK_IMAGE_ASPECT_DEPTH_BIT;
   case VK_FORMAT_S8_UINT:
      return VK_IMAGE_ASPECT_STENCIL_BIT;
   default:
      return VK_IMAGE_ASPECT_COLOR_BIT;
   }
}

#endif

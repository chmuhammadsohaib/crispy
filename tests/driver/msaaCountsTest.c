// SPDX-License-Identifier: MIT
// msaaCountsTest: every sample count the driver advertises (framebufferColorSampleCounts and
// framebufferDepthSampleCounts) must give a working graphics pipeline. Metal textures support 8 samples but Apple GPUs
// rasterize at most 4, so advertising counts from texture support would hand D3D12 games (which expect 8x, like Forza
// Horizon 6) pipelines that fail with "rasterSampleCount (8) is not supported". Prints the advertised counts and
// creates a color + depth pipeline at each. Run from this directory.
#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VkShaderModule loadModule(VkDevice dev, const char *path) {
  static uint32_t spv[16384];
  FILE *f = fopen(path, "rb");
  if (!f) { printf("FAIL: %s missing\n", path); exit(1); }
  const size_t size = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  return module;
}

int main(void) {
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(pd, &props);
  const VkSampleCountFlags counts = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts;
  printf("advertised color %#x depth %#x\n", props.limits.framebufferColorSampleCounts,
         props.limits.framebufferDepthSampleCounts);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
                            .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
  plci.pushConstantRangeCount = 1;
  plci.pPushConstantRanges = &pcr;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);
  VkPipelineShaderStageCreateInfo stages[2] = {
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
     .module = loadModule(dev, "nanTrapTest.vert.spv"), .pName = "main"},
    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
     .module = loadModule(dev, "nanTrapTest.frag.spv"), .pName = "main"}};
  VkPipelineVertexInputStateCreateInfo vis = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ias = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkViewport viewport = {0, 0, 16, 16, 0, 1};
  VkRect2D scissor = {{0, 0}, {16, 16}};
  VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                           .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
  VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                               .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1};
  VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                              .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                              .depthCompareOp = VK_COMPARE_OP_LESS};
  VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
  VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                             .attachmentCount = 1, .pAttachments = &cba};
  const VkFormat color = VK_FORMAT_R8G8B8A8_UNORM;
  VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                       .pColorAttachmentFormats = &color, .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
  int failures = 0;
  for (VkSampleCountFlagBits s = VK_SAMPLE_COUNT_1_BIT; s <= VK_SAMPLE_COUNT_64_BIT; s <<= 1) {
    if (!(counts & s)) continue;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = s};
    VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &pri, .stageCount = 2,
                                         .pStages = stages, .pVertexInputState = &vis, .pInputAssemblyState = &ias,
                                         .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                         .pDepthStencilState = &ds, .pColorBlendState = &cbs, .layout = layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipeline);
    printf("  %2ux MSAA pipeline: %s (%d)\n", s, r == VK_SUCCESS ? "ok" : "FAILED", r);
    failures += r != VK_SUCCESS;
    if (pipeline) vkDestroyPipeline(dev, pipeline, NULL);
  }
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf(failures ? "FAIL: %d advertised sample counts have no working pipeline\n" : "PASS: 0 failures\n", failures);
  return failures ? 1 : 0;
}

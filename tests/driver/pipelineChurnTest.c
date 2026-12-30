// SPDX-License-Identifier: MIT
// pipelineChurnTest: creates and destroys many compute and graphics-free pipelines (distinct specialization constants,
// so every one is a fresh Metal compile) and reports the process footprint, to catch per-pipeline leaks.
// Usage: [KEEP=1] ./pipelineChurnTest [count] (default 3000); KEEP=1 keeps every pipeline alive like a game does. Run from this directory; uses subgroupTest.spv.
#include <vulkan/vulkan.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double footprintMB(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
  return info.phys_footprint / 1048576.0;
}

static int failed;

int main(int argc, char **argv) {
  int total = argc > 1 ? atoi(argv[1]) : 3000;
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
  VkInstance instance;
  if (vkCreateInstance(&ici, NULL, &instance)) return 2;
  uint32_t count = 1;
  VkPhysicalDevice pd;
  vkEnumeratePhysicalDevices(instance, &count, &pd);
  float prio = 1;
  VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q};
  VkDevice dev;
  if (vkCreateDevice(pd, &dci, NULL, &dev)) return 2;

  static uint32_t spv[65536];
  FILE *f = fopen("subgroupTest.spv", "rb");
  if (!f) { printf("FAIL: subgroupTest.spv missing\n"); return 1; }
  size_t spvSize = fread(spv, 1, sizeof(spv), f);
  fclose(f);
  VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvSize, .pCode = spv};
  VkShaderModule module;
  vkCreateShaderModule(dev, &smci, NULL, &module);
  VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo dslci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
  VkDescriptorSetLayout dsl;
  vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
  VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
  VkPipelineLayout layout;
  vkCreatePipelineLayout(dev, &plci, NULL, &layout);

  double start = footprintMB(), afterWarmup = 0;
  for (int i = 0; i < total; i++) {
    // Distinct workgroup sizes (1..1024 threads) keep every pipeline a fresh compile
    uint32_t specData[2] = {1 + (uint32_t)(i % 32), 1 + (uint32_t)((i / 32) % 32)};
    VkSpecializationMapEntry entries[2] = {{0, 0, 4}, {1, 4, 4}};
    VkSpecializationInfo spec = {2, entries, sizeof(specData), specData};
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module,
                .pName = "main", .pSpecializationInfo = &spec},
      .layout = layout};
    VkPipeline pipeline;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline)) { printf("FAIL: pipeline %d\n", i); return 1; }
    static VkPipeline kept[100000];
    if (getenv("KEEP")) kept[i] = pipeline; else vkDestroyPipeline(dev, pipeline, NULL);
    if (i == 199) afterWarmup = footprintMB();
    if ((i + 1) % 500 == 0) printf("%5d pipelines: footprint %.1f MB\n", i + 1, footprintMB());
  }
  double end = footprintMB();

  // Pipeline cache round trip: a cached (packed) shader must serialize and come back on a fresh device
  {
    VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    VkPipelineCache cache;
    vkCreatePipelineCache(dev, &pcci, NULL, &cache);
    uint32_t specData[2] = {8, 8};
    VkSpecializationMapEntry entries[2] = {{0, 0, 4}, {1, 4, 4}};
    VkSpecializationInfo spec = {2, entries, sizeof(specData), specData};
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module,
                .pName = "main", .pSpecializationInfo = &spec},
      .layout = layout};
    VkPipeline pipeline;
    vkCreateComputePipelines(dev, cache, 1, &cpci, NULL, &pipeline);
    size_t size = 0;
    vkGetPipelineCacheData(dev, cache, &size, NULL);
    char *data = malloc(size);
    vkGetPipelineCacheData(dev, cache, &size, data);
    // The MSL goes in plain, or (since the cache-pack format) as the deflated record the shader keeps, marked "1SMK"
    int hasSource = memmem(data, size, "main_entrypoint", 15) != NULL &&
                    (memmem(data, size, "simd_ballot", 11) != NULL || memmem(data, size, "1SMK", 4) != NULL);
    printf("cache data %zu bytes, MSL source %s\n", size, hasSource ? "present" : "MISSING");

    VkDevice dev2;
    float prio2 = 1;
    VkDeviceQueueCreateInfo q2 = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio2};
    VkDeviceCreateInfo dci2 = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q2};
    vkCreateDevice(pd, &dci2, NULL, &dev2);
    VkPipelineCacheCreateInfo pcci2 = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = size, .pInitialData = data};
    VkPipelineCache cache2;
    vkCreatePipelineCache(dev2, &pcci2, NULL, &cache2);
    VkShaderModule module2;
    vkCreateShaderModule(dev2, &smci, NULL, &module2);
    VkDescriptorSetLayout dsl2;
    vkCreateDescriptorSetLayout(dev2, &dslci, NULL, &dsl2);
    VkPipelineLayoutCreateInfo plci2 = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl2};
    VkPipelineLayout layout2;
    vkCreatePipelineLayout(dev2, &plci2, NULL, &layout2);
    cpci.stage.module = module2;
    cpci.layout = layout2;
    cpci.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkPipeline pipeline2 = VK_NULL_HANDLE;
    VkResult r = vkCreateComputePipelines(dev2, cache2, 1, &cpci, NULL, &pipeline2);
    printf("pipeline from cache on a new device: %s (%d)\n", r == VK_SUCCESS && pipeline2 ? "ok" : "FAIL", r);
    if (r != VK_SUCCESS || !hasSource) failed = 1;
    vkDestroyDevice(dev2, NULL);
  }
  double perPipelineKB = (end - afterWarmup) * 1024.0 / (total - 200);
  printf("start %.1f MB, after 200 %.1f MB, end %.1f MB: %.1f KB per pipeline after warmup\n", start, afterWarmup, end, perPipelineKB);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(instance, NULL);
  printf("%s\n", failed ? "FAIL" : "PASS");
  return failed;
}

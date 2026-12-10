/* Dispatch one Honeykrisp compute workgroup and check its GPU writes. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#ifdef SCRATCH
#include "scratch_spv.h"
#define store_spv scratch_spv

#ifndef N
#define N 256	/* scratch.comp's array words */
#endif

/* scratch.comp's value for invocation i. */
static uint32_t
expected(uint32_t i)
{
   uint32_t a[N], s = i * 2654435761u, x = 0;

   for (unsigned k = 0; k < N; k++) {
      s = s * 1664525u + 1013904223u;
      a[k] = s;
   }
   for (unsigned k = 0; k < 64; k++)
      x += a[(x + k * 7u + i) & (N - 1u)];
   return x;
}
#else
#include "store_spv.h"
#define expected(i) (0xc0ffee00u + (i))
#endif

#define CHECK(call) do { \
   VkResult result = (call); \
   if (result != VK_SUCCESS) { \
      fprintf(stderr, "%s: VkResult %d\n", #call, result); \
      exit(1); \
   } \
} while (0)

enum { WORDS = 64, SIZE = WORDS * sizeof(uint32_t) };

int
main(void)
{
   VkInstance instance;
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &(VkApplicationInfo) {
         .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
         .apiVersion = VK_API_VERSION_1_2,
      },
   }, NULL, &instance));

   uint32_t count = 0;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
   if (count != 1) {
      fprintf(stderr, "Expected one Honeykrisp device, found %u\n", count);
      return 1;
   }
   VkPhysicalDevice physical;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical));
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(physical, &props);
   printf("vkstore: %s\n", props.deviceName);

   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
   VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
   if (!families)
      return 1;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
   uint32_t family;
   for (family = 0; family < count; family++)
      if (families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)
         break;
   uint32_t queue_count = family < count && families[family].queueCount >= 2
      ? 2 : 1;
   free(families);
   if (family == count) {
      fprintf(stderr, "No compute queue family\n");
      return 1;
   }

   /* Honeykrisp shares M5 queues within a priority class. */
   const float priorities[] = {1.0f, 0.0f};
   VkDevice device;
   CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &(VkPhysicalDeviceBufferDeviceAddressFeatures) {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
         .bufferDeviceAddress = VK_TRUE,
      },
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
         .queueFamilyIndex = family,
         .queueCount = queue_count,
         .pQueuePriorities = priorities,
      },
   }, NULL, &device));
   VkBuffer buffer;
   CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = SIZE * queue_count,
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
   }, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, buffer, &req);
   VkPhysicalDeviceMemoryProperties mem;
   vkGetPhysicalDeviceMemoryProperties(physical, &mem);
   const VkMemoryPropertyFlags host =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t type;
   for (type = 0; type < mem.memoryTypeCount; type++)
      if ((req.memoryTypeBits & (1u << type)) &&
          (mem.memoryTypes[type].propertyFlags & host) == host)
         break;
   if (type == mem.memoryTypeCount) {
      fprintf(stderr, "No coherent host-visible buffer memory\n");
      return 1;
   }
   VkDeviceMemory memory;
   CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &(VkMemoryAllocateFlagsInfo) {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
         .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
      },
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   }, NULL, &memory));
   CHECK(vkBindBufferMemory(device, buffer, memory, 0));
   VkDeviceAddress address = vkGetBufferDeviceAddress(device,
      &(VkBufferDeviceAddressInfo) {
         .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
         .buffer = buffer,
      });
   void *mapped;
   CHECK(vkMapMemory(device, memory, 0, SIZE * queue_count, 0, &mapped));
   memset(mapped, 0, SIZE * queue_count);

   VkShaderModule shader;
   CHECK(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof(store_spv),
      .pCode = store_spv,
   }, NULL, &shader));
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &(VkPushConstantRange) {
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
         .size = sizeof(address),
      },
   }, NULL, &layout));
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1,
      &(VkComputePipelineCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = shader,
            .pName = "main",
         },
         .layout = layout,
      }, NULL, &pipeline));

   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = family,
   }, NULL, &pool));
   VkCommandBuffer cmds[2];
   CHECK(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = queue_count,
   }, cmds));

   VkFence fences[2];
   for (uint32_t i = 0; i < queue_count; i++) {
      VkDeviceAddress target = address + i * SIZE;
      VkCommandBuffer cmd = cmds[i];
      CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo) {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
         .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
      }));
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                        sizeof(target), &target);
      vkCmdDispatch(cmd, 1, 1, 1);
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &(VkMemoryBarrier) {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
         }, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      CHECK(vkCreateFence(device, &(VkFenceCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
      }, NULL, &fences[i]));
   }

   for (uint32_t i = 0; i < queue_count; i++) {
      VkQueue queue;
      vkGetDeviceQueue(device, family, i, &queue);
      CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo) {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1,
         .pCommandBuffers = &cmds[i],
      }, fences[i]));
   }
   CHECK(vkWaitForFences(device, queue_count, fences, VK_TRUE,
                         UINT64_C(5000000000)));

   unsigned good = 0;
   for (uint32_t i = 0; i < queue_count; i++) {
      const uint32_t *words = (const uint32_t *)mapped + i * WORDS;
      unsigned stores = 0;
      for (unsigned j = 0; j < WORDS; j++)
         stores += words[j] == expected(j);
      good += stores;
      printf("vkstore queue %u %s: %u/%u stores\n", i,
             stores == WORDS ? "PASS" : "FAIL", stores, WORDS);
      vkDestroyFence(device, fences[i], NULL);
   }
   printf("vkstore %s: %u/%u stores across %u queues\n",
          good == WORDS * queue_count ? "PASS" : "FAIL", good,
          WORDS * queue_count, queue_count);

   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkDestroyShaderModule(device, shader, NULL);
   vkUnmapMemory(device, memory);
   vkDestroyBuffer(device, buffer, NULL);
   vkFreeMemory(device, memory, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return good != WORDS * queue_count;
}

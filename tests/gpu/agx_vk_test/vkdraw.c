/*
 * Clear a linear 64x64 RGBA8 image and draw one triangle over its upper-left
 * half (pixels with x + y < 63) in one Honeykrisp render pass, then read it
 * back. Without the draw Honeykrisp clears with compute and submits no render.
 * Built with -DMESH (vkmesh), one mesh workgroup emits the triangle instead;
 * with -DTASK as well (vktask), a task workgroup passes its corners to it.
 * With -DGRID too (vktaskgrid), 64 task workgroups with 16 KiB payloads
 * draw one tile each, covering the whole target.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "tri_frag.h"
#ifdef GRID
#include "grid_task.h"
#include "grid_mesh.h"
#define tri_task grid_task
#define tri_task_mesh grid_mesh
#define NAME "vktaskgrid"
#elif defined(TASK)
#include "tri_task.h"
#include "tri_task_mesh.h"
#define NAME "vktask"
#elif defined(MESH)
#include "tri_mesh.h"
#define NAME "vkmesh"
#else
#include "tri_vert.h"
#define NAME "vkdraw"
#endif

#define CHECK(call) do { \
   VkResult result = (call); \
   if (result != VK_SUCCESS) { \
      fprintf(stderr, "%s: VkResult %d\n", #call, result); \
      exit(1); \
   } \
} while (0)

static unsigned WIDTH = 64, HEIGHT = 64;
/* R 0x20, G 0x40, B 0x80, A 0xff in VK_FORMAT_R8G8B8A8_UNORM, little endian. */
#define CLEAR_PIXEL 0xff804020u
#define TRIANGLE_PIXEL 0xff0000ffu

static VkShaderModule
module(VkDevice device, const uint32_t *code, size_t size)
{
   VkShaderModule shader;
   CHECK(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = size,
      .pCode = code,
   }, NULL, &shader));
   return shader;
}

int
main(int argc, char **argv)
{
   /* vkdraw [size [iterations [burst [layers]]]]: a size x size target, submitted
    * repeatedly; a burst submits the command buffer that many times back to
    * back, each with its own fence, and waits for them all. */
   if (argc > 1)
      WIDTH = HEIGHT = strtoul(argv[1], NULL, 0);
   const unsigned iterations = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
   const unsigned burst = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;
   const unsigned layers = argc > 4 ? strtoul(argv[4], NULL, 0) : 1;
   if (burst < 1 || burst > 64 || layers < 1 || layers > 2 ||
       (layers > 1 && burst != 1))
      return 1;
   if (WIDTH < 2 || WIDTH > 4096 || iterations < 1)
      return 1;
   VkInstance instance;
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &(VkApplicationInfo) {
         .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
         .apiVersion = VK_API_VERSION_1_3,
      },
   }, NULL, &instance));

   uint32_t count = 1;
   VkPhysicalDevice physical;
   VkResult enumerated = vkEnumeratePhysicalDevices(instance, &count, &physical);
   if ((enumerated != VK_SUCCESS && enumerated != VK_INCOMPLETE) || count != 1) {
      fprintf(stderr, "vkdraw: no Honeykrisp device\n");
      return 1;
   }

   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
   VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
   if (!families)
      return 1;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
   uint32_t family;
   for (family = 0; family < count; family++)
      if (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)
         break;
   free(families);
   if (family == count) {
      fprintf(stderr, "vkdraw: no graphics queue family\n");
      return 1;
   }

#ifdef MESH
   VkPhysicalDeviceMeshShaderFeaturesEXT mesh_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
   };
   vkGetPhysicalDeviceFeatures2(physical, &(VkPhysicalDeviceFeatures2) {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &mesh_features,
   });
   printf(NAME ": meshShader %u, taskShader %u\n", mesh_features.meshShader,
          mesh_features.taskShader);
   if (!mesh_features.meshShader)
      return 1;
#ifdef TASK
   if (!mesh_features.taskShader)
      return 1;
#endif
   const char *extension = VK_EXT_MESH_SHADER_EXTENSION_NAME;
#endif
   VkDevice device;
   CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &(VkPhysicalDeviceVulkan13Features) {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
#ifdef MESH
         .pNext = &(VkPhysicalDeviceMeshShaderFeaturesEXT) {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
            .meshShader = VK_TRUE,
#ifdef TASK
            .taskShader = VK_TRUE,
#endif
         },
#endif
         .dynamicRendering = VK_TRUE,
      },
#ifdef MESH
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = &extension,
#endif
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
         .queueFamilyIndex = family,
         .queueCount = 1,
         .pQueuePriorities = &(float) { 1.0f },
      },
   }, NULL, &device));

   const bool layered = layers > 1;
   const VkDeviceSize layer_bytes = (VkDeviceSize)WIDTH * HEIGHT * 4;
   VkImage image;
   CHECK(vkCreateImage(device, &(VkImageCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = { WIDTH, HEIGHT, 1 },
      .mipLevels = 1,
      .arrayLayers = layers,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = layered ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               (layered ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   }, NULL, &image));
   VkBuffer readback = VK_NULL_HANDLE;
   VkDeviceMemory readback_memory = VK_NULL_HANDLE;
   if (layered)
      CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = layer_bytes * layers,
         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      }, NULL, &readback));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(device, image, &req);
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
      fprintf(stderr, "vkdraw: no coherent host-visible image memory\n");
      return 1;
   }
   VkDeviceMemory memory;
   CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   }, NULL, &memory));
   CHECK(vkBindImageMemory(device, image, memory, 0));
   VkSubresourceLayout row = { .rowPitch = WIDTH * 4 };
   if (layered) {
      vkGetBufferMemoryRequirements(device, readback, &req);
      for (type = 0; type < mem.memoryTypeCount; type++)
         if ((req.memoryTypeBits & (1u << type)) &&
             (mem.memoryTypes[type].propertyFlags & host) == host)
            break;
      if (type == mem.memoryTypeCount)
         return 1;
      CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size,
         .memoryTypeIndex = type,
      }, NULL, &readback_memory));
      CHECK(vkBindBufferMemory(device, readback, readback_memory, 0));
   } else {
      vkGetImageSubresourceLayout(device, image, &(VkImageSubresource) {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      }, &row);
   }
   uint8_t *mapped;
   const VkDeviceMemory mapped_memory = layered ? readback_memory : memory;
   CHECK(vkMapMemory(device, mapped_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));

   VkImageView view;
   CHECK(vkCreateImageView(device, &(VkImageViewCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image,
      .viewType = layered ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM,
      .subresourceRange = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .levelCount = 1,
         .layerCount = layers,
      },
   }, NULL, &view));

   const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
#ifdef TASK
   VkShaderModule task = module(device, tri_task, sizeof(tri_task));
   VkShaderModule vert = module(device, tri_task_mesh, sizeof(tri_task_mesh));
#elif defined(MESH)
   VkShaderModule vert = module(device, tri_mesh, sizeof(tri_mesh));
#endif
#ifdef MESH
   const VkShaderStageFlagBits geometry = VK_SHADER_STAGE_MESH_BIT_EXT;
   PFN_vkCmdDrawMeshTasksEXT draw_mesh_tasks = (PFN_vkCmdDrawMeshTasksEXT)
      vkGetDeviceProcAddr(device, "vkCmdDrawMeshTasksEXT");
   if (!draw_mesh_tasks)
      return 1;
#else
   VkShaderModule vert = module(device, tri_vert, sizeof(tri_vert));
   const VkShaderStageFlagBits geometry = VK_SHADER_STAGE_VERTEX_BIT;
#endif
   VkShaderModule frag = module(device, tri_frag, sizeof(tri_frag));
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
   }, NULL, &layout));
   VkPipeline pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
      &(VkGraphicsPipelineCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .pNext = &(VkPipelineRenderingCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &format,
         },
#ifdef TASK
         .stageCount = 3,
#else
         .stageCount = 2,
#endif
         .pStages = (VkPipelineShaderStageCreateInfo[]) {
#ifdef TASK
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_TASK_BIT_EXT, .module = task, .pName = "main" },
#endif
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = geometry, .module = vert, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main" },
         },
         .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
         },
         .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
         },
         .pViewportState = &(VkPipelineViewportStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .pViewports = &(VkViewport) { .width = WIDTH, .height = HEIGHT,
                                          .maxDepth = 1.0f },
            .scissorCount = 1,
            .pScissors = &(VkRect2D) { .extent = { WIDTH, HEIGHT } },
         },
         .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .lineWidth = 1.0f,
         },
         .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
         },
         .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &(VkPipelineColorBlendAttachmentState) {
               .colorWriteMask = 0xf,
            },
         },
         .layout = layout,
      }, NULL, &pipeline));

   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = family,
   }, NULL, &pool));
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   }, &cmd));
   CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
   }));
   const VkImageSubresourceRange range = {
      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = layers,
   };
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1,
      &(VkImageMemoryBarrier) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image,
         .subresourceRange = range,
      });
   vkCmdBeginRendering(cmd, &(VkRenderingInfo) {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = { .extent = { WIDTH, HEIGHT } },
      .layerCount = layers,
      .colorAttachmentCount = 1,
      .pColorAttachments = &(VkRenderingAttachmentInfo) {
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = view,
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .clearValue.color.float32 = { 0x20 / 255.0f, 0x40 / 255.0f,
                                       0x80 / 255.0f, 1.0f },
      },
   });
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
#ifdef GRID
   draw_mesh_tasks(cmd, 8, 8, 1);
#elif defined(MESH)
   draw_mesh_tasks(cmd, 1, 1, 1);
#else
   vkCmdDraw(cmd, 3, 1, 0, 0);
#endif
   vkCmdEndRendering(cmd);
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      layered ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 0, NULL, 1,
      &(VkImageMemoryBarrier) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = layered ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_HOST_READ_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .newLayout = layered ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image,
         .subresourceRange = range,
      });
   if (layered) {
      vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         readback, 1, &(VkBufferImageCopy) {
            .imageSubresource = {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = layers,
            },
            .imageExtent = { WIDTH, HEIGHT, 1 },
         });
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &(VkMemoryBarrier) {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
         }, 0, NULL, 0, NULL);
   }
   CHECK(vkEndCommandBuffer(cmd));

   VkFence fences[64];
   for (unsigned k = 0; k < burst; k++)
      CHECK(vkCreateFence(device, &(VkFenceCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
      }, NULL, &fences[k]));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   unsigned passes = 0;
   for (unsigned it = 0; it < iterations; it++) {
   memset(mapped, 0, req.size);
   vkResetFences(device, burst, fences);
   VkResult submitted = VK_SUCCESS;
   for (unsigned k = 0; k < burst && submitted == VK_SUCCESS; k++)
      submitted = vkQueueSubmit(queue, 1, &(VkSubmitInfo) {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1,
         .pCommandBuffers = &cmd,
      }, fences[k]);
   VkResult waited = submitted == VK_SUCCESS
      ? vkWaitForFences(device, burst, fences, VK_TRUE, UINT64_C(10000000000))
      : submitted;
   printf(NAME ": submit %d, wait %d, row pitch %#llx\n", submitted, waited,
          (unsigned long long)row.rowPitch);

   /* The diagonal x + y == WIDTH - 1 lies on the triangle's edge and may go either way. */
   unsigned good = 0, edge = 0;
   for (unsigned y = 0; y < HEIGHT; y++) {
      const uint32_t *pixels =
         (const uint32_t *)(mapped + row.offset + y * row.rowPitch);
      for (unsigned x = 0; x < WIDTH; x++) {
#ifdef GRID
         if (false) {
#else
         if (x + y == WIDTH - 1) {
#endif
            edge++;
            good += pixels[x] == CLEAR_PIXEL || pixels[x] == TRIANGLE_PIXEL;
         } else {
#ifdef GRID
            good += pixels[x] == TRIANGLE_PIXEL;
#else
            good += pixels[x] == (x + y < WIDTH - 1 ? TRIANGLE_PIXEL : CLEAR_PIXEL);
#endif
         }
      }
   }
#ifdef GRID
   /* Which of the 8x8 tiles drew (by its centre pixel), task (0,0) first. */
   char map[8 * 9 + 1];
   for (unsigned ty = 0; ty < 8; ty++) {
      for (unsigned tx = 0; tx < 8; tx++) {
         const unsigned px = (2 * tx + 1) * WIDTH / 16, py = (2 * ty + 1) * HEIGHT / 16;
         map[ty * 9 + tx] = ((const uint32_t *)(mapped + row.offset +
            py * row.rowPitch))[px] == TRIANGLE_PIXEL ? '#' : '.';
      }
      map[ty * 9 + 8] = ty == 7 ? 0 : '/';
   }
   printf(NAME " %ux%u #%u tiles: %s\n", WIDTH, HEIGHT, it, map);
#endif
   const uint8_t *base = mapped + row.offset;
   const unsigned m = WIDTH * 5 / 8, l = WIDTH - 1;
   printf(NAME " %ux%u #%u: pixel (0,0) %#010x, (%u,%u) %#010x, (%u,%u) %#010x\n",
          WIDTH, HEIGHT, it, ((const uint32_t *)base)[0], m, m,
          ((const uint32_t *)(base + m * row.rowPitch))[m], l, l,
          ((const uint32_t *)(base + l * row.rowPitch))[l]);
   printf(NAME " %ux%u #%u %s: %u/%u pixels (%u on the edge)\n", WIDTH, HEIGHT, it,
          good == WIDTH * HEIGHT ? "PASS" : "FAIL", good, WIDTH * HEIGHT, edge);
   bool passed = good == WIDTH * HEIGHT &&
      submitted == VK_SUCCESS && waited == VK_SUCCESS;
   if (layered) {
      const uint32_t *second_layer = (const uint32_t *)(mapped + layer_bytes);
      unsigned cleared = 0;
      for (unsigned i = 0; i < WIDTH * HEIGHT; i++)
         cleared += second_layer[i] == CLEAR_PIXEL;
      printf("vkdraw layered: layer 1 clear %s: %u/%u pixels\n",
             cleared == WIDTH * HEIGHT ? "PASS" : "FAIL",
             cleared, WIDTH * HEIGHT);
      passed &= cleared == WIDTH * HEIGHT;
   }
   passes += passed;
   if (submitted != VK_SUCCESS || waited != VK_SUCCESS)
      break;
   }
   printf(NAME " %ux%u %s: %u/%u passes\n", WIDTH, HEIGHT,
          passes == iterations ? "PASS" : "FAIL", passes, iterations);

   for (unsigned k = 0; k < burst; k++)
      vkDestroyFence(device, fences[k], NULL);
   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkDestroyShaderModule(device, frag, NULL);
   vkDestroyShaderModule(device, vert, NULL);
#ifdef TASK
   vkDestroyShaderModule(device, task, NULL);
#endif
   vkDestroyImageView(device, view, NULL);
   vkUnmapMemory(device, mapped_memory);
   vkDestroyBuffer(device, readback, NULL);
   vkFreeMemory(device, readback_memory, NULL);
   vkDestroyImage(device, image, NULL);
   vkFreeMemory(device, memory, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return passes != iterations;
}

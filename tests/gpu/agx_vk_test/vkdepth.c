/*
 * Depth test (and optionally MSAA with a resolve) in one Honeykrisp render
 * pass: a near red quad over the left half, then a far green quad over the
 * whole target, with depth test LESS. The left half stays red, the right
 * half turns green; without a working depth buffer everything is green.
 *
 * vkdepth [samples [d|s [layers [persist]]]] accepts 1 (default), 2, 4,
 * or 8 samples. With "s" the attachment is D32_S8 and stencil decides instead: the near quad writes stencil 1, the far
 * quad draws where it is not 1, with depth testing off. With two layers,
 * layer 1 mirrors the depth/stencil pattern of layer 0. With "persist",
 * the near and far quads run in separate passes. The second pass clears
 * color and loads depth/stencil, so pixels blocked by the near quad
 * must retain the clear color.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "quad_frag.h"
#include "quad_layered_vert.h"
#include "quad_vert.h"

#define CHECK(call) do { \
   VkResult result = (call); \
   if (result != VK_SUCCESS) { \
      fprintf(stderr, "%s: VkResult %d\n", #call, result); \
      exit(1); \
   } \
} while (0)

enum { SIZE = 128 };
#define CLEAR_PIXEL 0xff804020u
#define RED 0xff0000ffu
#define GREEN 0xff00ff00u

struct quad {
   float rect[4];
   float color[4];
   float z;
};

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

static uint32_t
memory_type(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags want)
{
   VkPhysicalDeviceMemoryProperties mem;
   vkGetPhysicalDeviceMemoryProperties(physical, &mem);
   for (uint32_t type = 0; type < mem.memoryTypeCount; type++)
      if ((bits & (1u << type)) &&
          (mem.memoryTypes[type].propertyFlags & want) == want)
         return type;
   fprintf(stderr, "vkdepth: no memory type %#x for bits %#x\n", want, bits);
   exit(1);
}

static VkImage
image(VkPhysicalDevice physical, VkDevice device, VkFormat format,
      VkSampleCountFlagBits samples, unsigned layers, VkImageTiling tiling,
      VkImageUsageFlags usage,
      VkMemoryPropertyFlags props, VkDeviceMemory *memory, VkDeviceSize *size)
{
   VkImage img;
   CHECK(vkCreateImage(device, &(VkImageCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = { SIZE, SIZE, 1 },
      .mipLevels = 1,
      .arrayLayers = layers,
      .samples = samples,
      .tiling = tiling,
      .usage = usage,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   }, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(device, img, &req);
   CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = memory_type(physical, req.memoryTypeBits, props),
   }, NULL, memory));
   CHECK(vkBindImageMemory(device, img, *memory, 0));
   if (size)
      *size = req.size;
   return img;
}

static VkImageView
view(VkDevice device, VkImage img, VkFormat format, VkImageAspectFlags aspect,
      unsigned layers)
{
   VkImageView v;
   CHECK(vkCreateImageView(device, &(VkImageViewCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = img,
      .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = { .aspectMask = aspect, .levelCount = 1, .layerCount = layers },
   }, NULL, &v));
   return v;
}

static void
barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, unsigned layers,
        VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
        VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
   vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1,
      &(VkImageMemoryBarrier) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = src,
         .dstAccessMask = dst,
         .oldLayout = from,
         .newLayout = to,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img,
         .subresourceRange = { .aspectMask = aspect, .levelCount = 1, .layerCount = layers },
      });
}

int
main(int argc, char **argv)
{
   const unsigned samples = argc > 1 ? strtoul(argv[1], NULL, 0) : 1;
   VkSampleCountFlagBits sample_bits;
   switch (samples) {
   case 1: sample_bits = VK_SAMPLE_COUNT_1_BIT; break;
   case 2: sample_bits = VK_SAMPLE_COUNT_2_BIT; break;
   case 4: sample_bits = VK_SAMPLE_COUNT_4_BIT; break;
   case 8: sample_bits = VK_SAMPLE_COUNT_8_BIT; break;
   default: return 1;
   }
   const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
   const bool stencil = argc > 2 && argv[2][0] == 's';
   const VkFormat depth_format =
      stencil ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
   const VkImageAspectFlags ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT |
      (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
   const char *mode = stencil ? "stencil" : "depth";
   const unsigned layers = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;
   if (layers < 1 || layers > 2)
      return 1;
   const bool layered = layers > 1;
   const bool persist = argc > 4;
   if (persist && strcmp(argv[4], "persist") != 0)
      return 1;
   const VkDeviceSize layer_bytes = SIZE * SIZE * sizeof(uint32_t);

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
      fprintf(stderr, "vkdepth: no Honeykrisp device\n");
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
   if (family == count)
      return 1;

   VkDevice device;
   CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &(VkPhysicalDeviceVulkan13Features) {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
         .dynamicRendering = VK_TRUE,
         .pNext = layered ? &(VkPhysicalDeviceVulkan12Features) {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .shaderOutputLayer = VK_TRUE,
         } : NULL,
      },
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
         .queueFamilyIndex = family,
         .queueCount = 1,
         .pQueuePriorities = &(float) { 1.0f },
      },
   }, NULL, &device));

   const VkMemoryPropertyFlags host =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   VkDeviceMemory out_mem, depth_mem, msaa_mem = VK_NULL_HANDLE;
   VkDeviceSize out_size;
   VkBuffer readback = VK_NULL_HANDLE;
   VkDeviceMemory readback_mem = VK_NULL_HANDLE;
   /* The readback target: rendered directly at 1 sample, otherwise resolved. */
   VkImage out = image(physical, device, color_format, VK_SAMPLE_COUNT_1_BIT, layers,
                       layered ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       (layered ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                       layered ? 0 : host, &out_mem, &out_size);
   VkImage depth = image(physical, device, depth_format, sample_bits, layers,
                         VK_IMAGE_TILING_OPTIMAL,
                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0, &depth_mem, NULL);
   VkImage msaa = VK_NULL_HANDLE;
   if (samples > 1)
      msaa = image(physical, device, color_format, sample_bits, layers,
                   VK_IMAGE_TILING_OPTIMAL,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, &msaa_mem, NULL);
   VkSubresourceLayout row = { .rowPitch = SIZE * sizeof(uint32_t) };
   if (layered) {
      CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = layer_bytes * layers,
         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      }, NULL, &readback));
      VkMemoryRequirements req;
      vkGetBufferMemoryRequirements(device, readback, &req);
      CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size,
         .memoryTypeIndex = memory_type(physical, req.memoryTypeBits, host),
      }, NULL, &readback_mem));
      CHECK(vkBindBufferMemory(device, readback, readback_mem, 0));
      out_size = req.size;
   } else {
      vkGetImageSubresourceLayout(device, out, &(VkImageSubresource) {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      }, &row);
   }
   uint8_t *mapped;
   const VkDeviceMemory mapped_mem = layered ? readback_mem : out_mem;
   CHECK(vkMapMemory(device, mapped_mem, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
   memset(mapped, 0, out_size);
   VkImageView out_view = view(device, out, color_format, VK_IMAGE_ASPECT_COLOR_BIT, layers);
   VkImageView depth_view = view(device, depth, depth_format, ds_aspect, layers);
   VkImageView msaa_view = samples > 1 ?
      view(device, msaa, color_format, VK_IMAGE_ASPECT_COLOR_BIT, layers) : VK_NULL_HANDLE;

   VkShaderModule vert = layered ?
      module(device, quad_layered_vert, sizeof(quad_layered_vert)) :
      module(device, quad_vert, sizeof(quad_vert));
   VkShaderModule frag = module(device, quad_frag, sizeof(quad_frag));
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &(VkPushConstantRange) {
         .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
         .size = sizeof(struct quad),
      },
   }, NULL, &layout));
   VkPipeline pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
      &(VkGraphicsPipelineCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .pNext = &(VkPipelineRenderingCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &color_format,
            .depthAttachmentFormat = depth_format,
            .stencilAttachmentFormat = stencil ? depth_format : VK_FORMAT_UNDEFINED,
         },
         .stageCount = 2,
         .pStages = (VkPipelineShaderStageCreateInfo[]) {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main" },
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
            .pViewports = &(VkViewport) { .width = SIZE, .height = SIZE, .maxDepth = 1.0f },
            .scissorCount = 1,
            .pScissors = &(VkRect2D) { .extent = { SIZE, SIZE } },
         },
         .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .lineWidth = 1.0f,
         },
         .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = sample_bits,
         },
         .pDepthStencilState = &(VkPipelineDepthStencilStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .depthTestEnable = !stencil,
            .depthWriteEnable = !stencil,
            .depthCompareOp = VK_COMPARE_OP_LESS,
            .stencilTestEnable = stencil,
            /* Write 1 where the stencil is not 1 yet; the reference is 1. */
            .front = { .failOp = VK_STENCIL_OP_KEEP, .passOp = VK_STENCIL_OP_REPLACE,
                       .depthFailOp = VK_STENCIL_OP_KEEP,
                       .compareOp = VK_COMPARE_OP_NOT_EQUAL, .compareMask = 0xff,
                       .writeMask = 0xff, .reference = 1 },
            .back = { .failOp = VK_STENCIL_OP_KEEP, .passOp = VK_STENCIL_OP_REPLACE,
                      .depthFailOp = VK_STENCIL_OP_KEEP,
                      .compareOp = VK_COMPARE_OP_NOT_EQUAL, .compareMask = 0xff,
                      .writeMask = 0xff, .reference = 1 },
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
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   }));
   const VkPipelineStageFlags color_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   const VkPipelineStageFlags depth_stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, layers, VK_IMAGE_LAYOUT_UNDEFINED,
           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
           color_stage);
   if (samples > 1)
      barrier(cmd, msaa, VK_IMAGE_ASPECT_COLOR_BIT, layers, VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
              color_stage);
   barrier(cmd, depth, ds_aspect, layers, VK_IMAGE_LAYOUT_UNDEFINED,
           VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0,
           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
           depth_stage);
   VkRenderingAttachmentInfo color = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = samples > 1 ? msaa_view : out_view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = samples > 1 ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue.color.float32 = { 0x20 / 255.0f, 0x40 / 255.0f, 0x80 / 255.0f, 1.0f },
   };
   if (samples > 1 && !persist) {
      color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
      color.resolveImageView = out_view;
      color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   }
   /* Stencil clears to 0; the far quad passes wherever the near one did not write. */
   VkRenderingAttachmentInfo ds = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = depth_view,
      .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = persist ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .clearValue.depthStencil = { .depth = 1.0f, .stencil = 0 },
   };
   const VkRenderingInfo rendering = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = { .extent = { SIZE, SIZE } },
      .layerCount = layers,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color,
      .pDepthAttachment = &ds,
      .pStencilAttachment = stencil ? &ds : NULL,
   };
   vkCmdBeginRendering(cmd, &rendering);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
   const struct quad near = { { -1, -1, 0, 1 }, { 1, 0, 0, 1 }, 0.25f };
   const struct quad far = { { -1, -1, 1, 1 }, { 0, 1, 0, 1 }, 0.75f };
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                      0, sizeof(near), &near);
   vkCmdDraw(cmd, 6, layers, 0, 0);
   if (persist) {
      vkCmdEndRendering(cmd);
      barrier(cmd, depth, ds_aspect, layers,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depth_stage, depth_stage);
      barrier(cmd, samples > 1 ? msaa : out, VK_IMAGE_ASPECT_COLOR_BIT, layers,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, color_stage, color_stage);
      ds.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      ds.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      if (samples > 1) {
         color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
         color.resolveImageView = out_view;
         color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      }
      vkCmdBeginRendering(cmd, &rendering);
   }
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                      0, sizeof(far), &far);
   vkCmdDraw(cmd, 6, layers, 0, 0);
   vkCmdEndRendering(cmd);
   if (layered) {
      barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, layers,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_TRANSFER_READ_BIT, color_stage, VK_PIPELINE_STAGE_TRANSFER_BIT);
      vkCmdCopyImageToBuffer(cmd, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         readback, 1, &(VkBufferImageCopy) {
            .imageSubresource = {
               .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = layers,
            },
            .imageExtent = { SIZE, SIZE, 1 },
         });
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &(VkMemoryBarrier) {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
         }, 0, NULL, 0, NULL);
   } else {
      barrier(cmd, out, VK_IMAGE_ASPECT_COLOR_BIT, layers,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_HOST_READ_BIT, color_stage, VK_PIPELINE_STAGE_HOST_BIT);
   }
   CHECK(vkEndCommandBuffer(cmd));

   VkFence fence;
   CHECK(vkCreateFence(device, &(VkFenceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
   }, NULL, &fence));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   VkResult submitted = vkQueueSubmit(queue, 1, &(VkSubmitInfo) {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
   }, fence);
   VkResult waited = submitted == VK_SUCCESS
      ? vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(5000000000))
      : submitted;
   const char *pass_mode = persist ? " store/load" : "";
   printf("vkdepth %s %ux%s: submit %d, wait %d\n",
          mode, samples, pass_mode, submitted, waited);

   bool passed = waited == VK_SUCCESS;
   for (unsigned layer = 0; layer < layers; layer++) {
      const uint8_t *base = mapped + row.offset + layer * layer_bytes;
      unsigned good = 0, edge = 0, clear = 0;
      for (unsigned y = 0; y < SIZE; y++) {
         const uint32_t *pixels = (const uint32_t *)(base + y * row.rowPitch);
         for (unsigned x = 0; x < SIZE; x++) {
            clear += pixels[x] == CLEAR_PIXEL;
            if (x == SIZE / 2 - 1 || x == SIZE / 2) {
               edge++;
               continue;
            }
            const bool blocked = (x < SIZE / 2) == (layer == 0);
            const uint32_t expected = blocked ? (persist ? CLEAR_PIXEL : RED) : GREEN;
            good += pixels[x] == expected;
         }
      }
      const bool layer_passed = good == SIZE * SIZE - edge && waited == VK_SUCCESS;
      printf("vkdepth %s %ux%s layer %u/%u %s: %u/%u pixels (%u edge pixels skipped, %u clear)\n",
             mode, samples, pass_mode, layer + 1, layers, layer_passed ? "PASS" : "FAIL",
             good, SIZE * SIZE - edge, edge, clear);
      passed &= layer_passed;
   }

   vkDestroyFence(device, fence, NULL);
   vkDestroyCommandPool(device, pool, NULL);
   vkDestroyPipeline(device, pipeline, NULL);
   vkDestroyPipelineLayout(device, layout, NULL);
   vkDestroyShaderModule(device, frag, NULL);
   vkDestroyShaderModule(device, vert, NULL);
   if (samples > 1) {
      vkDestroyImageView(device, msaa_view, NULL);
      vkDestroyImage(device, msaa, NULL);
      vkFreeMemory(device, msaa_mem, NULL);
   }
   vkDestroyImageView(device, depth_view, NULL);
   vkDestroyImageView(device, out_view, NULL);
   vkUnmapMemory(device, mapped_mem);
   vkDestroyBuffer(device, readback, NULL);
   vkFreeMemory(device, readback_mem, NULL);
   vkDestroyImage(device, depth, NULL);
   vkDestroyImage(device, out, NULL);
   vkFreeMemory(device, depth_mem, NULL);
   vkFreeMemory(device, out_mem, NULL);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return !passed;
}

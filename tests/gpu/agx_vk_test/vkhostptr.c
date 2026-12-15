/*
 * vkhostptr: GPU access to the caller's own memory without a copy, through
 * VK_EXT_external_memory_host (Honeykrisp's agx_bo_import_host_ptr, the
 * kernel's DRM_IOCTL_ASAHI_GEM_USERPTR).
 *
 * The UAT maps 16K pages and the kernel's are 4K, so agxdrm takes memory
 * whose 16K pages are physically contiguous: here two large-page shared
 * memory objects (2 MB pages, shm_create_largepage). The CPU writes a
 * pattern into A; the GPU copies A's first half into B and fills A's second
 * half; the CPU checks both, through its own mappings, with no flush or
 * invalidate. Ordinary memory (16K-aligned malloc) is tried too: agxdrm
 * refuses it unless its pages happen to be contiguous, which is reported,
 * not failed.
 *
 * Build: cc -O2 -Wall -I/usr/local/include -L/usr/local/lib \
 *     -o vkhostptr vkhostptr.c -lvulkan
 */
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define	SIZE		(2u << 20)	/* one large page */
#define	HALF		(SIZE / 2)
#define	FILL		0xabcd1234u

static int failures, checks;

static void
expect(int ok, const char *what)
{

	checks++;
	if (!ok)
		failures++;
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
}

#define CHECK(call) do { \
	VkResult result_ = (call); \
	if (result_ != VK_SUCCESS) { \
		printf("FAIL: %s: VkResult %d\n", #call, result_); \
		exit(1); \
	} \
} while (0)

static VkDevice device;
static VkPhysicalDevice physical;
static PFN_vkGetMemoryHostPointerPropertiesEXT host_props;

/* 2 MB of physically contiguous shared memory, mapped. */
static uint32_t *
large_page(void)
{
	void *p;
	int fd;

	fd = shm_create_largepage(SHM_ANON, O_RDWR, 1,
	    SHM_LARGEPAGE_ALLOC_DEFAULT, 0600);
	if (fd < 0 || ftruncate(fd, SIZE) != 0) {
		printf("FAIL: shm_create_largepage: %s\n", strerror(errno));
		exit(1);
	}
	p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		printf("FAIL: mmap: %s\n", strerror(errno));
		exit(1);
	}
	return (p);
}

/* A buffer on p's size bytes, imported; VK_NULL_HANDLE if refused. */
static VkBuffer
import(void *p, VkDeviceSize size, VkDeviceMemory *memp, VkResult *why)
{
	VkMemoryHostPointerPropertiesEXT props = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
	};
	VkPhysicalDeviceMemoryProperties mem;
	VkMemoryRequirements req;
	VkBuffer buf;
	uint32_t type;

	*why = host_props(device,
	    VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &props);
	if (*why != VK_SUCCESS)
		return (VK_NULL_HANDLE);
	CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.pNext = &(VkExternalMemoryBufferCreateInfo) {
			.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
			.handleTypes =
			    VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
		},
		.size = size,
		.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
		    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
	}, NULL, &buf));
	vkGetBufferMemoryRequirements(device, buf, &req);
	vkGetPhysicalDeviceMemoryProperties(physical, &mem);
	for (type = 0; type < mem.memoryTypeCount; type++)
		if ((props.memoryTypeBits & req.memoryTypeBits &
		    (1u << type)) != 0)
			break;
	if (type == mem.memoryTypeCount) {
		*why = VK_ERROR_FEATURE_NOT_PRESENT;
		vkDestroyBuffer(device, buf, NULL);
		return (VK_NULL_HANDLE);
	}
	*why = vkAllocateMemory(device, &(VkMemoryAllocateInfo) {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = &(VkImportMemoryHostPointerInfoEXT) {
			.sType =
			    VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
			.handleType =
			    VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
			.pHostPointer = p,
		},
		.allocationSize = size,
		.memoryTypeIndex = type,
	}, NULL, memp);
	if (*why != VK_SUCCESS) {
		vkDestroyBuffer(device, buf, NULL);
		return (VK_NULL_HANDLE);
	}
	CHECK(vkBindBufferMemory(device, buf, *memp, 0));
	return (buf);
}

int
main(void)
{
	VkInstance instance;
	VkQueue queue;
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkBuffer a, b, c;
	VkDeviceMemory am, bm, cm;
	VkResult why;
	VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
		.sType =
	    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
	};
	VkPhysicalDeviceProperties2 props = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		.pNext = &hp,
	};
	VkExtensionProperties ext[512];
	uint32_t n = 1, next = 512, i, bad;
	uint32_t *pa, *pb;
	void *plain;
	int have = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	CHECK(vkCreateInstance(&(VkInstanceCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &(VkApplicationInfo) {
			.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.apiVersion = VK_API_VERSION_1_2,
		},
	}, NULL, &instance));
	/* Honeykrisp, not llvmpipe or another ICD */
	{
		VkPhysicalDevice all[8];

		n = 8;
		if (vkEnumeratePhysicalDevices(instance, &n, all) < 0)
			n = 0;
		for (i = 0; i < n; i++) {
			vkGetPhysicalDeviceProperties2(all[i], &props);
			if (strstr(props.properties.deviceName, "Apple") !=
			    NULL)
				break;
		}
		if (i == n) {
			printf("FAIL: no Apple GPU among %u devices\n", n);
			return (1);
		}
		physical = all[i];
	}
	printf("device: %s\n", props.properties.deviceName);
	CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &next, ext));
	for (i = 0; i < next; i++)
		if (strcmp(ext[i].extensionName,
		    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) == 0)
			have = 1;
	expect(have, "VK_EXT_external_memory_host offered (the kernel's "
	    "DRM_ASAHI_FEATURE_USERPTR)");
	if (!have)
		return (1);
	printf("minImportedHostPointerAlignment: %llu\n",
	    (unsigned long long)hp.minImportedHostPointerAlignment);

	CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
			.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
			.queueCount = 1,
			.pQueuePriorities = &(float){ 1.0f },
		},
		.enabledExtensionCount = 2,
		.ppEnabledExtensionNames = (const char *[]) {
			VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
			VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
		},
	}, NULL, &device));
	host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)
	    vkGetDeviceProcAddr(device, "vkGetMemoryHostPointerPropertiesEXT");
	vkGetDeviceQueue(device, 0, 0, &queue);

	pa = large_page();
	pb = large_page();
	for (i = 0; i < SIZE / 4; i++) {
		pa[i] = 0x51000000u + i;
		pb[i] = 0xdeadbeefu;
	}
	a = import(pa, SIZE, &am, &why);
	expect(a != VK_NULL_HANDLE, "large-page memory A imported");
	b = import(pb, SIZE, &bm, &why);
	expect(b != VK_NULL_HANDLE, "large-page memory B imported");
	if (a == VK_NULL_HANDLE || b == VK_NULL_HANDLE) {
		printf("import: VkResult %d\n", why);
		return (1);
	}

	CHECK(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	}, NULL, &pool));
	CHECK(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	}, &cmd));
	CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo) {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	}));
	vkCmdCopyBuffer(cmd, a, b, 1, &(VkBufferCopy) {
		.srcOffset = 0, .dstOffset = 0, .size = HALF });
	vkCmdFillBuffer(cmd, a, HALF, HALF, FILL);
	CHECK(vkEndCommandBuffer(cmd));
	CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo) {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &cmd,
	}, VK_NULL_HANDLE));
	CHECK(vkQueueWaitIdle(queue));

	for (bad = 0, i = 0; i < HALF / 4; i++)
		bad += pb[i] != 0x51000000u + i;
	expect(bad == 0, "GPU read A (CPU-written) and wrote B: the CPU sees "
	    "the copy");
	if (bad)
		printf("  %u words wrong; B[0] %#x\n", bad, pb[0]);
	for (bad = 0, i = HALF / 4; i < SIZE / 4; i++)
		bad += pb[i] != 0xdeadbeefu;
	expect(bad == 0, "B's second half untouched");
	for (bad = 0, i = HALF / 4; i < SIZE / 4; i++)
		bad += pa[i] != FILL;
	expect(bad == 0, "GPU filled A's second half in place");
	for (bad = 0, i = 0; i < HALF / 4; i++)
		bad += pa[i] != 0x51000000u + i;
	expect(bad == 0, "A's first half untouched");

	/* ordinary memory: usually not 16K-contiguous, so refused */
	plain = aligned_alloc(16384, 16 * 16384);
	memset(plain, 0x5a, 16 * 16384);
	c = import(plain, 16 * 16384, &cm, &why);
	printf("note: ordinary 16K-aligned memory %s (VkResult %d)\n",
	    c != VK_NULL_HANDLE ? "imported (its pages happened to be "
	    "contiguous)" : "refused", why);
	if (c != VK_NULL_HANDLE) {
		vkDestroyBuffer(device, c, NULL);
		vkFreeMemory(device, cm, NULL);
	}

	vkDestroyBuffer(device, a, NULL);
	vkDestroyBuffer(device, b, NULL);
	vkFreeMemory(device, am, NULL);
	vkFreeMemory(device, bm, NULL);
	vkDestroyCommandPool(device, pool, NULL);
	vkDestroyDevice(device, NULL);
	vkDestroyInstance(instance, NULL);
	printf("vkhostptr: %d/%d passed\n", checks - failures, checks);
	return (failures != 0);
}

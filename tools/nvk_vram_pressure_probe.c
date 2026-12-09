#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(call)                                                                 \
    do {                                                                            \
        VkResult check_result = (call);                                             \
        if (check_result != VK_SUCCESS) {                                           \
            printf("FAIL %s -> %d\n", #call, check_result);                         \
            exit(3);                                                                \
        }                                                                           \
    } while (0)

#define LOAD_INSTANCE(name) vk.name = (PFN_##name)vk.get_instance_proc(vk.instance, #name)
#define LOAD_DEVICE(name) vk.name = (PFN_##name)vk.get_device_proc(vk.device, #name)

enum { CHUNK_MIB = 256, PROBE_BYTES = 4u << 20, PROBE_WORDS = PROBE_BYTES / 4, IMAGE_SIDE = 1024 };
static const uint64_t chunk_bytes = (uint64_t)CHUNK_MIB << 20;

static struct {
    PFN_vkGetInstanceProcAddr get_instance_proc;
    PFN_vkGetDeviceProcAddr get_device_proc;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkCommandBuffer cmd;
    VkFence fence;
    uint32_t vram_type, host_type;
    uint64_t vram_heap_bytes;
    PFN_vkDestroyInstance vkDestroyInstance;
    PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
    PFN_vkCreateDevice vkCreateDevice;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;
    PFN_vkDestroyDevice vkDestroyDevice;
    PFN_vkDeviceWaitIdle vkDeviceWaitIdle;
    PFN_vkGetDeviceQueue vkGetDeviceQueue;
    PFN_vkAllocateMemory vkAllocateMemory;
    PFN_vkFreeMemory vkFreeMemory;
    PFN_vkMapMemory vkMapMemory;
    PFN_vkCreateCommandPool vkCreateCommandPool;
    PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer;
    PFN_vkEndCommandBuffer vkEndCommandBuffer;
    PFN_vkCmdFillBuffer vkCmdFillBuffer;
    PFN_vkCmdCopyBuffer vkCmdCopyBuffer;
    PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage;
    PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer;
    PFN_vkCmdClearColorImage vkCmdClearColorImage;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier;
    PFN_vkQueueSubmit vkQueueSubmit;
    PFN_vkCreateFence vkCreateFence;
    PFN_vkWaitForFences vkWaitForFences;
    PFN_vkResetFences vkResetFences;
    PFN_vkCreateBuffer vkCreateBuffer;
    PFN_vkDestroyBuffer vkDestroyBuffer;
    PFN_vkCreateImage vkCreateImage;
    PFN_vkDestroyImage vkDestroyImage;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
    PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements;
    PFN_vkBindBufferMemory vkBindBufferMemory;
    PFN_vkBindImageMemory vkBindImageMemory;
} vk;

typedef struct {
    VkDeviceMemory *chunks;
    unsigned count, capacity;
    VkResult stop_result;
} ChunkFill;

static const VkMemoryBarrier transfer_to_host = {
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT,
};

static const VkMemoryBarrier transfer_to_transfer = {
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
};

static void open_device(const char *library_path)
{
    void *library = dlopen(library_path, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        printf("FAIL dlopen: %s\n", dlerror());
        exit(2);
    }
    vk.get_instance_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
    if (!vk.get_instance_proc) {
        printf("FAIL %s exports no vk_icdGetInstanceProcAddr\n", library_path);
        exit(2);
    }
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)vk.get_instance_proc(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "nvk-vram-pressure",
                             .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    CHECK(create_instance(&instance_info, NULL, &vk.instance));
    LOAD_INSTANCE(vkDestroyInstance);
    LOAD_INSTANCE(vkEnumeratePhysicalDevices);
    LOAD_INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INSTANCE(vkGetPhysicalDeviceMemoryProperties);
    LOAD_INSTANCE(vkCreateDevice);
    LOAD_INSTANCE(vkGetDeviceProcAddr);
    vk.get_device_proc = vk.vkGetDeviceProcAddr;

    uint32_t device_count = 1;
    VkResult enumerated = vk.vkEnumeratePhysicalDevices(vk.instance, &device_count, &vk.physical);
    if ((enumerated != VK_SUCCESS && enumerated != VK_INCOMPLETE) || device_count == 0) {
        printf("FAIL no physical device (%d)\n", enumerated);
        exit(4);
    }

    VkPhysicalDeviceMemoryProperties memory;
    vk.vkGetPhysicalDeviceMemoryProperties(vk.physical, &memory);
    int vram = -1, host = -1;
    for (uint32_t t = 0; t < memory.memoryTypeCount; t++) {
        VkMemoryPropertyFlags flags = memory.memoryTypes[t].propertyFlags;
        int device_local = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
        int host_visible = (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        int host_coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        if (vram < 0 && device_local && !host_visible)
            vram = (int)t;
        if (host < 0 && !device_local && host_visible && host_coherent)
            host = (int)t;
    }
    if (vram < 0 || host < 0) {
        printf("FAIL memory types: vram=%d host=%d\n", vram, host);
        exit(4);
    }
    vk.vram_type = (uint32_t)vram;
    vk.host_type = (uint32_t)host;
    vk.vram_heap_bytes = memory.memoryHeaps[memory.memoryTypes[vram].heapIndex].size;
    printf("vram type %u heap %llu MiB, host type %u\n", vk.vram_type,
           (unsigned long long)(vk.vram_heap_bytes >> 20), vk.host_type);
    fflush(stdout);

    uint32_t family_count = 0;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &family_count, NULL);
    VkQueueFamilyProperties *families = calloc(family_count, sizeof *families);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(vk.physical, &family_count, families);
    uint32_t family = 0;
    while (family < family_count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        family++;
    free(families);
    if (family == family_count) {
        printf("FAIL no graphics queue family\n");
        exit(4);
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueFamilyIndex = family,
                                          .queueCount = 1,
                                          .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                      .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info};
    CHECK(vk.vkCreateDevice(vk.physical, &device_info, NULL, &vk.device));

    LOAD_DEVICE(vkDestroyDevice);
    LOAD_DEVICE(vkDeviceWaitIdle);
    LOAD_DEVICE(vkGetDeviceQueue);
    LOAD_DEVICE(vkAllocateMemory);
    LOAD_DEVICE(vkFreeMemory);
    LOAD_DEVICE(vkMapMemory);
    LOAD_DEVICE(vkCreateCommandPool);
    LOAD_DEVICE(vkAllocateCommandBuffers);
    LOAD_DEVICE(vkBeginCommandBuffer);
    LOAD_DEVICE(vkEndCommandBuffer);
    LOAD_DEVICE(vkCmdFillBuffer);
    LOAD_DEVICE(vkCmdCopyBuffer);
    LOAD_DEVICE(vkCmdCopyBufferToImage);
    LOAD_DEVICE(vkCmdCopyImageToBuffer);
    LOAD_DEVICE(vkCmdClearColorImage);
    LOAD_DEVICE(vkCmdPipelineBarrier);
    LOAD_DEVICE(vkQueueSubmit);
    LOAD_DEVICE(vkCreateFence);
    LOAD_DEVICE(vkWaitForFences);
    LOAD_DEVICE(vkResetFences);
    LOAD_DEVICE(vkCreateBuffer);
    LOAD_DEVICE(vkDestroyBuffer);
    LOAD_DEVICE(vkCreateImage);
    LOAD_DEVICE(vkDestroyImage);
    LOAD_DEVICE(vkGetBufferMemoryRequirements);
    LOAD_DEVICE(vkGetImageMemoryRequirements);
    LOAD_DEVICE(vkBindBufferMemory);
    LOAD_DEVICE(vkBindImageMemory);

    vk.vkGetDeviceQueue(vk.device, family, 0, &vk.queue);
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                         .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                         .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vk.vkCreateCommandPool(vk.device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo cmd_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1};
    CHECK(vk.vkAllocateCommandBuffers(vk.device, &cmd_info, &vk.cmd));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vk.vkCreateFence(vk.device, &fence_info, NULL, &vk.fence));
}

static void begin_commands(void)
{
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vk.vkBeginCommandBuffer(vk.cmd, &begin));
}

static void submit_commands(void)
{
    CHECK(vk.vkEndCommandBuffer(vk.cmd));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &vk.cmd};
    CHECK(vk.vkQueueSubmit(vk.queue, 1, &submit, vk.fence));
}

static void wait_commands(void)
{
    CHECK(vk.vkWaitForFences(vk.device, 1, &vk.fence, VK_TRUE, UINT64_MAX));
    CHECK(vk.vkResetFences(vk.device, 1, &vk.fence));
}

static VkResult allocate_chunk(VkDeviceMemory *memory)
{
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = chunk_bytes,
                                 .memoryTypeIndex = vk.vram_type};
    return vk.vkAllocateMemory(vk.device, &info, NULL, memory);
}

static ChunkFill fill_vram(uint64_t target_bytes)
{
    ChunkFill fill = {.capacity = (unsigned)(target_bytes / chunk_bytes) + 1, .stop_result = VK_SUCCESS};
    fill.chunks = calloc(fill.capacity, sizeof *fill.chunks);
    while (fill.count < fill.capacity && (uint64_t)fill.count * chunk_bytes < target_bytes) {
        fill.stop_result = allocate_chunk(&fill.chunks[fill.count]);
        if (fill.stop_result != VK_SUCCESS)
            break;
        fill.count++;
    }
    printf("allocated %u x %u MiB = %llu MiB of a %llu MiB target, stop result %d\n", fill.count, CHUNK_MIB,
           (unsigned long long)(((uint64_t)fill.count * chunk_bytes) >> 20), (unsigned long long)(target_bytes >> 20),
           fill.stop_result);
    fflush(stdout);
    return fill;
}

static void release_fill(ChunkFill *fill)
{
    vk.vkDeviceWaitIdle(vk.device);
    for (unsigned i = 0; i < fill->count; i++)
        vk.vkFreeMemory(vk.device, fill->chunks[i], NULL);
    free(fill->chunks);
}

static VkBuffer create_buffer(VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
    VkBuffer buffer;
    CHECK(vk.vkCreateBuffer(vk.device, &info, NULL, &buffer));
    return buffer;
}

static int check_refusal(void)
{
    ChunkFill fill = fill_vram(vk.vram_heap_bytes + (1ull << 30));
    uint64_t allocated = (uint64_t)fill.count * chunk_bytes;
    int failed = 0;
    if (fill.stop_result != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        printf("FAIL expected VK_ERROR_OUT_OF_DEVICE_MEMORY before the target, got %d\n", fill.stop_result);
        failed = 1;
    } else if (allocated > vk.vram_heap_bytes) {
        printf("FAIL %llu MiB allocated beyond the %llu MiB heap with spill off\n",
               (unsigned long long)(allocated >> 20), (unsigned long long)(vk.vram_heap_bytes >> 20));
        failed = 1;
    } else {
        printf("PASS refused at %llu MiB with VK_ERROR_OUT_OF_DEVICE_MEMORY\n", (unsigned long long)(allocated >> 20));
    }
    release_fill(&fill);
    return failed;
}

static int check_reclaim(void)
{
    ChunkFill fill = fill_vram(vk.vram_heap_bytes + (1ull << 30));
    int failed = 0;
    if (fill.stop_result != VK_ERROR_OUT_OF_DEVICE_MEMORY || fill.count < 4) {
        printf("FAIL VRAM did not fill (stop result %d after %u chunks)\n", fill.stop_result, fill.count);
        release_fill(&fill);
        return 1;
    }
    VkBuffer busy = create_buffer(chunk_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    CHECK(vk.vkBindBufferMemory(vk.device, busy, fill.chunks[0], 0));
    begin_commands();
    for (uint32_t pass = 0; pass < 200; pass++)
        vk.vkCmdFillBuffer(vk.cmd, busy, 0, VK_WHOLE_SIZE, pass);
    submit_commands();

    vk.vkFreeMemory(vk.device, fill.chunks[fill.count - 1], NULL);
    vk.vkFreeMemory(vk.device, fill.chunks[fill.count - 2], NULL);
    fill.count -= 2;
    VkResult first = allocate_chunk(&fill.chunks[fill.count]);
    if (first == VK_SUCCESS)
        fill.count++;
    VkResult second = allocate_chunk(&fill.chunks[fill.count]);
    if (second == VK_SUCCESS)
        fill.count++;
    VkResult still_running = vk.vkWaitForFences(vk.device, 1, &vk.fence, VK_TRUE, 0);
    printf("%s reallocated 2 freed chunks with GPU work in flight: %d %d (work still running afterwards: %s)\n",
           first == VK_SUCCESS && second == VK_SUCCESS ? "PASS" : "FAIL", first, second,
           still_running == VK_TIMEOUT ? "yes" : "no");
    failed = first != VK_SUCCESS || second != VK_SUCCESS;
    wait_commands();
    vk.vkDestroyBuffer(vk.device, busy, NULL);
    release_fill(&fill);
    return failed;
}

static void copy_to_host(VkBuffer source, VkBuffer host_buffer)
{
    VkBufferCopy region = {0, 0, PROBE_BYTES};
    vk.vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                            &transfer_to_transfer, 0, NULL, 0, NULL);
    vk.vkCmdCopyBuffer(vk.cmd, source, host_buffer, 1, &region);
    vk.vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                            &transfer_to_host, 0, NULL, 0, NULL);
}

static void transition(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst)
{
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    .srcAccessMask = src,
                                    .dstAccessMask = dst,
                                    .oldLayout = from,
                                    .newLayout = to,
                                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .image = image,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkPipelineStageFlags src_stage = from == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                                       : VK_PIPELINE_STAGE_TRANSFER_BIT;
    vk.vkCmdPipelineBarrier(vk.cmd, src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
}

static int report_mismatches(const char *what, unsigned bad)
{
    printf("%s %s, %u mismatches\n", bad ? "FAIL" : "PASS", what, bad);
    return bad != 0;
}

static int check_spill(void)
{
    uint64_t target = vk.vram_heap_bytes + (1ull << 30);
    ChunkFill fill = fill_vram(target);
    int failed = 0;
    if (fill.stop_result != VK_SUCCESS || (uint64_t)fill.count * chunk_bytes <= vk.vram_heap_bytes) {
        printf("FAIL allocations stopped before passing the VRAM heap with spill on: %d\n", fill.stop_result);
        release_fill(&fill);
        return 1;
    }

    VkBufferUsageFlags transfer = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer host_buffer = create_buffer(PROBE_BYTES, transfer);
    VkMemoryRequirements host_requirements;
    vk.vkGetBufferMemoryRequirements(vk.device, host_buffer, &host_requirements);
    VkMemoryAllocateInfo host_info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                      .allocationSize = host_requirements.size,
                                      .memoryTypeIndex = vk.host_type};
    VkDeviceMemory host_memory;
    CHECK(vk.vkAllocateMemory(vk.device, &host_info, NULL, &host_memory));
    CHECK(vk.vkBindBufferMemory(vk.device, host_buffer, host_memory, 0));
    uint32_t *host;
    CHECK(vk.vkMapMemory(vk.device, host_memory, 0, VK_WHOLE_SIZE, 0, (void **)&host));

    VkBuffer spilled = create_buffer(PROBE_BYTES, transfer);
    CHECK(vk.vkBindBufferMemory(vk.device, spilled, fill.chunks[fill.count - 1], chunk_bytes - PROBE_BYTES));
    begin_commands();
    vk.vkCmdFillBuffer(vk.cmd, spilled, 0, VK_WHOLE_SIZE, 0x5a17c0deu);
    copy_to_host(spilled, host_buffer);
    submit_commands();
    wait_commands();
    unsigned bad = 0;
    for (unsigned i = 0; i < PROBE_WORDS; i++)
        bad += host[i] != 0x5a17c0deu;
    failed |= report_mismatches("spilled buffer GPU fill and readback", bad);

    VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                    .imageType = VK_IMAGE_TYPE_2D,
                                    .format = VK_FORMAT_R8G8B8A8_UNORM,
                                    .extent = {IMAGE_SIDE, IMAGE_SIDE, 1},
                                    .mipLevels = 1,
                                    .arrayLayers = 1,
                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    CHECK(vk.vkCreateImage(vk.device, &image_info, NULL, &image));
    VkMemoryRequirements image_requirements;
    vk.vkGetImageMemoryRequirements(vk.device, image, &image_requirements);
    VkMemoryAllocateInfo image_memory_info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                              .allocationSize = image_requirements.size,
                                              .memoryTypeIndex = vk.vram_type};
    VkDeviceMemory image_memory;
    CHECK(vk.vkAllocateMemory(vk.device, &image_memory_info, NULL, &image_memory));
    CHECK(vk.vkBindImageMemory(vk.device, image, image_memory, 0));

    VkBufferImageCopy whole = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {IMAGE_SIDE, IMAGE_SIDE, 1}};
    for (unsigned i = 0; i < PROBE_WORDS; i++)
        host[i] = i * 2654435761u;
    begin_commands();
    transition(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    vk.vkCmdCopyBufferToImage(vk.cmd, host_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vk.vkCmdCopyImageToBuffer(vk.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, spilled, 1, &whole);
    copy_to_host(spilled, host_buffer);
    submit_commands();
    wait_commands();
    bad = 0;
    for (unsigned i = 0; i < PROBE_WORDS; i++)
        bad += host[i] != i * 2654435761u;
    failed |= report_mismatches("optimal 1024x1024 image round trip through a spilled buffer", bad);

    enum { PATCH_X = 300, PATCH_Y = 500, PATCH_W = 128, PATCH_H = 64 };
    VkBufferImageCopy patch = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {PATCH_X, PATCH_Y, 0}, {PATCH_W, PATCH_H, 1}};
    VkClearColorValue red = {.float32 = {1, 0, 0, 1}};
    VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (unsigned i = 0; i < PATCH_W * PATCH_H; i++)
        host[i] = 0xff00ff00u ^ i;
    begin_commands();
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vk.vkCmdClearColorImage(vk.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &color);
    vk.vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                            &transfer_to_transfer, 0, NULL, 0, NULL);
    vk.vkCmdCopyBufferToImage(vk.cmd, host_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &patch);
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vk.vkCmdCopyImageToBuffer(vk.cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, spilled, 1, &whole);
    copy_to_host(spilled, host_buffer);
    submit_commands();
    wait_commands();
    bad = 0;
    for (unsigned y = 0; y < IMAGE_SIDE; y++) {
        for (unsigned x = 0; x < IMAGE_SIDE; x++) {
            int inside = x >= PATCH_X && x < PATCH_X + PATCH_W && y >= PATCH_Y && y < PATCH_Y + PATCH_H;
            uint32_t want = inside ? 0xff00ff00u ^ ((y - PATCH_Y) * PATCH_W + (x - PATCH_X)) : 0xff0000ffu;
            bad += host[y * IMAGE_SIDE + x] != want;
        }
    }
    failed |= report_mismatches("image clear and partial upload read back through a spilled buffer", bad);

    vk.vkDestroyImage(vk.device, image, NULL);
    vk.vkFreeMemory(vk.device, image_memory, NULL);
    vk.vkDestroyBuffer(vk.device, spilled, NULL);
    vk.vkDestroyBuffer(vk.device, host_buffer, NULL);
    vk.vkFreeMemory(vk.device, host_memory, NULL);
    release_fill(&fill);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s LIBRARY refusal|reclaim|spill\n", argv[0]);
        return 2;
    }
    const char *mode = argv[2];
    int (*check)(void) = !strcmp(mode, "refusal") ? check_refusal
                       : !strcmp(mode, "reclaim") ? check_reclaim
                       : !strcmp(mode, "spill")   ? check_spill
                                                  : NULL;
    if (!check) {
        fprintf(stderr, "unknown mode %s\n", mode);
        return 2;
    }
    open_device(argv[1]);
    int failed = check();
    vk.vkDestroyDevice(vk.device, NULL);
    vk.vkDestroyInstance(vk.instance, NULL);
    printf("RESULT %s %s\n", mode, failed ? "FAIL" : "PASS");
    return failed;
}

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PFN_vkGetInstanceProcAddr get_proc;

#define PROC(instance, name) ((PFN_vk##name)get_proc(instance, "vk" #name))
#define CHECK(call) do {                        \
    VkResult result = (call);                   \
    if (result != VK_SUCCESS) {                 \
        fprintf(stderr, "%s: %d\n", #call, result); \
        exit(2);                                \
    }                                           \
} while (0)

struct Adapter {
    VkInstance instance;
    VkPhysicalDevice gpu;
    uint8_t uuid[VK_UUID_SIZE];
};

static struct Adapter open_adapter(const uint8_t *match)
{
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .apiVersion = VK_API_VERSION_1_1,
        .pApplicationName = "NVK process heap budget",
    };
    VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    struct Adapter adapter = {0};
    CHECK(PROC(NULL, CreateInstance)(&info, NULL, &adapter.instance));
    PFN_vkEnumeratePhysicalDevices enumerate = PROC(adapter.instance, EnumeratePhysicalDevices);
    uint32_t count = 0;
    CHECK(enumerate(adapter.instance, &count, NULL));
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    if (!count || !devices)
        exit(2);
    CHECK(enumerate(adapter.instance, &count, devices));
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &id,
        };
        PROC(adapter.instance, GetPhysicalDeviceProperties2)(devices[i], &props);
        if (props.properties.vendorID == 0x10de && (!match || !memcmp(match, id.deviceUUID, VK_UUID_SIZE))) {
            adapter.gpu = devices[i];
            memcpy(adapter.uuid, id.deviceUUID, VK_UUID_SIZE);
            break;
        }
    }
    free(devices);
    if (!adapter.gpu) {
        fprintf(stderr, "Could not find the requested NVIDIA GPU\n");
        exit(2);
    }
    return adapter;
}

static uint64_t heap_usage(struct Adapter adapter, uint32_t heap)
{
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT,
    };
    VkPhysicalDeviceMemoryProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
        .pNext = &budget,
    };
    PROC(adapter.instance, GetPhysicalDeviceMemoryProperties2)(adapter.gpu, &props);
    return budget.heapUsage[heap];
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s PATH_TO_NVK_LIBRARY\n", argv[0]);
        return 2;
    }
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    get_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    if (!get_proc)
        get_proc = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
    if (!get_proc)
        return 2;
    struct Adapter owner = open_adapter(NULL);
    struct Adapter observer = open_adapter(owner.uuid);
    VkPhysicalDeviceMemoryProperties props;
    PROC(owner.instance, GetPhysicalDeviceMemoryProperties)(owner.gpu, &props);
    uint32_t type = 0;
    while (type < props.memoryTypeCount && !(props.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        type++;
    if (type == props.memoryTypeCount)
        return 2;
    uint32_t heap = props.memoryTypes[type].heapIndex;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const char *extension = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    VkDeviceCreateInfo create = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = &extension,
    };
    VkDevice device;
    CHECK(PROC(owner.instance, CreateDevice)(owner.gpu, &create, NULL, &device));
    VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = 64u << 20,
        .memoryTypeIndex = type,
    };
    uint64_t before = heap_usage(owner, heap);
    uint64_t observed_before = heap_usage(observer, heap);
    VkDeviceMemory memory;
    CHECK(PROC(owner.instance, AllocateMemory)(device, &alloc, NULL, &memory));
    uint64_t during = heap_usage(owner, heap);
    uint64_t observed = heap_usage(observer, heap);
    PROC(observer.instance, DestroyInstance)(observer.instance, NULL);
    observer = open_adapter(owner.uuid);
    uint64_t reopened = heap_usage(observer, heap);
    PROC(owner.instance, FreeMemory)(device, memory, NULL);
    uint64_t after = heap_usage(owner, heap);
    uint64_t observed_after = heap_usage(observer, heap);
    PROC(owner.instance, DestroyDevice)(device, NULL);
    PROC(observer.instance, DestroyInstance)(observer.instance, NULL);
    PROC(owner.instance, DestroyInstance)(owner.instance, NULL);
    printf("Owner     before %" PRIu64 " allocated %" PRIu64 " freed %" PRIu64 "\n", before, during, after);
    printf("Observer  before %" PRIu64 " allocated %" PRIu64 " reopened %" PRIu64 " freed %" PRIu64 "\n",
           observed_before, observed, reopened, observed_after);
    return !(during >= before + alloc.allocationSize && after == before &&
             observed_before == before && observed == during && reopened == during && observed_after == after);
}

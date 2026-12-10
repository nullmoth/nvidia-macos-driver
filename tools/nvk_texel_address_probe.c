#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define LOAD(instance, name) ((PFN_vk##name)get(instance, "vk" #name))
#define CHECK(call) do { if ((call) != VK_SUCCESS) { fprintf(stderr, "%s failed\n", #call); return 2; } } while (0)

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library)
        return 2;
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    if (!get)
        get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
    if (!get)
        return 2;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(LOAD(NULL, CreateInstance)(&ci, NULL, &instance));
    uint32_t count = 0;
    CHECK(LOAD(instance, EnumeratePhysicalDevices)(instance, &count, NULL));
    VkPhysicalDevice *adapters = calloc(count, sizeof(*adapters));
    if (!count || !adapters)
        return 2;
    CHECK(LOAD(instance, EnumeratePhysicalDevices)(instance, &count, adapters));
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkPhysicalDeviceDescriptorBufferPropertiesEXT desc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &desc};
    for (uint32_t i = 0; i < count; ++i) {
        LOAD(instance, GetPhysicalDeviceProperties2)(adapters[i], &props);
        if (props.properties.vendorID == 0x10de) {
            gpu = adapters[i];
            break;
        }
    }
    free(adapters);
    if (!gpu || desc.uniformTexelBufferDescriptorSize < sizeof(uint32_t))
        return 2;
    VkPhysicalDeviceBufferDeviceAddressFeatures bda = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .bufferDeviceAddress = VK_TRUE};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, .pNext = &bda, .descriptorBuffer = VK_TRUE};
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extension = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension};
    VkDevice device;
    CHECK(LOAD(instance, CreateDevice)(gpu, &device_info, NULL, &device));
    VkBufferCreateInfo buf_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT};
    VkBuffer buf;
    CHECK(LOAD(instance, CreateBuffer)(device, &buf_info, NULL, &buf));
    VkMemoryRequirements req;
    LOAD(instance, GetBufferMemoryRequirements)(device, buf, &req);
    if (!req.memoryTypeBits)
        return 2;
    VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &flags, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)__builtin_ctz(req.memoryTypeBits)};
    VkDeviceMemory memory;
    CHECK(LOAD(instance, AllocateMemory)(device, &alloc, NULL, &memory));
    CHECK(LOAD(instance, BindBufferMemory)(device, buf, memory, 0));
    VkBufferDeviceAddressInfo addr = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
    VkDescriptorAddressInfoEXT view = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT, .address = LOAD(instance, GetBufferDeviceAddress)(device, &addr), .range = buf_info.size, .format = VK_FORMAT_R32_UINT};
    VkDescriptorGetInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .data.pUniformTexelBuffer = &view};
    void *bytes = calloc(1, desc.uniformTexelBufferDescriptorSize);
    if (!view.address || !bytes)
        return 2;
    LOAD(instance, GetDescriptorEXT)(device, &info, desc.uniformTexelBufferDescriptorSize, bytes);
    uint32_t index;
    memcpy(&index, bytes, sizeof(index));
    printf("%s, NVK texel descriptor image index %u\n", props.properties.deviceName, index);
    free(bytes);
    LOAD(instance, DestroyBuffer)(device, buf, NULL);
    LOAD(instance, FreeMemory)(device, memory, NULL);
    LOAD(instance, DestroyDevice)(device, NULL);
    LOAD(instance, DestroyInstance)(instance, NULL);
    return index == 0;
}

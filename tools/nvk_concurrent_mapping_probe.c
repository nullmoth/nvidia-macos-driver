#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

enum { workers = 16, rounds = 400, memory_size = 65536 };

static void check(VkResult status, const char *operation)
{
   if (status != VK_SUCCESS) {
      fprintf(stderr, "%s failed: %d\n", operation, status);
      exit(1);
   }
}

#define CHECK(call) check((call), #call)

struct context {
   VkDevice device;
   VkDeviceMemory memory;
   PFN_vkMapMemory map;
   PFN_vkUnmapMemory unmap;
   uint32_t id;
};

static void *test_map(void *arg)
{
   struct context *test = arg;
   for (uint32_t i = 0; i < rounds; ++i) {
      uint32_t *address;
      CHECK(test->map(test->device, test->memory, 0, VK_WHOLE_SIZE, 0,
                      (void **)&address));
      uint32_t expected = test->id * rounds + i;
      if (i && *address != expected - 1) {
         fprintf(stderr, "memory changed across remap at thread %u step %u\n", test->id, i);
         exit(1);
      }
      *address = expected;
      test->unmap(test->device, test->memory);
   }
   return NULL;
}

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) {
      fprintf(stderr, "dlopen: %s\n", dlerror());
      return 2;
   }
   PFN_vkGetInstanceProcAddr gipa =
      (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
   if (!gipa)
      gipa = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
   if (!gipa)
      return 2;
#define GLOBAL(name) ((PFN_##name)gipa(VK_NULL_HANDLE, #name))
#define INSTANCE(name) ((PFN_##name)gipa(instance, #name))
#define DEVICE(name) ((PFN_##name)gdpa(device, #name))
   const VkApplicationInfo application = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "Concurrent host memory map check",
      .apiVersion = VK_API_VERSION_1_3,
   };
   const VkInstanceCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application,
   };
   VkInstance instance;
   CHECK(GLOBAL(vkCreateInstance)(&info, NULL, &instance));
   VkPhysicalDevice adapters[8];
   uint32_t count = 8;
   CHECK(INSTANCE(vkEnumeratePhysicalDevices)(instance, &count, adapters));
   VkPhysicalDevice adapter = VK_NULL_HANDLE;
   for (uint32_t i = 0; i < count; ++i) {
      VkPhysicalDeviceProperties properties;
      INSTANCE(vkGetPhysicalDeviceProperties)(adapters[i], &properties);
      if (properties.vendorID == 0x10de) {
         adapter = adapters[i];
         printf("Adapter: %s\n", properties.deviceName);
         break;
      }
   }
   if (!adapter)
      return 2;
   VkPhysicalDeviceMemoryProperties properties;
   INSTANCE(vkGetPhysicalDeviceMemoryProperties)(adapter, &properties);
   uint32_t type = UINT32_MAX;
   const VkMemoryPropertyFlags required =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
      VkMemoryPropertyFlags flags = properties.memoryTypes[i].propertyFlags;
      if ((flags & required) == required && !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
         type = i;
         break;
      }
   }
   if (type == UINT32_MAX)
      return 2;
   const float priority = 0.5f;
   const VkDeviceQueueCreateInfo queue = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority,
   };
   const VkDeviceCreateInfo config = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
   };
   VkDevice device;
   CHECK(INSTANCE(vkCreateDevice)(adapter, &config, NULL, &device));
   PFN_vkGetDeviceProcAddr gdpa = INSTANCE(vkGetDeviceProcAddr);
   const VkMemoryAllocateInfo memory = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = memory_size,
      .memoryTypeIndex = type,
   };
   pthread_t threads[workers];
   struct context work[workers];
   for (uint32_t i = 0; i < workers; ++i) {
      work[i] = (struct context){ .device = device, .map = DEVICE(vkMapMemory),
                                .unmap = DEVICE(vkUnmapMemory), .id = i };
      CHECK(DEVICE(vkAllocateMemory)(device, &memory, NULL, &work[i].memory));
   }
   for (uint32_t i = 0; i < workers; ++i) {
      if (pthread_create(&threads[i], NULL, test_map, &work[i]))
         return 3;
   }
   for (uint32_t i = 0; i < workers; ++i) {
      if (pthread_join(threads[i], NULL))
         return 3;
      DEVICE(vkFreeMemory)(device, work[i].memory, NULL);
   }
   DEVICE(vkDestroyDevice)(device, NULL);
   INSTANCE(vkDestroyInstance)(instance, NULL);
   printf("Checked %d independent map/unmap operations\n", workers * rounds);
   return 0;
}

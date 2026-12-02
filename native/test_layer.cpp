// Hardware verification test for VkLayer_beamng_vram_opt.dll v2.1.0 via real Windows vulkan-1.dll
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VKAPI_CALL __stdcall
#define VKAPI_PTR __stdcall

using VkFlags = uint32_t;
using VkDeviceSize = uint64_t;
using VkResult = int32_t;
using VkStructureType = int32_t;

struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;
struct VkDeviceMemory_T;
using VkInstance = VkInstance_T*;
using VkPhysicalDevice = VkPhysicalDevice_T*;
using VkDevice = VkDevice_T*;
using VkQueue = VkQueue_T*;
using VkDeviceMemory = VkDeviceMemory_T*;
using VkCommandPool = uint64_t;
using VkDescriptorPool = uint64_t;
using VkFence = uint64_t;
using PFN_vkVoidFunction = void(VKAPI_PTR*)();

struct VkApplicationInfo {
  VkStructureType sType;
  const void* pNext;
  const char* pApplicationName;
  uint32_t applicationVersion;
  const char* pEngineName;
  uint32_t engineVersion;
  uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  const VkApplicationInfo* pApplicationInfo;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
};

struct VkDeviceQueueCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueFamilyIndex;
  uint32_t queueCount;
  const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueCreateInfoCount;
  const VkDeviceQueueCreateInfo* pQueueCreateInfos;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
  const void* pEnabledFeatures;
};

struct VkMemoryType { VkFlags propertyFlags; uint32_t heapIndex; };
struct VkMemoryHeap { VkDeviceSize size; VkFlags flags; uint32_t _pad; };
struct VkPhysicalDeviceMemoryProperties {
  uint32_t memoryTypeCount;
  VkMemoryType memoryTypes[32];
  uint32_t memoryHeapCount;
  VkMemoryHeap memoryHeaps[16];
};
struct VkPhysicalDeviceMemoryProperties2 {
  VkStructureType sType;
  void* pNext;
  VkPhysicalDeviceMemoryProperties memoryProperties;
};
struct VkPhysicalDeviceMemoryBudgetPropertiesEXT {
  VkStructureType sType;
  void* pNext;
  VkDeviceSize heapBudget[16];
  VkDeviceSize heapUsage[16];
};
struct VkPhysicalDeviceProperties {
  uint32_t apiVersion;
  uint32_t driverVersion;
  uint32_t vendorID;
  uint32_t deviceID;
  uint32_t deviceType;
  char deviceName[256];
  uint8_t pipelineCacheUUID[16];
  alignas(8) uint8_t limitsAndSparse[736];
};
struct VkMemoryAllocateInfo {
  VkStructureType sType;
  const void* pNext;
  VkDeviceSize allocationSize;
  uint32_t memoryTypeIndex;
};
struct VkMemoryPriorityAllocateInfoEXT {
  VkStructureType sType;
  const void* pNext;
  float priority;
};
struct VkCommandPoolCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueFamilyIndex;
};
struct VkDescriptorPoolSize {
  uint32_t type;
  uint32_t descriptorCount;
};
struct VkDescriptorPoolCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  uint32_t maxSets;
  uint32_t poolSizeCount;
  const VkDescriptorPoolSize* pPoolSizes;
};

static uint32_t vkMakeVersion(uint32_t major, uint32_t minor, uint32_t patch) {
  return (major << 22) | (minor << 12) | patch;
}

static void printStatsSnapshot(const char* label) {
  wchar_t path[MAX_PATH]{};
  DWORD len = GetEnvironmentVariableW(L"BEAMNG_VRAM_LAYER_STATS_PATH", path, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return;
  FILE* f = _wfopen(path, L"rb");
  if (!f) {
    printf("%s: <no stats file>\n", label);
    return;
  }
  char buf[1024]{};
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
  printf("%s: %s\n", label, buf);
}

int main() {
  HMODULE vk = LoadLibraryW(L"vulkan-1.dll");
  if (!vk) {
    printf("FAIL: could not load vulkan-1.dll\n");
    return 1;
  }

  auto pGetInstProc = reinterpret_cast<PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*)>(
    reinterpret_cast<void*>(GetProcAddress(vk, "vkGetInstanceProcAddr"))
  );
  auto pCreateInstance = reinterpret_cast<VkResult(VKAPI_PTR*)(const VkInstanceCreateInfo*, const void*, VkInstance*)>(
    reinterpret_cast<void*>(pGetInstProc(nullptr, "vkCreateInstance"))
  );

  const char* instExts[] = {"VK_KHR_get_physical_device_properties2", "VK_KHR_external_memory_capabilities"};
  VkApplicationInfo appInfo{0, nullptr, "LayerSmokeTest", 1, "BeamTest", 1, vkMakeVersion(1, 2, 0)};
  VkInstanceCreateInfo ici{1, nullptr, 0, &appInfo, 0, nullptr, 2, instExts};

  VkInstance instance = nullptr;
  VkResult res = pCreateInstance(&ici, nullptr, &instance);
  if (res != 0 || !instance) {
    printf("FAIL: vkCreateInstance=%d\n", res);
    return 2;
  }

  auto pEnumPhys = reinterpret_cast<VkResult(VKAPI_PTR*)(VkInstance, uint32_t*, VkPhysicalDevice*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkEnumeratePhysicalDevices"))
  );
  auto pGetProps = reinterpret_cast<void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceProperties*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkGetPhysicalDeviceProperties"))
  );
  auto pGetMemProps2 = reinterpret_cast<void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkGetPhysicalDeviceMemoryProperties2"))
  );
  auto pCreateDevice = reinterpret_cast<VkResult(VKAPI_PTR*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkCreateDevice"))
  );
  auto pDestroyInstance = reinterpret_cast<void(VKAPI_PTR*)(VkInstance, const void*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkDestroyInstance"))
  );
  auto pGetDevProc = reinterpret_cast<PFN_vkVoidFunction(VKAPI_PTR*)(VkDevice, const char*)>(
    reinterpret_cast<void*>(pGetInstProc(instance, "vkGetDeviceProcAddr"))
  );

  uint32_t devCount = 0;
  pEnumPhys(instance, &devCount, nullptr);
  if (devCount == 0) {
    printf("FAIL: 0 physical devices\n");
    pDestroyInstance(instance, nullptr);
    return 3;
  }
  VkPhysicalDevice physDevs[8]{};
  if (devCount > 8) devCount = 8;
  pEnumPhys(instance, &devCount, physDevs);

  VkPhysicalDevice chosen = physDevs[0];
  VkPhysicalDeviceProperties chosenProps{};
  for (uint32_t i = 0; i < devCount; ++i) {
    VkPhysicalDeviceProperties pr{};
    pGetProps(physDevs[i], &pr);
    if (pr.deviceType == 2) {
      chosen = physDevs[i];
      chosenProps = pr;
      break;
    }
    chosenProps = pr;
  }
  printf("GPU: %s (vendor=0x%04x, device=0x%04x)\n", chosenProps.deviceName, chosenProps.vendorID, chosenProps.deviceID);

  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
  budget.sType = 1000237000;
  VkPhysicalDeviceMemoryProperties2 mp2{};
  mp2.sType = 1000059006;
  mp2.pNext = &budget;
  pGetMemProps2(chosen, &mp2);

  uint32_t localType = UINT32_MAX;
  uint32_t nonLocalType = UINT32_MAX;
  uint32_t primaryHeap = UINT32_MAX;
  uint64_t bestHeapSize = 0;
  for (uint32_t h = 0; h < mp2.memoryProperties.memoryHeapCount && h < 16; ++h) {
    if ((mp2.memoryProperties.memoryHeaps[h].flags & 1u) && mp2.memoryProperties.memoryHeaps[h].size > bestHeapSize) {
      bestHeapSize = mp2.memoryProperties.memoryHeaps[h].size;
      primaryHeap = h;
    }
  }
  for (uint32_t t = 0; t < mp2.memoryProperties.memoryTypeCount && t < 32; ++t) {
    VkFlags f = mp2.memoryProperties.memoryTypes[t].propertyFlags;
    if (localType == UINT32_MAX && (f & 1u) && !(f & 2u)) localType = t;
    if (nonLocalType == UINT32_MAX && !(f & 1u) && (f & 2u)) nonLocalType = t;
  }
  if (primaryHeap != UINT32_MAX) {
    printf("Heap[%u]: size=%llu MB, reportedBudget=%llu MB, usage=%llu MB\n",
      primaryHeap,
      static_cast<unsigned long long>(mp2.memoryProperties.memoryHeaps[primaryHeap].size >> 20),
      static_cast<unsigned long long>(budget.heapBudget[primaryHeap] >> 20),
      static_cast<unsigned long long>(budget.heapUsage[primaryHeap] >> 20));
  }

  float qPrio = 1.0f;
  VkDeviceQueueCreateInfo qci{2, nullptr, 0, 0, 1, &qPrio};
  const char* devExts[] = {"VK_EXT_memory_budget", "VK_EXT_memory_priority", "VK_EXT_pageable_device_local_memory"};
  VkDeviceCreateInfo dci{3, nullptr, 0, 1, &qci, 0, nullptr, 3, devExts, nullptr};
  VkDevice device = nullptr;
  res = pCreateDevice(chosen, &dci, nullptr, &device);
  if (res != 0 || !device) {
    printf("FAIL: vkCreateDevice=%d\n", res);
    pDestroyInstance(instance, nullptr);
    return 4;
  }

  auto pAlloc = reinterpret_cast<VkResult(VKAPI_PTR*)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkAllocateMemory"))
  );
  auto pFree = reinterpret_cast<void(VKAPI_PTR*)(VkDevice, VkDeviceMemory, const void*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkFreeMemory"))
  );
  auto pCreateCmdPool = reinterpret_cast<VkResult(VKAPI_PTR*)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkCreateCommandPool"))
  );
  auto pDestroyCmdPool = reinterpret_cast<void(VKAPI_PTR*)(VkDevice, VkCommandPool, const void*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkDestroyCommandPool"))
  );
  auto pCreateDescPool = reinterpret_cast<VkResult(VKAPI_PTR*)(VkDevice, const VkDescriptorPoolCreateInfo*, const void*, VkDescriptorPool*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkCreateDescriptorPool"))
  );
  auto pDestroyDescPool = reinterpret_cast<void(VKAPI_PTR*)(VkDevice, VkDescriptorPool, const void*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkDestroyDescriptorPool"))
  );
  auto pDestroyDev = reinterpret_cast<void(VKAPI_PTR*)(VkDevice, const void*)>(
    reinterpret_cast<void*>(pGetDevProc(device, "vkDestroyDevice"))
  );

  if (!pAlloc || !pFree || !pCreateCmdPool || !pDestroyCmdPool || !pCreateDescPool || !pDestroyDescPool || !pDestroyDev) {
    printf("FAIL: missing Vulkan device proc pointers\n");
    pDestroyInstance(instance, nullptr);
    return 5;
  }

  VkPhysicalDeviceMemoryBudgetPropertiesEXT budgetPost{};
  budgetPost.sType = 1000237000;
  VkPhysicalDeviceMemoryProperties2 mp2Post{};
  mp2Post.sType = 1000059006;
  mp2Post.pNext = &budgetPost;
  pGetMemProps2(chosen, &mp2Post);
  if (primaryHeap != UINT32_MAX) {
    printf("PostCreateDevice Heap[%u]: reportedBudget=%llu MB\n",
      primaryHeap, static_cast<unsigned long long>(budgetPost.heapBudget[primaryHeap] >> 20));
  }

  VkDeviceMemory mem1 = nullptr, mem2 = nullptr, mem3 = nullptr;
  if (localType != UINT32_MAX) {
    VkMemoryPriorityAllocateInfoEXT prio75{1000238001, nullptr, 0.75f};
    VkMemoryAllocateInfo ai1{5, &prio75, 16ull << 20, localType};
    res = pAlloc(device, &ai1, nullptr, &mem1);
    printf("Alloc1 (16MB local prio=0.75): res=%d\n", res);
    if (res != 0) return 6;

    VkMemoryAllocateInfo ai2{5, nullptr, 4ull << 20, localType};
    res = pAlloc(device, &ai2, nullptr, &mem2);
    printf("Alloc2 (4MB local): res=%d\n", res);
    if (res != 0) return 7;
  }
  if (nonLocalType != UINT32_MAX) {
    VkMemoryAllocateInfo ai3{5, nullptr, 4ull << 20, nonLocalType};
    res = pAlloc(device, &ai3, nullptr, &mem3);
    printf("Alloc3 (4MB nonLocal): res=%d\n", res);
    if (res != 0) return 8;
  }

  // Test read-only CommandPool + DescriptorPool counters
  VkCommandPool cmdPools[3]{};
  VkCommandPoolCreateInfo cpci{39, nullptr, 0, 0}; // VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39
  for (int i = 0; i < 3; ++i) {
    res = pCreateCmdPool(device, &cpci, nullptr, &cmdPools[i]);
    if (res != 0 || !cmdPools[i]) {
      printf("FAIL: vkCreateCommandPool[%d]=%d\n", i, res);
      return 9;
    }
  }

  VkDescriptorPool descPools[2]{};
  VkDescriptorPoolSize poolSz{6, 64}; // UNIFORM_BUFFER = 6
  VkDescriptorPoolCreateInfo dpci{33, nullptr, 0, 32, 1, &poolSz}; // VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33
  for (int i = 0; i < 2; ++i) {
    res = pCreateDescPool(device, &dpci, nullptr, &descPools[i]);
    if (res != 0 || !descPools[i]) {
      printf("FAIL: vkCreateDescriptorPool[%d]=%d\n", i, res);
      return 10;
    }
  }

  Sleep(1200);
  printStatsSnapshot("STATS_WHILE_ALLOCATED");

  for (int i = 0; i < 3; ++i) pDestroyCmdPool(device, cmdPools[i], nullptr);
  for (int i = 0; i < 2; ++i) pDestroyDescPool(device, descPools[i], nullptr);
  if (mem1) pFree(device, mem1, nullptr);
  if (mem2) pFree(device, mem2, nullptr);
  if (mem3) pFree(device, mem3, nullptr);

  Sleep(1200);
  printStatsSnapshot("STATS_AFTER_FREE");

  pDestroyDev(device, nullptr);
  pDestroyInstance(instance, nullptr);
  printf("SMOKE_TEST_OK\n");
  return 0;
}

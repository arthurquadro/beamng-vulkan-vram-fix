// BeamNG.drive Vulkan VRAM & WDDM Native Layer (VK_LAYER_BEAMNG_vram_opt v2.1.0)
// Self-contained C++20 Win64 Khronos Vulkan Implicit Layer (zero external SDK or MinGW runtime DLLs).
//
// Active ONLY inside BeamNG.drive.x64.exe (or when BEAMNG_VRAM_LAYER_FORCE_ENABLE=1 for testing).
// For every other Vulkan application on the system, acts as a zero-overhead passthrough.
//
// Design principles (v2.1.0 - 100% Vulkan Host-Synchronization Compliant):
//   - NEVER calls vkDeviceWaitIdle / vkQueueWaitIdle from inside the layer.
//   - NEVER defers/quarantines object destruction or intercepts vkQueueSubmit / vkCreateSwapchainKHR.
//   - NEVER mutates VkMemoryAllocateInfo pNext chains or heapBudget by default (opt-in env vars only).
//
// Capabilities not achievable from BeamNG Lua:
//   1. IDXGIAdapter3::SetVideoMemoryReservation(95%) locked to the exact Vulkan adapter LUID,
//      preventing WDDM VidMm from evicting BeamNG VRAM for background desktop apps.
//   2. Low-priority Win32 background DXGI thread exporting vulkan_vram_layer_stats.txt (~30 us
//      VFS read in Lua), eliminating Engine.Platform.getGPUAdaptersInfo() vkEnumeratePhysicalDevices stalls.
//   3. Zero-mutation read-only Vulkan telemetry (vkLocal/vkRebar/vkNonLocal bytes + lock-free atomic
//      liveCmdPools / liveDescPools / liveAllocs counters) to diagnose driver-internal VRAM growth.
//   4. Opt-in env vars (OFF by default):
//      - BEAMNG_VRAM_BOOST_PRIORITY=0.90 (default 0 = OFF)
//      - BEAMNG_VRAM_BUDGET_CUSHION_MB=128 (default 0 = OFF)
//      - BEAMNG_VRAM_RESERVATION_PCT=95 (default 95, 0 = OFF)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dxgi1_4.h>
#include <atomic>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VKAPI_ATTR
#define VKAPI_CALL __stdcall
#define VKAPI_PTR __stdcall

namespace {

// ---------------------------------------------------------------------------
// Minimal Exact Khronos Vulkan ABI Definitions (Win64)
// ---------------------------------------------------------------------------
using VkFlags = uint32_t;
using VkBool32 = uint32_t;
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

using PFN_vkVoidFunction = void(VKAPI_PTR*)();
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction(VKAPI_PTR*)(VkDevice, const char*);

constexpr VkResult VK_SUCCESS = 0;
constexpr VkResult VK_ERROR_INITIALIZATION_FAILED = -3;

constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 = 1000059001;
constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 = 1000059006;
constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES = 1000071004;
constexpr VkStructureType VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO = 1000072002;
constexpr VkStructureType VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR = 1000073000;
constexpr VkStructureType VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_KHR = 1000073001;
constexpr VkStructureType VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO = 1000127000;
constexpr VkStructureType VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT = 1000178000;
constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT = 1000237000;
constexpr VkStructureType VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT = 1000238001;
constexpr VkStructureType VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO = 47;
constexpr VkStructureType VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO = 48;

constexpr VkFlags VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001u;
constexpr VkFlags VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002u;
constexpr VkFlags VK_MEMORY_HEAP_DEVICE_LOCAL_BIT = 0x00000001u;

struct VkBaseInStructure {
  VkStructureType sType;
  const void* pNext;
};

struct VkBaseOutStructure {
  VkStructureType sType;
  void* pNext;
};

struct VkAllocationCallbacks;
struct VkInstanceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  const void* pApplicationInfo;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
};

struct VkDeviceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkFlags flags;
  uint32_t queueCreateInfoCount;
  const void* pQueueCreateInfos;
  uint32_t enabledLayerCount;
  const char* const* ppEnabledLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* ppEnabledExtensionNames;
  const void* pEnabledFeatures;
};

struct VkMemoryType {
  VkFlags propertyFlags;
  uint32_t heapIndex;
};

struct VkMemoryHeap {
  VkDeviceSize size;
  VkFlags flags;
  uint32_t _pad;
};

struct VkPhysicalDeviceMemoryProperties {
  uint32_t memoryTypeCount;
  VkMemoryType memoryTypes[32];
  uint32_t memoryHeapCount;
  VkMemoryHeap memoryHeaps[16];
};

static_assert(sizeof(VkMemoryType) == 8, "VkMemoryType size mismatch");
static_assert(sizeof(VkMemoryHeap) == 16, "VkMemoryHeap size mismatch");
static_assert(offsetof(VkPhysicalDeviceMemoryProperties, memoryHeapCount) == 0x104, "memoryHeapCount offset mismatch");
static_assert(offsetof(VkPhysicalDeviceMemoryProperties, memoryHeaps) == 0x108, "memoryHeaps offset mismatch");

struct VkPhysicalDeviceMemoryProperties2 {
  VkStructureType sType;
  void* pNext;
  VkPhysicalDeviceMemoryProperties memoryProperties;
};
static_assert(offsetof(VkPhysicalDeviceMemoryProperties2, memoryProperties) == 16, "MemoryProperties2 offset mismatch");

struct VkPhysicalDeviceMemoryBudgetPropertiesEXT {
  VkStructureType sType;
  void* pNext;
  VkDeviceSize heapBudget[16];
  VkDeviceSize heapUsage[16];
};

struct VkPhysicalDevicePropertiesHeader {
  uint32_t apiVersion;
  uint32_t driverVersion;
  uint32_t vendorID;
  uint32_t deviceID;
  uint32_t deviceType;
  char deviceName[256];
  uint8_t pipelineCacheUUID[16];
  alignas(8) uint8_t limitsAndSparse[736];
};

struct VkPhysicalDeviceProperties2 {
  VkStructureType sType;
  void* pNext;
  VkPhysicalDevicePropertiesHeader properties;
};

struct VkPhysicalDeviceIDProperties {
  VkStructureType sType;
  void* pNext;
  uint8_t deviceUUID[16];
  uint8_t driverUUID[16];
  uint8_t deviceLUID[8];
  uint32_t deviceNodeMask;
  VkBool32 deviceLUIDValid;
};

struct VkMemoryAllocateInfo {
  VkStructureType sType;
  const void* pNext;
  VkDeviceSize allocationSize;
  uint32_t memoryTypeIndex;
};

struct VkMemoryDedicatedAllocateInfo {
  VkStructureType sType;
  const void* pNext;
  uint64_t image;
  uint64_t buffer;
};

struct VkMemoryPriorityAllocateInfoEXT {
  VkStructureType sType;
  const void* pNext;
  float priority;
};

struct VkPresentInfoKHR;

enum VkLayerFunction {
  VK_LAYER_LINK_INFO = 0,
  VK_LOADER_DATA_CALLBACK = 1,
  VK_LOADER_LAYER_CREATE_DEVICE_CALLBACK = 2,
  VK_LOADER_FEATURES = 3
};

struct VkLayerInstanceLink {
  VkLayerInstanceLink* pNext;
  PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
  PFN_vkVoidFunction pfnNextGetPhysicalDeviceProcAddr;
};

struct VkLayerInstanceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkLayerFunction function;
  union {
    VkLayerInstanceLink* pLayerInfo;
    PFN_vkVoidFunction pfnSetInstanceLoaderData;
  } u;
};

struct VkLayerDeviceLink {
  VkLayerDeviceLink* pNext;
  PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr;
};

struct VkLayerDeviceCreateInfo {
  VkStructureType sType;
  const void* pNext;
  VkLayerFunction function;
  union {
    VkLayerDeviceLink* pLayerInfo;
    PFN_vkVoidFunction pfnSetDeviceLoaderData;
  } u;
};

enum VkNegotiateLayerStructType {
  LAYER_NEGOTIATE_UNINTIALIZED = 0,
  LAYER_NEGOTIATE_INTERFACE_STRUCT = 1
};

struct VkNegotiateLayerInterface {
  VkNegotiateLayerStructType sType;
  void* pNext;
  uint32_t loaderLayerInterfaceVersion;
  PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr;
  PFN_vkVoidFunction pfnGetPhysicalDeviceProcAddr;
};

using PFN_vkCreateInstance = VkResult(VKAPI_PTR*)(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance*);
using PFN_vkDestroyInstance = void(VKAPI_PTR*)(VkInstance, const VkAllocationCallbacks*);
using PFN_vkCreateDevice = VkResult(VKAPI_PTR*)(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*);
using PFN_vkDestroyDevice = void(VKAPI_PTR*)(VkDevice, const VkAllocationCallbacks*);
using PFN_vkGetPhysicalDeviceMemoryProperties = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
using PFN_vkGetPhysicalDeviceMemoryProperties2 = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2*);
using PFN_vkGetPhysicalDeviceProperties2 = void(VKAPI_PTR*)(VkPhysicalDevice, VkPhysicalDeviceProperties2*);
using PFN_vkAllocateMemory = VkResult(VKAPI_PTR*)(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory*);
using PFN_vkFreeMemory = void(VKAPI_PTR*)(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*);
using PFN_vkCreateCommandPool = VkResult(VKAPI_PTR*)(VkDevice, const void*, const VkAllocationCallbacks*, VkCommandPool*);
using PFN_vkDestroyCommandPool = void(VKAPI_PTR*)(VkDevice, VkCommandPool, const VkAllocationCallbacks*);
using PFN_vkCreateDescriptorPool = VkResult(VKAPI_PTR*)(VkDevice, const void*, const VkAllocationCallbacks*, VkDescriptorPool*);
using PFN_vkDestroyDescriptorPool = void(VKAPI_PTR*)(VkDevice, VkDescriptorPool, const VkAllocationCallbacks*);
using PFN_vkQueuePresentKHR = VkResult(VKAPI_PTR*)(VkQueue, const VkPresentInfoKHR*);
using PFN_vkSetDeviceMemoryPriorityEXT = void(VKAPI_PTR*)(VkDevice, VkDeviceMemory, float);
using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);

// Local COM GUIDs so zero -ldxgi/-ldxguid import is needed
const GUID kIID_IDXGIFactory1 = {0x770aae78u, 0xf26fu, 0x4dbau, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
const GUID kIID_IDXGIAdapter3 = {0x645967a4u, 0x1392u, 0x4310u, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};

constexpr uint64_t kBytesPerMB = 1024ull * 1024ull;
constexpr uint64_t kAlign16MB = 16ull * kBytesPerMB;

// ---------------------------------------------------------------------------
// Global Configuration & Process Filtering
// ---------------------------------------------------------------------------
struct Config {
  bool isTargetProcess = false;
  uint64_t budgetCushionBytes = 0;
  uint32_t reservationPct = 95;
  float boostPriority = 0.0f;
  bool boostPriorityEnabled = false;
  wchar_t statsPath[MAX_PATH] = {};
  wchar_t statsTmpPath[MAX_PATH] = {};
  wchar_t logPath[MAX_PATH] = {};
};

Config g_cfg{};
INIT_ONCE g_cfgOnce = INIT_ONCE_STATIC_INIT;

bool wcsEndsWithI(const wchar_t* s, const wchar_t* suffix) {
  size_t ls = wcslen(s);
  size_t lf = wcslen(suffix);
  if (ls < lf) return false;
  return _wcsicmp(s + (ls - lf), suffix) == 0;
}

uint32_t readEnvUint(const wchar_t* name, uint32_t defVal, uint32_t maxVal) {
  wchar_t buf[64]{};
  DWORD n = GetEnvironmentVariableW(name, buf, 64);
  if (n == 0 || n >= 64) return defVal;
  wchar_t* end = nullptr;
  unsigned long v = wcstoul(buf, &end, 10);
  if (end == buf) return defVal;
  return (v > maxVal) ? maxVal : static_cast<uint32_t>(v);
}

float readEnvFloat(const wchar_t* name, float defVal, float maxVal) {
  wchar_t buf[64]{};
  DWORD n = GetEnvironmentVariableW(name, buf, 64);
  if (n == 0 || n >= 64) return defVal;
  wchar_t* end = nullptr;
  double v = wcstod(buf, &end);
  if (end == buf || v < 0.0) return defVal;
  return (v > maxVal) ? maxVal : static_cast<float>(v);
}

BOOL CALLBACK initConfigOnce(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t killBuf[16]{};
  if (GetEnvironmentVariableW(L"DISABLE_VK_LAYER_BEAMNG_VRAM_OPT", killBuf, 16) > 0 && killBuf[0] == L'1') {
    g_cfg.isTargetProcess = false;
    return TRUE;
  }

  wchar_t exePath[MAX_PATH]{};
  DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
  bool isBeam = (len > 0 && len < MAX_PATH && wcsEndsWithI(exePath, L"\\beamng.drive.x64.exe"));

  wchar_t forceBuf[16]{};
  bool forced = (GetEnvironmentVariableW(L"BEAMNG_VRAM_LAYER_FORCE_ENABLE", forceBuf, 16) > 0 && forceBuf[0] == L'1');

  g_cfg.isTargetProcess = (isBeam || forced);
  if (!g_cfg.isTargetProcess) {
    return TRUE;
  }

  // Safe defaults in v2.1.0: pure DXGI reservation + read-only telemetry; zero Vulkan parameter mutation
  uint32_t cushionMB = readEnvUint(L"BEAMNG_VRAM_BUDGET_CUSHION_MB", 0, 2048);
  g_cfg.budgetCushionBytes = static_cast<uint64_t>(cushionMB) * kBytesPerMB;
  g_cfg.reservationPct = readEnvUint(L"BEAMNG_VRAM_RESERVATION_PCT", 95, 100);
  g_cfg.boostPriority = readEnvFloat(L"BEAMNG_VRAM_BOOST_PRIORITY", 0.0f, 0.99f);
  g_cfg.boostPriorityEnabled = (g_cfg.boostPriority > 0.01f);

  wchar_t envStats[MAX_PATH]{};
  wchar_t envLog[MAX_PATH]{};
  DWORD sLen = GetEnvironmentVariableW(L"BEAMNG_VRAM_LAYER_STATS_PATH", envStats, MAX_PATH);
  DWORD lLen = GetEnvironmentVariableW(L"BEAMNG_VRAM_LAYER_LOG_PATH", envLog, MAX_PATH);

  wchar_t localAppData[MAX_PATH]{};
  DWORD laLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);

  if (sLen > 0 && sLen < MAX_PATH - 8) {
    wcsncpy_s(g_cfg.statsPath, envStats, _TRUNCATE);
  } else if (laLen > 0 && laLen < MAX_PATH - 64) {
    _snwprintf_s(g_cfg.statsPath, _TRUNCATE, L"%ls\\BeamNG\\BeamNG.drive\\current\\vulkan_vram_layer_stats.txt", localAppData);
  }
  if (g_cfg.statsPath[0] != L'\0') {
    _snwprintf_s(g_cfg.statsTmpPath, _TRUNCATE, L"%ls.tmp", g_cfg.statsPath);
  }

  if (lLen > 0 && lLen < MAX_PATH - 4) {
    wcsncpy_s(g_cfg.logPath, envLog, _TRUNCATE);
  } else if (laLen > 0 && laLen < MAX_PATH - 64) {
    _snwprintf_s(g_cfg.logPath, _TRUNCATE, L"%ls\\BeamNG\\BeamNG.drive\\current\\vulkan_vram_layer.log", localAppData);
  }

  return TRUE;
}

inline const Config& getConfig() {
  InitOnceExecuteOnce(&g_cfgOnce, initConfigOnce, nullptr, nullptr);
  return g_cfg;
}

void writeLogLine(const char* line) {
  const Config& cfg = getConfig();
  if (!cfg.isTargetProcess || cfg.logPath[0] == L'\0') return;

  HANDLE h = CreateFileW(cfg.logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;

  DWORD written = 0;
  WriteFile(h, line, static_cast<DWORD>(strlen(line)), &written, nullptr);
  WriteFile(h, "\r\n", 2, &written, nullptr);
  CloseHandle(h);
}

inline void* getDispatchKey(const void* handle) {
  return handle ? *reinterpret_cast<void* const*>(handle) : nullptr;
}

// ---------------------------------------------------------------------------
// Instance Table
// ---------------------------------------------------------------------------
constexpr size_t kMaxInstances = 8;

struct InstanceData {
  void* dispatchKey = nullptr;
  bool active = false;
  PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr = nullptr;
  PFN_vkDestroyInstance pfnDestroyInstance = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties pfnGetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties2 pfnGetPhysicalDeviceMemoryProperties2 = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties2 pfnGetPhysicalDeviceMemoryProperties2KHR = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 pfnGetPhysicalDeviceProperties2 = nullptr;
  PFN_vkGetPhysicalDeviceProperties2 pfnGetPhysicalDeviceProperties2KHR = nullptr;
  uint32_t primaryLocalHeapIndex = UINT32_MAX;
  uint64_t primaryLocalHeapSize = 0;
  std::atomic<uint64_t> lastRealBudget{0};
  std::atomic<uint64_t> lastAdjustedBudget{0};
  std::atomic<uint64_t> budgetAdjustCount{0};
};

SRWLOCK g_instLock = SRWLOCK_INIT;
InstanceData g_instances[kMaxInstances];

InstanceData* allocInstanceSlot(void* key) {
  AcquireSRWLockExclusive(&g_instLock);
  InstanceData* found = nullptr;
  for (size_t i = 0; i < kMaxInstances; ++i) {
    if (!g_instances[i].active) {
      g_instances[i].dispatchKey = key;
      g_instances[i].active = true;
      g_instances[i].pfnNextGetInstanceProcAddr = nullptr;
      g_instances[i].pfnDestroyInstance = nullptr;
      g_instances[i].pfnGetPhysicalDeviceMemoryProperties = nullptr;
      g_instances[i].pfnGetPhysicalDeviceMemoryProperties2 = nullptr;
      g_instances[i].pfnGetPhysicalDeviceMemoryProperties2KHR = nullptr;
      g_instances[i].pfnGetPhysicalDeviceProperties2 = nullptr;
      g_instances[i].pfnGetPhysicalDeviceProperties2KHR = nullptr;
      g_instances[i].primaryLocalHeapIndex = UINT32_MAX;
      g_instances[i].primaryLocalHeapSize = 0;
      g_instances[i].lastRealBudget.store(0, std::memory_order_relaxed);
      g_instances[i].lastAdjustedBudget.store(0, std::memory_order_relaxed);
      g_instances[i].budgetAdjustCount.store(0, std::memory_order_relaxed);
      found = &g_instances[i];
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_instLock);
  return found;
}

InstanceData* findInstance(void* key) {
  AcquireSRWLockShared(&g_instLock);
  InstanceData* found = nullptr;
  for (size_t i = 0; i < kMaxInstances; ++i) {
    if (g_instances[i].active && g_instances[i].dispatchKey == key) {
      found = &g_instances[i];
      break;
    }
  }
  ReleaseSRWLockShared(&g_instLock);
  return found;
}

void freeInstanceSlot(void* key, PFN_vkDestroyInstance* outDestroy) {
  AcquireSRWLockExclusive(&g_instLock);
  for (size_t i = 0; i < kMaxInstances; ++i) {
    if (g_instances[i].active && g_instances[i].dispatchKey == key) {
      if (outDestroy) *outDestroy = g_instances[i].pfnDestroyInstance;
      g_instances[i].active = false;
      g_instances[i].dispatchKey = nullptr;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_instLock);
}

// ---------------------------------------------------------------------------
// Flat Open-Addressed Hash Table for VkDeviceMemory Telemetry (Zero STL)
// ---------------------------------------------------------------------------
enum class MemClass : uint8_t { Local = 0, Rebar = 1, NonLocal = 2 };

struct AllocSlot {
  uint64_t handle; // 0 = empty, 1 = tombstone
  uint64_t size;
  MemClass cls;
  uint8_t _pad[7];
};

struct AllocMap {
  AllocSlot* slots = nullptr;
  size_t capacity = 0;
  size_t count = 0;
  size_t tombstones = 0;

  static inline uint64_t hashU64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccduLL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53uLL;
    x ^= x >> 33;
    return x;
  }

  void init(size_t cap) {
    capacity = cap;
    count = 0;
    tombstones = 0;
    slots = static_cast<AllocSlot*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof(AllocSlot)));
  }

  void destroy() {
    if (slots) {
      HeapFree(GetProcessHeap(), 0, slots);
      slots = nullptr;
    }
    capacity = 0;
    count = 0;
    tombstones = 0;
  }

  void rehash(size_t newCap) {
    AllocSlot* newSlots = static_cast<AllocSlot*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, newCap * sizeof(AllocSlot)));
    if (!newSlots) return;
    size_t mask = newCap - 1;
    for (size_t i = 0; i < capacity; ++i) {
      if (slots[i].handle > 1) {
        size_t idx = static_cast<size_t>(hashU64(slots[i].handle)) & mask;
        while (newSlots[idx].handle != 0) {
          idx = (idx + 1) & mask;
        }
        newSlots[idx] = slots[i];
      }
    }
    HeapFree(GetProcessHeap(), 0, slots);
    slots = newSlots;
    capacity = newCap;
    tombstones = 0;
  }

  void insert(uint64_t handle, uint64_t size, MemClass cls) {
    if (!slots || capacity == 0 || handle <= 1) return;
    if ((count + tombstones + 1) * 10 >= capacity * 7) {
      size_t nextCap = (count * 2 >= capacity) ? (capacity * 2) : capacity;
      rehash(nextCap);
    }
    size_t mask = capacity - 1;
    size_t idx = static_cast<size_t>(hashU64(handle)) & mask;
    size_t firstTomb = SIZE_MAX;
    for (size_t probes = 0; probes < capacity; ++probes) {
      uint64_t h = slots[idx].handle;
      if (h == 0) {
        size_t dst = (firstTomb != SIZE_MAX) ? firstTomb : idx;
        if (firstTomb != SIZE_MAX) --tombstones;
        slots[dst] = {handle, size, cls, {}};
        ++count;
        return;
      }
      if (h == 1) {
        if (firstTomb == SIZE_MAX) firstTomb = idx;
      } else if (h == handle) {
        slots[idx].size = size;
        slots[idx].cls = cls;
        return;
      }
      idx = (idx + 1) & mask;
    }
    if (firstTomb != SIZE_MAX) {
      --tombstones;
      slots[firstTomb] = {handle, size, cls, {}};
      ++count;
    }
  }

  bool remove(uint64_t handle, uint64_t* outSize, MemClass* outCls) {
    if (!slots || capacity == 0 || handle <= 1) return false;
    size_t mask = capacity - 1;
    size_t idx = static_cast<size_t>(hashU64(handle)) & mask;
    for (size_t probes = 0; probes < capacity; ++probes) {
      uint64_t h = slots[idx].handle;
      if (h == 0) return false;
      if (h == handle) {
        if (outSize) *outSize = slots[idx].size;
        if (outCls) *outCls = slots[idx].cls;
        slots[idx].handle = 1; // tombstone
        --count;
        ++tombstones;
        return true;
      }
      idx = (idx + 1) & mask;
    }
    return false;
  }
};

// ---------------------------------------------------------------------------
// Device Table & DXGI Worker State
// ---------------------------------------------------------------------------
constexpr size_t kMaxDevices = 8;

struct DeviceData {
  void* dispatchKey = nullptr;
  VkDevice deviceHandle = nullptr;
  bool active = false;
  InstanceData* instance = nullptr;
  VkPhysicalDevice physicalDevice = nullptr;
  PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr = nullptr;
  PFN_vkDestroyDevice pfnDestroyDevice = nullptr;
  PFN_vkAllocateMemory pfnAllocateMemory = nullptr;
  PFN_vkFreeMemory pfnFreeMemory = nullptr;
  PFN_vkCreateCommandPool pfnCreateCommandPool = nullptr;
  PFN_vkDestroyCommandPool pfnDestroyCommandPool = nullptr;
  PFN_vkCreateDescriptorPool pfnCreateDescriptorPool = nullptr;
  PFN_vkDestroyDescriptorPool pfnDestroyDescriptorPool = nullptr;
  PFN_vkQueuePresentKHR pfnQueuePresentKHR = nullptr;
  PFN_vkSetDeviceMemoryPriorityEXT pfnSetDeviceMemoryPriorityEXT = nullptr;

  MemClass typeClasses[32]{};
  uint32_t memoryTypeCount = 0;
  uint32_t primaryLocalHeapIndex = UINT32_MAX;
  uint64_t primaryLocalHeapSize = 0;
  char deviceName[256]{};
  uint32_t vendorID = 0;
  uint32_t deviceID = 0;
  uint8_t deviceLUID[8]{};
  bool deviceLUIDValid = false;

  SRWLOCK allocLock = SRWLOCK_INIT;
  AllocMap allocMap{};

  std::atomic<uint64_t> vkLocalBytes{0};
  std::atomic<uint64_t> vkRebarBytes{0};
  std::atomic<uint64_t> vkNonLocalBytes{0};
  std::atomic<uint64_t> peakVkLocalBytes{0};
  std::atomic<uint64_t> peakVkNonLocalBytes{0};
  std::atomic<uint64_t> allocCount{0};
  std::atomic<uint64_t> liveAllocs{0};
  std::atomic<uint64_t> liveCmdPools{0};
  std::atomic<uint64_t> peakCmdPools{0};
  std::atomic<uint64_t> liveDescPools{0};
  std::atomic<uint64_t> peakDescPools{0};
  std::atomic<uint64_t> prioBoostCount{0};
  std::atomic<uint64_t> presentCount{0};

  HMODULE dxgiMod = nullptr;
  IDXGIFactory1* dxgiFactory = nullptr;
  IDXGIAdapter3* dxgiAdapter3 = nullptr;
  uint64_t lastReservationBytes = 0;
  bool reservationActive = false;

  std::atomic<uint64_t> dxgiLocalUsed{0};
  std::atomic<uint64_t> dxgiLocalBudget{0};
  std::atomic<uint64_t> dxgiLocalRes{0};
  std::atomic<uint64_t> dxgiNonLocalUsed{0};
  std::atomic<uint64_t> dxgiNonLocalBudget{0};
  std::atomic<uint64_t> seq{0};

  HANDLE stopEvent = nullptr;
  HANDLE workerThread = nullptr;
};

SRWLOCK g_devLock = SRWLOCK_INIT;
DeviceData g_devices[kMaxDevices];

DeviceData* allocDeviceSlot(void* key, VkDevice deviceHandle) {
  AcquireSRWLockExclusive(&g_devLock);
  DeviceData* found = nullptr;
  for (size_t i = 0; i < kMaxDevices; ++i) {
    if (!g_devices[i].active) {
      DeviceData* d = &g_devices[i];
      d->dispatchKey = key;
      d->deviceHandle = deviceHandle;
      d->active = true;
      d->instance = nullptr;
      d->physicalDevice = nullptr;
      d->pfnNextGetDeviceProcAddr = nullptr;
      d->pfnDestroyDevice = nullptr;
      d->pfnAllocateMemory = nullptr;
      d->pfnFreeMemory = nullptr;
      d->pfnCreateCommandPool = nullptr;
      d->pfnDestroyCommandPool = nullptr;
      d->pfnCreateDescriptorPool = nullptr;
      d->pfnDestroyDescriptorPool = nullptr;
      d->pfnQueuePresentKHR = nullptr;
      d->pfnSetDeviceMemoryPriorityEXT = nullptr;
      d->memoryTypeCount = 0;
      d->primaryLocalHeapIndex = UINT32_MAX;
      d->primaryLocalHeapSize = 0;
      d->deviceName[0] = '\0';
      d->vendorID = 0;
      d->deviceID = 0;
      memset(d->deviceLUID, 0, sizeof(d->deviceLUID));
      d->deviceLUIDValid = false;
      d->allocLock = SRWLOCK_INIT;
      d->allocMap.destroy();
      d->vkLocalBytes.store(0, std::memory_order_relaxed);
      d->vkRebarBytes.store(0, std::memory_order_relaxed);
      d->vkNonLocalBytes.store(0, std::memory_order_relaxed);
      d->peakVkLocalBytes.store(0, std::memory_order_relaxed);
      d->peakVkNonLocalBytes.store(0, std::memory_order_relaxed);
      d->allocCount.store(0, std::memory_order_relaxed);
      d->liveAllocs.store(0, std::memory_order_relaxed);
      d->liveCmdPools.store(0, std::memory_order_relaxed);
      d->peakCmdPools.store(0, std::memory_order_relaxed);
      d->liveDescPools.store(0, std::memory_order_relaxed);
      d->peakDescPools.store(0, std::memory_order_relaxed);
      d->prioBoostCount.store(0, std::memory_order_relaxed);
      d->presentCount.store(0, std::memory_order_relaxed);
      d->dxgiMod = nullptr;
      d->dxgiFactory = nullptr;
      d->dxgiAdapter3 = nullptr;
      d->lastReservationBytes = 0;
      d->reservationActive = false;
      d->dxgiLocalUsed.store(0, std::memory_order_relaxed);
      d->dxgiLocalBudget.store(0, std::memory_order_relaxed);
      d->dxgiLocalRes.store(0, std::memory_order_relaxed);
      d->dxgiNonLocalUsed.store(0, std::memory_order_relaxed);
      d->dxgiNonLocalBudget.store(0, std::memory_order_relaxed);
      d->seq.store(0, std::memory_order_relaxed);
      d->stopEvent = nullptr;
      d->workerThread = nullptr;
      found = d;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_devLock);
  return found;
}

inline DeviceData* findDevice(void* key) {
  AcquireSRWLockShared(&g_devLock);
  DeviceData* found = nullptr;
  for (size_t i = 0; i < kMaxDevices; ++i) {
    if (g_devices[i].active && g_devices[i].dispatchKey == key) {
      found = &g_devices[i];
      break;
    }
  }
  ReleaseSRWLockShared(&g_devLock);
  return found;
}

inline void updatePeak(std::atomic<uint64_t>& peak, uint64_t val) {
  uint64_t cur = peak.load(std::memory_order_relaxed);
  while (val > cur && !peak.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

inline void subSat(std::atomic<uint64_t>& counter, uint64_t delta) {
  uint64_t cur = counter.load(std::memory_order_relaxed);
  while (cur > 0) {
    uint64_t next = (cur > delta) ? (cur - delta) : 0;
    if (counter.compare_exchange_weak(cur, next, std::memory_order_relaxed)) break;
  }
}

void writeStatsFile(DeviceData* dev) {
  const Config& cfg = getConfig();
  if (cfg.statsPath[0] == L'\0') return;

  uint64_t nextSeq = dev->seq.fetch_add(1, std::memory_order_relaxed) + 1;
  uint64_t realBudget = dev->instance ? dev->instance->lastRealBudget.load(std::memory_order_relaxed) : 0;
  uint64_t adjBudget = dev->instance ? dev->instance->lastAdjustedBudget.load(std::memory_order_relaxed) : 0;
  uint64_t budgetAdjCount = dev->instance ? dev->instance->budgetAdjustCount.load(std::memory_order_relaxed) : 0;

  char buf[768];
  int len = _snprintf_s(
    buf,
    _TRUNCATE,
    "seq=%llu dxgiLocalUsed=%llu dxgiLocalBudget=%llu dxgiLocalRes=%llu "
    "dxgiNonLocalUsed=%llu dxgiNonLocalBudget=%llu "
    "vkLocal=%llu vkRebar=%llu vkNonLocal=%llu "
    "vkRealBudget=%llu vkAdjBudget=%llu "
    "prioBoosts=%llu budgetAdj=%llu presents=%llu "
    "liveCmdPools=%llu liveDescPools=%llu liveAllocs=%llu\n",
    static_cast<unsigned long long>(nextSeq),
    static_cast<unsigned long long>(dev->dxgiLocalUsed.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->dxgiLocalBudget.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->dxgiLocalRes.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->dxgiNonLocalUsed.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->dxgiNonLocalBudget.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->vkLocalBytes.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->vkRebarBytes.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->vkNonLocalBytes.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(realBudget),
    static_cast<unsigned long long>(adjBudget),
    static_cast<unsigned long long>(dev->prioBoostCount.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(budgetAdjCount),
    static_cast<unsigned long long>(dev->presentCount.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->liveCmdPools.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->liveDescPools.load(std::memory_order_relaxed)),
    static_cast<unsigned long long>(dev->liveAllocs.load(std::memory_order_relaxed))
  );
  if (len <= 0) return;

  HANDLE h = CreateFileW(
    cfg.statsTmpPath[0] ? cfg.statsTmpPath : cfg.statsPath,
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    CREATE_ALWAYS,
    FILE_ATTRIBUTE_NORMAL,
    nullptr
  );
  if (h != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(h, buf, static_cast<DWORD>(len), &written, nullptr);
    CloseHandle(h);
    if (cfg.statsTmpPath[0]) {
      MoveFileExW(cfg.statsTmpPath, cfg.statsPath, MOVEFILE_REPLACE_EXISTING);
    }
  }
}

void updateDxgiAndReservation(DeviceData* dev, bool forceReserve) {
  if (!dev->dxgiAdapter3) return;

  DXGI_QUERY_VIDEO_MEMORY_INFO localInfo{};
  DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalInfo{};
  if (SUCCEEDED(dev->dxgiAdapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localInfo))) {
    dev->dxgiLocalUsed.store(localInfo.CurrentUsage, std::memory_order_relaxed);
    dev->dxgiLocalBudget.store(localInfo.Budget, std::memory_order_relaxed);
    dev->dxgiLocalRes.store(localInfo.CurrentReservation, std::memory_order_relaxed);

    const Config& cfg = getConfig();
    if (cfg.reservationPct > 0 && localInfo.AvailableForReservation >= 128ull * kBytesPerMB) {
      uint64_t target = (localInfo.AvailableForReservation * cfg.reservationPct) / 100ull;
      target &= ~(kAlign16MB - 1ull);
      uint64_t diff = (target > dev->lastReservationBytes)
        ? (target - dev->lastReservationBytes)
        : (dev->lastReservationBytes - target);

      if (target > 0 && (forceReserve || !dev->reservationActive || diff >= 128ull * kBytesPerMB)) {
        HRESULT hr = dev->dxgiAdapter3->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, target);
        if (FAILED(hr)) {
          uint64_t fallback = (localInfo.AvailableForReservation * 85ull) / 100ull;
          fallback &= ~(kAlign16MB - 1ull);
          if (fallback > 0) {
            hr = dev->dxgiAdapter3->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, fallback);
            if (SUCCEEDED(hr)) target = fallback;
          }
        }
        if (SUCCEEDED(hr)) {
          dev->lastReservationBytes = target;
          dev->reservationActive = true;
          dev->dxgiAdapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localInfo);
          dev->dxgiLocalRes.store(localInfo.CurrentReservation, std::memory_order_relaxed);
        }
      }
    }
  }

  if (SUCCEEDED(dev->dxgiAdapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalInfo))) {
    dev->dxgiNonLocalUsed.store(nonLocalInfo.CurrentUsage, std::memory_order_relaxed);
    dev->dxgiNonLocalBudget.store(nonLocalInfo.Budget, std::memory_order_relaxed);
  }
}

DWORD WINAPI dxgiWorkerProc(LPVOID param) {
  DeviceData* dev = static_cast<DeviceData*>(param);
  while (WaitForSingleObject(dev->stopEvent, 1000) == WAIT_TIMEOUT) {
    updateDxgiAndReservation(dev, false);
    writeStatsFile(dev);
  }
  return 0;
}

void initDxgiForDevice(DeviceData* dev) {
  dev->dxgiMod = LoadLibraryW(L"dxgi.dll");
  if (!dev->dxgiMod) {
    writeLogLine("DXGI init warning: failed to load dxgi.dll");
    return;
  }

  auto pCreateFactory = reinterpret_cast<PFN_CreateDXGIFactory1>(
    reinterpret_cast<void*>(GetProcAddress(dev->dxgiMod, "CreateDXGIFactory1"))
  );
  if (!pCreateFactory) {
    writeLogLine("DXGI init warning: CreateDXGIFactory1 not found");
    return;
  }

  if (FAILED(pCreateFactory(kIID_IDXGIFactory1, reinterpret_cast<void**>(&dev->dxgiFactory))) || !dev->dxgiFactory) {
    writeLogLine("DXGI init warning: CreateDXGIFactory1 failed");
    return;
  }

  IDXGIAdapter1* fallbackAdapter = nullptr;
  IDXGIAdapter1* matchedAdapter = nullptr;

  for (UINT i = 0;; ++i) {
    IDXGIAdapter1* adp = nullptr;
    if (dev->dxgiFactory->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND || !adp) break;

    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adp->GetDesc1(&desc))) {
      if (dev->deviceLUIDValid && memcmp(&desc.AdapterLuid, dev->deviceLUID, sizeof(LUID)) == 0) {
        matchedAdapter = adp;
        break;
      }
      if (!fallbackAdapter && dev->vendorID != 0 && desc.VendorId == dev->vendorID && desc.DeviceId == dev->deviceID) {
        fallbackAdapter = adp;
        continue;
      }
    }
    adp->Release();
  }

  if (!matchedAdapter) {
    matchedAdapter = fallbackAdapter;
    fallbackAdapter = nullptr;
  } else if (fallbackAdapter) {
    fallbackAdapter->Release();
  }

  if (matchedAdapter) {
    matchedAdapter->QueryInterface(kIID_IDXGIAdapter3, reinterpret_cast<void**>(&dev->dxgiAdapter3));
    matchedAdapter->Release();
  }

  if (!dev->dxgiAdapter3) {
    writeLogLine("DXGI init warning: IDXGIAdapter3 not matched for physical device LUID");
    return;
  }

  updateDxgiAndReservation(dev, true);
  writeStatsFile(dev);

  dev->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (dev->stopEvent) {
    dev->workerThread = CreateThread(nullptr, 0, dxgiWorkerProc, dev, 0, nullptr);
    if (dev->workerThread) {
      SetThreadPriority(dev->workerThread, THREAD_PRIORITY_BELOW_NORMAL);
    }
  }
}

void shutdownDxgiForDevice(DeviceData* dev) {
  if (dev->stopEvent) {
    SetEvent(dev->stopEvent);
  }
  if (dev->workerThread) {
    WaitForSingleObject(dev->workerThread, 3000);
    CloseHandle(dev->workerThread);
    dev->workerThread = nullptr;
  }
  if (dev->stopEvent) {
    CloseHandle(dev->stopEvent);
    dev->stopEvent = nullptr;
  }

  if (dev->dxgiAdapter3) {
    dev->dxgiAdapter3->SetVideoMemoryReservation(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, 0);
    dev->dxgiAdapter3->Release();
    dev->dxgiAdapter3 = nullptr;
  }
  if (dev->dxgiFactory) {
    dev->dxgiFactory->Release();
    dev->dxgiFactory = nullptr;
  }
  if (dev->dxgiMod) {
    FreeLibrary(dev->dxgiMod);
    dev->dxgiMod = nullptr;
  }
}

// ---------------------------------------------------------------------------
// Hooked Vulkan Entrypoints (100% Host-Sync-Safe, Zero Unrequested Mutation)
// ---------------------------------------------------------------------------
VkResult VKAPI_CALL hooked_vkCreateInstance(
  const VkInstanceCreateInfo* pCreateInfo,
  const VkAllocationCallbacks* pAllocator,
  VkInstance* pInstance
) {
  auto* chain = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
    chain = reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(chain->pNext));
  }
  if (!chain || !chain->u.pLayerInfo) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  PFN_vkGetInstanceProcAddr nextGipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

  auto nextCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(nextGipa(nullptr, "vkCreateInstance"));
  if (!nextCreateInstance) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  VkResult res = nextCreateInstance(pCreateInfo, pAllocator, pInstance);
  if (res != VK_SUCCESS || !pInstance || !*pInstance) {
    return res;
  }

  InstanceData* inst = allocInstanceSlot(getDispatchKey(*pInstance));
  if (!inst) {
    return res;
  }
  inst->pfnNextGetInstanceProcAddr = nextGipa;
  inst->pfnDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(nextGipa(*pInstance, "vkDestroyInstance"));

  if (getConfig().isTargetProcess) {
    inst->pfnGetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(nextGipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties"));
    inst->pfnGetPhysicalDeviceMemoryProperties2 =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties2"));
    inst->pfnGetPhysicalDeviceMemoryProperties2KHR =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties2KHR"));
    inst->pfnGetPhysicalDeviceProperties2 =
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceProperties2"));
    inst->pfnGetPhysicalDeviceProperties2KHR =
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(nextGipa(*pInstance, "vkGetPhysicalDeviceProperties2KHR"));
  }

  return res;
}

void VKAPI_CALL hooked_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
  PFN_vkDestroyInstance nextDestroy = nullptr;
  freeInstanceSlot(getDispatchKey(instance), &nextDestroy);
  if (nextDestroy) {
    nextDestroy(instance, pAllocator);
  }
}

void observeOrAdjustBudget(InstanceData* inst, VkPhysicalDeviceMemoryProperties2* pMemProps) {
  if (!inst || !pMemProps) return;
  const Config& cfg = getConfig();
  if (!cfg.isTargetProcess) return;

  uint32_t targetHeap = inst->primaryLocalHeapIndex;
  if (targetHeap == UINT32_MAX || targetHeap >= pMemProps->memoryProperties.memoryHeapCount) {
    uint64_t bestSize = 0;
    for (uint32_t h = 0; h < pMemProps->memoryProperties.memoryHeapCount && h < 16; ++h) {
      const VkMemoryHeap& heap = pMemProps->memoryProperties.memoryHeaps[h];
      if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && heap.size >= (2048ull * kBytesPerMB) && heap.size > bestSize) {
        bestSize = heap.size;
        targetHeap = h;
      }
    }
    if (targetHeap != UINT32_MAX) {
      inst->primaryLocalHeapIndex = targetHeap;
      inst->primaryLocalHeapSize = bestSize;
    }
  }
  if (targetHeap == UINT32_MAX || targetHeap >= pMemProps->memoryProperties.memoryHeapCount) return;

  auto* cur = reinterpret_cast<VkBaseOutStructure*>(pMemProps->pNext);
  while (cur) {
    if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) {
      auto* budgetProps = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(cur);
      uint64_t realBudget = budgetProps->heapBudget[targetHeap];
      uint64_t heapSize = pMemProps->memoryProperties.memoryHeaps[targetHeap].size;
      uint64_t safeFloor = (heapSize * 3ull) / 4ull;

      inst->lastRealBudget.store(realBudget, std::memory_order_relaxed);
      if (cfg.budgetCushionBytes > 0 && realBudget > safeFloor) {
        uint64_t subtracted = (realBudget > cfg.budgetCushionBytes) ? (realBudget - cfg.budgetCushionBytes) : safeFloor;
        uint64_t adjusted = (subtracted < safeFloor) ? safeFloor : subtracted;
        budgetProps->heapBudget[targetHeap] = adjusted;
        inst->lastAdjustedBudget.store(adjusted, std::memory_order_relaxed);
        inst->budgetAdjustCount.fetch_add(1, std::memory_order_relaxed);
      } else {
        inst->lastAdjustedBudget.store(realBudget, std::memory_order_relaxed);
      }
      break;
    }
    cur = reinterpret_cast<VkBaseOutStructure*>(cur->pNext);
  }
}

void VKAPI_CALL hooked_vkGetPhysicalDeviceMemoryProperties2(
  VkPhysicalDevice physicalDevice,
  VkPhysicalDeviceMemoryProperties2* pMemoryProperties
) {
  InstanceData* inst = findInstance(getDispatchKey(physicalDevice));
  if (!inst) return;
  auto nextFn = inst->pfnGetPhysicalDeviceMemoryProperties2
    ? inst->pfnGetPhysicalDeviceMemoryProperties2
    : inst->pfnGetPhysicalDeviceMemoryProperties2KHR;
  if (!nextFn) return;
  nextFn(physicalDevice, pMemoryProperties);
  observeOrAdjustBudget(inst, pMemoryProperties);
}

void VKAPI_CALL hooked_vkGetPhysicalDeviceMemoryProperties2KHR(
  VkPhysicalDevice physicalDevice,
  VkPhysicalDeviceMemoryProperties2* pMemoryProperties
) {
  InstanceData* inst = findInstance(getDispatchKey(physicalDevice));
  if (!inst) return;
  auto nextFn = inst->pfnGetPhysicalDeviceMemoryProperties2KHR
    ? inst->pfnGetPhysicalDeviceMemoryProperties2KHR
    : inst->pfnGetPhysicalDeviceMemoryProperties2;
  if (!nextFn) return;
  nextFn(physicalDevice, pMemoryProperties);
  observeOrAdjustBudget(inst, pMemoryProperties);
}

VkResult VKAPI_CALL hooked_vkCreateDevice(
  VkPhysicalDevice physicalDevice,
  const VkDeviceCreateInfo* pCreateInfo,
  const VkAllocationCallbacks* pAllocator,
  VkDevice* pDevice
) {
  auto* chain = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(pCreateInfo->pNext));
  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO)) {
    chain = reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(chain->pNext));
  }
  if (!chain || !chain->u.pLayerInfo) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  PFN_vkGetInstanceProcAddr nextGipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr nextGdpa = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

  auto nextCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(nextGipa(nullptr, "vkCreateDevice"));
  if (!nextCreateDevice) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }

  VkResult res = nextCreateDevice(physicalDevice, pCreateInfo, pAllocator, pDevice);
  if (res != VK_SUCCESS || !pDevice || !*pDevice) {
    return res;
  }

  DeviceData* dev = allocDeviceSlot(getDispatchKey(*pDevice), *pDevice);
  if (!dev) {
    return res;
  }

  InstanceData* inst = findInstance(getDispatchKey(physicalDevice));
  dev->instance = inst;
  dev->physicalDevice = physicalDevice;
  dev->pfnNextGetDeviceProcAddr = nextGdpa;
  dev->pfnDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(nextGdpa(*pDevice, "vkDestroyDevice"));

  if (!getConfig().isTargetProcess) {
    return res;
  }

  dev->allocMap.init(16384);

  dev->pfnAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(nextGdpa(*pDevice, "vkAllocateMemory"));
  dev->pfnFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(nextGdpa(*pDevice, "vkFreeMemory"));
  dev->pfnCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(nextGdpa(*pDevice, "vkCreateCommandPool"));
  dev->pfnDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(nextGdpa(*pDevice, "vkDestroyCommandPool"));
  dev->pfnCreateDescriptorPool = reinterpret_cast<PFN_vkCreateDescriptorPool>(nextGdpa(*pDevice, "vkCreateDescriptorPool"));
  dev->pfnDestroyDescriptorPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(nextGdpa(*pDevice, "vkDestroyDescriptorPool"));
  dev->pfnQueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(nextGdpa(*pDevice, "vkQueuePresentKHR"));
  dev->pfnSetDeviceMemoryPriorityEXT = reinterpret_cast<PFN_vkSetDeviceMemoryPriorityEXT>(nextGdpa(*pDevice, "vkSetDeviceMemoryPriorityEXT"));

  if (inst && inst->pfnGetPhysicalDeviceMemoryProperties) {
    VkPhysicalDeviceMemoryProperties mp{};
    inst->pfnGetPhysicalDeviceMemoryProperties(physicalDevice, &mp);
    dev->memoryTypeCount = (mp.memoryTypeCount <= 32) ? mp.memoryTypeCount : 32;
    for (uint32_t t = 0; t < dev->memoryTypeCount; ++t) {
      VkFlags f = mp.memoryTypes[t].propertyFlags;
      if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        dev->typeClasses[t] = MemClass::Local;
      } else if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        dev->typeClasses[t] = MemClass::Rebar;
      } else {
        dev->typeClasses[t] = MemClass::NonLocal;
      }
    }

    uint64_t bestSize = 0;
    for (uint32_t h = 0; h < mp.memoryHeapCount && h < 16; ++h) {
      if ((mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
        && mp.memoryHeaps[h].size >= (2048ull * kBytesPerMB)
        && mp.memoryHeaps[h].size > bestSize) {
        bestSize = mp.memoryHeaps[h].size;
        dev->primaryLocalHeapIndex = h;
        dev->primaryLocalHeapSize = bestSize;
      }
    }
    if (dev->primaryLocalHeapIndex != UINT32_MAX) {
      inst->primaryLocalHeapIndex = dev->primaryLocalHeapIndex;
      inst->primaryLocalHeapSize = dev->primaryLocalHeapSize;
    }
  }

  auto pGetProps2 = (inst && inst->pfnGetPhysicalDeviceProperties2)
    ? inst->pfnGetPhysicalDeviceProperties2
    : (inst ? inst->pfnGetPhysicalDeviceProperties2KHR : nullptr);
  if (pGetProps2) {
    VkPhysicalDeviceIDProperties idProps{};
    idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &idProps;
    pGetProps2(physicalDevice, &props2);

    dev->vendorID = props2.properties.vendorID;
    dev->deviceID = props2.properties.deviceID;
    memcpy(dev->deviceName, props2.properties.deviceName, sizeof(dev->deviceName));
    dev->deviceName[255] = '\0';
    if (idProps.deviceLUIDValid) {
      memcpy(dev->deviceLUID, idProps.deviceLUID, sizeof(dev->deviceLUID));
      dev->deviceLUIDValid = true;
    }
  }

  initDxgiForDevice(dev);

  char logBuf[512];
  _snprintf_s(
    logBuf,
    _TRUNCATE,
    "Init VK_LAYER_BEAMNG_vram_opt v2.1.0: gpu='%s' (0x%04x:0x%04x) heapIdx=%u heapMB=%llu dxgiResMB=%llu cushionMB=%llu boostPrio=%.2f (safe-readonly-mode)",
    dev->deviceName[0] ? dev->deviceName : "unknown",
    dev->vendorID,
    dev->deviceID,
    dev->primaryLocalHeapIndex,
    static_cast<unsigned long long>(dev->primaryLocalHeapSize / kBytesPerMB),
    static_cast<unsigned long long>(dev->dxgiLocalRes.load(std::memory_order_relaxed) / kBytesPerMB),
    static_cast<unsigned long long>(getConfig().budgetCushionBytes / kBytesPerMB),
    getConfig().boostPriority
  );
  writeLogLine(logBuf);

  return res;
}

void VKAPI_CALL hooked_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
  void* key = getDispatchKey(device);
  DeviceData* dev = nullptr;
  AcquireSRWLockExclusive(&g_devLock);
  for (size_t i = 0; i < kMaxDevices; ++i) {
    if (g_devices[i].active && g_devices[i].dispatchKey == key) {
      dev = &g_devices[i];
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_devLock);

  PFN_vkDestroyDevice nextDestroy = dev ? dev->pfnDestroyDevice : nullptr;
  if (dev) {
    if (getConfig().isTargetProcess) {
      shutdownDxgiForDevice(dev);

      char logBuf[640];
      _snprintf_s(
        logBuf,
        _TRUNCATE,
        "Destroy VK_LAYER_BEAMNG_vram_opt v2.1.0: finalMB(local=%llu,rebar=%llu,nonLocal=%llu) peakMB(local=%llu,nonLocal=%llu) dxgiMB(budget=%llu,nonLocal=%llu) allocs=%llu liveAllocs=%llu peakPools(cmd=%llu,desc=%llu) prioBoosts=%llu budgetAdj=%llu presents=%llu",
        static_cast<unsigned long long>(dev->vkLocalBytes.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->vkRebarBytes.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->vkNonLocalBytes.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->peakVkLocalBytes.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->peakVkNonLocalBytes.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->dxgiLocalBudget.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->dxgiNonLocalUsed.load(std::memory_order_relaxed) / kBytesPerMB),
        static_cast<unsigned long long>(dev->allocCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dev->liveAllocs.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dev->peakCmdPools.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dev->peakDescPools.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dev->prioBoostCount.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dev->instance ? dev->instance->budgetAdjustCount.load(std::memory_order_relaxed) : 0ull),
        static_cast<unsigned long long>(dev->presentCount.load(std::memory_order_relaxed))
      );
      writeLogLine(logBuf);

      AcquireSRWLockExclusive(&dev->allocLock);
      dev->allocMap.destroy();
      ReleaseSRWLockExclusive(&dev->allocLock);
    }
    AcquireSRWLockExclusive(&g_devLock);
    dev->active = false;
    dev->dispatchKey = nullptr;
    dev->deviceHandle = nullptr;
    ReleaseSRWLockExclusive(&g_devLock);
  }

  if (nextDestroy) {
    nextDestroy(device, pAllocator);
  }
}

VkResult VKAPI_CALL hooked_vkAllocateMemory(
  VkDevice device,
  const VkMemoryAllocateInfo* pAllocateInfo,
  const VkAllocationCallbacks* pAllocator,
  VkDeviceMemory* pMemory
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnAllocateMemory) return VK_ERROR_INITIALIZATION_FAILED;
  if (!pAllocateInfo || !pMemory) return dev->pfnAllocateMemory(device, pAllocateInfo, pAllocator, pMemory);

  const MemClass cls = (pAllocateInfo->memoryTypeIndex < dev->memoryTypeCount)
    ? dev->typeClasses[pAllocateInfo->memoryTypeIndex]
    : MemClass::NonLocal;

  const Config& cfg = getConfig();
  const VkMemoryAllocateInfo* infoToPass = pAllocateInfo;
  VkMemoryAllocateInfo clonedInfo{};
  VkMemoryDedicatedAllocateInfo clonedDed{};
  VkMemoryPriorityAllocateInfoEXT clonedPrio{};
  bool prioBoostedInChain = false;
  bool needPostSetPrio = false;

  // Opt-in priority boost ONLY when explicitly enabled via BEAMNG_VRAM_BOOST_PRIORITY (OFF by default)
  if (cfg.boostPriorityEnabled && cls == MemClass::Local) {
    const auto* node0 = reinterpret_cast<const VkBaseInStructure*>(pAllocateInfo->pNext);
    const VkMemoryPriorityAllocateInfoEXT* foundPrio = nullptr;
    uint32_t prioDepth = 0;
    bool isExternal = false;
    const auto* cursor = node0;
    for (uint32_t depth = 1; cursor && depth <= 16; ++depth) {
      if (!foundPrio && cursor->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) {
        foundPrio = reinterpret_cast<const VkMemoryPriorityAllocateInfoEXT*>(cursor);
        prioDepth = depth;
      }
      if (cursor->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO
        || cursor->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR
        || cursor->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_KHR
        || cursor->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) {
        isExternal = true;
      }
      cursor = reinterpret_cast<const VkBaseInStructure*>(cursor->pNext);
    }

    if (!isExternal && foundPrio && foundPrio->priority >= 0.49f && foundPrio->priority <= 0.86f) {
      if (prioDepth == 1) {
        clonedInfo = *pAllocateInfo;
        clonedPrio = *foundPrio;
        clonedPrio.priority = cfg.boostPriority;
        clonedPrio.pNext = foundPrio->pNext;
        clonedInfo.pNext = &clonedPrio;
        infoToPass = &clonedInfo;
        prioBoostedInChain = true;
      } else if (prioDepth == 2 && node0 && node0->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
        clonedInfo = *pAllocateInfo;
        clonedDed = *reinterpret_cast<const VkMemoryDedicatedAllocateInfo*>(node0);
        clonedPrio = *foundPrio;
        clonedPrio.priority = cfg.boostPriority;
        clonedPrio.pNext = foundPrio->pNext;
        clonedDed.pNext = &clonedPrio;
        clonedInfo.pNext = &clonedDed;
        infoToPass = &clonedInfo;
        prioBoostedInChain = true;
      } else if (dev->pfnSetDeviceMemoryPriorityEXT) {
        needPostSetPrio = true;
      }
    }
  }

  VkResult res = dev->pfnAllocateMemory(device, infoToPass, pAllocator, pMemory);
  if (res != VK_SUCCESS) {
    return res;
  }

  if (needPostSetPrio && dev->pfnSetDeviceMemoryPriorityEXT) {
    dev->pfnSetDeviceMemoryPriorityEXT(device, *pMemory, cfg.boostPriority);
    prioBoostedInChain = true;
  }
  if (prioBoostedInChain) {
    dev->prioBoostCount.fetch_add(1, std::memory_order_relaxed);
  }

  dev->allocCount.fetch_add(1, std::memory_order_relaxed);
  dev->liveAllocs.fetch_add(1, std::memory_order_relaxed);

  const uint64_t sz = pAllocateInfo->allocationSize;
  const uint64_t handle = reinterpret_cast<uint64_t>(*pMemory);
  AcquireSRWLockExclusive(&dev->allocLock);
  dev->allocMap.insert(handle, sz, cls);
  ReleaseSRWLockExclusive(&dev->allocLock);

  if (cls == MemClass::Local) {
    uint64_t now = dev->vkLocalBytes.fetch_add(sz, std::memory_order_relaxed) + sz;
    updatePeak(dev->peakVkLocalBytes, now);
  } else if (cls == MemClass::Rebar) {
    dev->vkRebarBytes.fetch_add(sz, std::memory_order_relaxed);
  } else {
    uint64_t now = dev->vkNonLocalBytes.fetch_add(sz, std::memory_order_relaxed) + sz;
    updatePeak(dev->peakVkNonLocalBytes, now);
  }

  return res;
}

void VKAPI_CALL hooked_vkFreeMemory(
  VkDevice device,
  VkDeviceMemory memory,
  const VkAllocationCallbacks* pAllocator
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnFreeMemory) return;

  if (memory) {
    uint64_t sz = 0;
    MemClass cls = MemClass::NonLocal;
    bool found = false;
    AcquireSRWLockExclusive(&dev->allocLock);
    found = dev->allocMap.remove(reinterpret_cast<uint64_t>(memory), &sz, &cls);
    ReleaseSRWLockExclusive(&dev->allocLock);

    if (found) {
      subSat(dev->liveAllocs, 1);
      if (cls == MemClass::Local) {
        subSat(dev->vkLocalBytes, sz);
      } else if (cls == MemClass::Rebar) {
        subSat(dev->vkRebarBytes, sz);
      } else {
        subSat(dev->vkNonLocalBytes, sz);
      }
    }
  }

  dev->pfnFreeMemory(device, memory, pAllocator);
}

VkResult VKAPI_CALL hooked_vkCreateCommandPool(
  VkDevice device,
  const void* pCreateInfo,
  const VkAllocationCallbacks* pAllocator,
  VkCommandPool* pCommandPool
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnCreateCommandPool) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult res = dev->pfnCreateCommandPool(device, pCreateInfo, pAllocator, pCommandPool);
  if (res == VK_SUCCESS && pCommandPool && *pCommandPool != 0) {
    uint64_t now = dev->liveCmdPools.fetch_add(1, std::memory_order_relaxed) + 1;
    updatePeak(dev->peakCmdPools, now);
  }
  return res;
}

void VKAPI_CALL hooked_vkDestroyCommandPool(
  VkDevice device,
  VkCommandPool commandPool,
  const VkAllocationCallbacks* pAllocator
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnDestroyCommandPool) return;
  if (commandPool != 0) {
    subSat(dev->liveCmdPools, 1);
  }
  dev->pfnDestroyCommandPool(device, commandPool, pAllocator);
}

VkResult VKAPI_CALL hooked_vkCreateDescriptorPool(
  VkDevice device,
  const void* pCreateInfo,
  const VkAllocationCallbacks* pAllocator,
  VkDescriptorPool* pDescriptorPool
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnCreateDescriptorPool) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult res = dev->pfnCreateDescriptorPool(device, pCreateInfo, pAllocator, pDescriptorPool);
  if (res == VK_SUCCESS && pDescriptorPool && *pDescriptorPool != 0) {
    uint64_t now = dev->liveDescPools.fetch_add(1, std::memory_order_relaxed) + 1;
    updatePeak(dev->peakDescPools, now);
  }
  return res;
}

void VKAPI_CALL hooked_vkDestroyDescriptorPool(
  VkDevice device,
  VkDescriptorPool descriptorPool,
  const VkAllocationCallbacks* pAllocator
) {
  DeviceData* dev = findDevice(getDispatchKey(device));
  if (!dev || !dev->pfnDestroyDescriptorPool) return;
  if (descriptorPool != 0) {
    subSat(dev->liveDescPools, 1);
  }
  dev->pfnDestroyDescriptorPool(device, descriptorPool, pAllocator);
}

VkResult VKAPI_CALL hooked_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo) {
  DeviceData* dev = findDevice(getDispatchKey(queue));
  if (!dev || !dev->pfnQueuePresentKHR) return VK_ERROR_INITIALIZATION_FAILED;
  dev->presentCount.fetch_add(1, std::memory_order_relaxed);
  return dev->pfnQueuePresentKHR(queue, pPresentInfo);
}

} // namespace

// ---------------------------------------------------------------------------
// Exported Layer Entrypoints
// ---------------------------------------------------------------------------
extern "C" {

PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
  if (!pName) return nullptr;

  if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
  if (strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyDevice);

  DeviceData* dev = findDevice(getDispatchKey(device));
  if (getConfig().isTargetProcess && dev) {
    if (strcmp(pName, "vkAllocateMemory") == 0 && dev->pfnAllocateMemory) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkAllocateMemory);
    }
    if (strcmp(pName, "vkFreeMemory") == 0 && dev->pfnFreeMemory) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkFreeMemory);
    }
    if (strcmp(pName, "vkCreateCommandPool") == 0 && dev->pfnCreateCommandPool) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateCommandPool);
    }
    if (strcmp(pName, "vkDestroyCommandPool") == 0 && dev->pfnDestroyCommandPool) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyCommandPool);
    }
    if (strcmp(pName, "vkCreateDescriptorPool") == 0 && dev->pfnCreateDescriptorPool) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateDescriptorPool);
    }
    if (strcmp(pName, "vkDestroyDescriptorPool") == 0 && dev->pfnDestroyDescriptorPool) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyDescriptorPool);
    }
    if (strcmp(pName, "vkQueuePresentKHR") == 0 && dev->pfnQueuePresentKHR) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
    }
  }

  if (dev && dev->pfnNextGetDeviceProcAddr) {
    return dev->pfnNextGetDeviceProcAddr(device, pName);
  }
  return nullptr;
}

PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
  if (!pName) return nullptr;

  if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr);
  if (strcmp(pName, "vkCreateInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateInstance);

  if (!instance) {
    return nullptr;
  }

  if (strcmp(pName, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyInstance);
  if (strcmp(pName, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateDevice);
  if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr);
  if (strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyDevice);

  InstanceData* inst = findInstance(getDispatchKey(instance));
  if (getConfig().isTargetProcess) {
    if (strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2") == 0
      && inst && (inst->pfnGetPhysicalDeviceMemoryProperties2 || inst->pfnGetPhysicalDeviceMemoryProperties2KHR)) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkGetPhysicalDeviceMemoryProperties2);
    }
    if (strcmp(pName, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0
      && inst && (inst->pfnGetPhysicalDeviceMemoryProperties2KHR || inst->pfnGetPhysicalDeviceMemoryProperties2)) {
      return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkGetPhysicalDeviceMemoryProperties2KHR);
    }
    if (strcmp(pName, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkAllocateMemory);
    if (strcmp(pName, "vkFreeMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkFreeMemory);
    if (strcmp(pName, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateCommandPool);
    if (strcmp(pName, "vkDestroyCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyCommandPool);
    if (strcmp(pName, "vkCreateDescriptorPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkCreateDescriptorPool);
    if (strcmp(pName, "vkDestroyDescriptorPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkDestroyDescriptorPool);
    if (strcmp(pName, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
  }

  if (inst && inst->pfnNextGetInstanceProcAddr) {
    return inst->pfnNextGetInstanceProcAddr(instance, pName);
  }
  return nullptr;
}

VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
  if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  if (pVersionStruct->loaderLayerInterfaceVersion >= 2) {
    pVersionStruct->loaderLayerInterfaceVersion = 2;
  }
  pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
  pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
  pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
  return VK_SUCCESS;
}

} // extern "C"

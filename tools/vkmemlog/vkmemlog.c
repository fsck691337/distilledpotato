// vkmemlog: a Vulkan layer that logs a process's device memory: what it allocates, by heap and size, against the driver's own count of the heap.
// VKMEMLOG_OUT=<file> gets a line set every 5 s.
// Build: gcc -O2 -shared -fPIC -fvisibility=hidden -o libvkmemlog.so vkmemlog.c -lpthread
// Use: VK_LAYER_PATH=<this folder> VK_INSTANCE_LAYERS=VK_LAYER_VODKA_vkmemlog VKMEMLOG_OUT=<file>
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define KEY(h) (*(void **)(h))
#define NB 7
static const VkDeviceSize EDGE[NB - 1] = {64ull << 10, 1ull << 20, 4ull << 20, 16ull << 20, 64ull << 20, 256ull << 20};
static const char *BNAME[NB] = {"<64K", "<1M", "<4M", "<16M", "<64M", "<256M", ">=256M"};

enum { C_GFX, C_COMPUTE, C_RTPIPE, C_PIPE, C_SWAP, C_IMAGE, C_BUFFER, C_VIEW, C_DPOOL, C_CPOOL, C_CMDBUF, C_AS, C_MODULE, C_CUMOD, C_CUFN, C_SAMPLER, C_SPARSEBUF, NC };
static const char *CNAME[NC] = {"gfx_pipes_made", "compute_pipes_made", "rt_pipes_made", "pipes", "swapchains", "images", "buffers", "image_views", "desc_pools", "cmd_pools", "cmd_bufs", "accel", "shader_modules", "cu_modules", "cu_functions", "samplers", "sparse_buffers_made"};
enum { H_GFX, H_COMPUTE, H_RTPIPE, H_DPIPE, H_CSWAP, H_DSWAP, H_CIMAGE, H_DIMAGE, H_CBUFFER, H_DBUFFER, H_CVIEW, H_DVIEW, H_CDPOOL, H_DDPOOL, H_CCPOOL, H_DCPOOL,
       H_ACMD, H_FCMD, H_CAS, H_DAS, H_CMODULE, H_DMODULE, H_CCUMOD, H_DCUMOD, H_CCUFN, H_DCUFN, H_CSAMPLER, H_DSAMPLER, NH };
struct inst { void *key; VkInstance h; PFN_vkGetInstanceProcAddr gipa; PFN_vkDestroyInstance destroy; PFN_vkGetPhysicalDeviceMemoryProperties2 memprops2; };
struct dev {
    void *key; VkDevice h; VkPhysicalDevice phys; struct inst *inst; PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkAllocateMemory alloc; PFN_vkFreeMemory free_; PFN_vkDestroyDevice destroy;
    VkPhysicalDeviceMemoryProperties props; int budget;
    PFN_vkVoidFunction next[NH]; int64_t live[NC]; uint64_t made[NC], sparse_bytes;
    uint64_t bytes[VK_MAX_MEMORY_HEAPS][NB], count[VK_MAX_MEMORY_HEAPS][NB], dedicated[VK_MAX_MEMORY_HEAPS][2], mapped[VK_MAX_MEMORY_HEAPS][2], allocs, frees;
};
struct ent { uint64_t mem; VkDeviceSize size; uint8_t dev, heap, bucket, flags, used; };

static pthread_mutex_t LOCK = PTHREAD_MUTEX_INITIALIZER;
static struct inst INST[8]; static struct dev DEV[8];
static struct ent *TAB; static size_t CAP, LIVE;
static FILE *OUT; static time_t LAST;

static struct inst *inst_of(void *key) { for (int i = 0; i < 8; i++) if (INST[i].key == key) return &INST[i]; return NULL; }
static struct dev *dev_of(void *key) { for (int i = 0; i < 8; i++) if (DEV[i].key == key) return &DEV[i]; return NULL; }

static struct ent *slot(uint64_t mem, int make) {
    size_t i = (mem * 0x9E3779B97F4A7C15ull) >> 20;
    for (size_t n = 0; n < CAP; n++, i++) {
        struct ent *e = &TAB[i % CAP];
        if (e->used == 1 && e->mem == mem) return e;
        if (e->used == 0) return make ? e : NULL;
        if (e->used == 2 && make) { struct ent *f = slot(mem, 0); return f ? f : e; }
    }
    return NULL;
}
static void grow(void) {
    size_t old = CAP; struct ent *t = TAB;
    CAP = old ? old * 2 : 1 << 16; TAB = calloc(CAP, sizeof *TAB); LIVE = 0;
    for (size_t i = 0; i < old; i++) if (t[i].used == 1) { struct ent *e = slot(t[i].mem, 1); *e = t[i]; LIVE++; }
    free(t);
}

static void dump(void) {
    if (!OUT) return;
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); struct tm tm; gmtime_r(&ts.tv_sec, &tm);
    for (int d = 0; d < 8; d++) {
        struct dev *v = &DEV[d]; if (!v->key) continue;
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b};
        if (v->budget && v->inst && v->inst->memprops2) v->inst->memprops2(v->phys, &p);
        for (uint32_t h = 0; h < v->props.memoryHeapCount; h++) {
            uint64_t tot = 0, n = 0; for (int k = 0; k < NB; k++) { tot += v->bytes[h][k]; n += v->count[h][k]; }
            fprintf(OUT, "%02d:%02d:%02d dev%d heap%u %s size_mb=%llu driver_use_mb=%llu budget_mb=%llu allocated_mb=%llu allocations=%llu dedicated_mb=%llu dedicated=%llu mapped_mb=%llu |",
                tm.tm_hour, tm.tm_min, tm.tm_sec, d, h, (v->props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "card" : "pc",
                (unsigned long long)(v->props.memoryHeaps[h].size >> 20), (unsigned long long)(b.heapUsage[h] >> 20), (unsigned long long)(b.heapBudget[h] >> 20),
                (unsigned long long)(tot >> 20), (unsigned long long)n, (unsigned long long)(v->dedicated[h][0] >> 20), (unsigned long long)v->dedicated[h][1],
                (unsigned long long)(v->mapped[h][0] >> 20));
            for (int k = 0; k < NB; k++) fprintf(OUT, " %s %llu/%lluMB", BNAME[k], (unsigned long long)v->count[h][k], (unsigned long long)(v->bytes[h][k] >> 20));
            fprintf(OUT, " | calls alloc=%llu free=%llu\n", (unsigned long long)v->allocs, (unsigned long long)v->frees);
        }
        fprintf(OUT, "%02d:%02d:%02d dev%d objects", tm.tm_hour, tm.tm_min, tm.tm_sec, d);
        for (int c = 0; c < NC; c++) fprintf(OUT, " %s=%lld", CNAME[c], (long long)(c <= C_RTPIPE || c == C_SPARSEBUF ? (int64_t)v->made[c] : v->live[c]));
        fprintf(OUT, " sparse_buffers_mb=%llu\n", (unsigned long long)(v->sparse_bytes >> 20));
    }
    fflush(OUT);
}
static void tick(void) { time_t now = time(NULL); if (now - LAST >= 2) { LAST = now; dump(); } }

static VKAPI_ATTR VkResult VKAPI_CALL ml_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *mem) {
    struct dev *v = dev_of(KEY(device));
    VkResult r = v->alloc(device, info, a, mem);
    if (r != VK_SUCCESS) return r;
    int ded = 0; for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext) if (s->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) ded = 1;
    uint32_t heap = v->props.memoryTypes[info->memoryTypeIndex].heapIndex;
    int vis = (v->props.memoryTypes[info->memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    int k = 0; while (k < NB - 1 && info->allocationSize >= EDGE[k]) k++;
    pthread_mutex_lock(&LOCK);
    if ((LIVE + 1) * 2 > CAP) grow();
    struct ent *e = slot((uint64_t)*mem, 1);
    if (e) { if (e->used != 1) LIVE++; *e = (struct ent){(uint64_t)*mem, info->allocationSize, (uint8_t)(v - DEV), (uint8_t)heap, (uint8_t)k, (uint8_t)(ded | vis << 1), 1}; }
    v->bytes[heap][k] += info->allocationSize; v->count[heap][k]++; v->allocs++;
    if (ded) { v->dedicated[heap][0] += info->allocationSize; v->dedicated[heap][1]++; }
    if (vis) { v->mapped[heap][0] += info->allocationSize; v->mapped[heap][1]++; }
    tick();
    pthread_mutex_unlock(&LOCK);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL ml_FreeMemory(VkDevice device, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    struct dev *v = dev_of(KEY(device));
    if (mem) {
        pthread_mutex_lock(&LOCK);
        struct ent *e = CAP ? slot((uint64_t)mem, 0) : NULL;
        if (e) {
            struct dev *o = &DEV[e->dev];
            o->bytes[e->heap][e->bucket] -= e->size; o->count[e->heap][e->bucket]--; o->frees++;
            if (e->flags & 1) { o->dedicated[e->heap][0] -= e->size; o->dedicated[e->heap][1]--; }
            if (e->flags & 2) { o->mapped[e->heap][0] -= e->size; o->mapped[e->heap][1]--; }
            e->used = 2; LIVE--;
        }
        tick();
        pthread_mutex_unlock(&LOCK);
    }
    v->free_(device, mem, a);
}

#define NEXT(v, h, T) ((T)(v)->next[h])
#define ADD(v, c, n) do { __atomic_add_fetch(&(v)->live[c], (n), __ATOMIC_RELAXED); if ((n) > 0) __atomic_add_fetch(&(v)->made[c], (uint64_t)(n), __ATOMIC_RELAXED); } while (0)
#define CREATE(fn, H, C, INFO, HANDLE) \
static VKAPI_ATTR VkResult VKAPI_CALL ml_##fn(VkDevice device, const INFO *info, const VkAllocationCallbacks *a, HANDLE *out) { \
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H, PFN_vk##fn)(device, info, a, out); if (r == VK_SUCCESS) ADD(v, C, 1); return r; }
#define DESTROY(fn, H, C, HANDLE) \
static VKAPI_ATTR void VKAPI_CALL ml_##fn(VkDevice device, HANDLE h, const VkAllocationCallbacks *a) { \
    struct dev *v = dev_of(KEY(device)); if (h) ADD(v, C, -1); NEXT(v, H, PFN_vk##fn)(device, h, a); }
CREATE(CreateSwapchainKHR, H_CSWAP, C_SWAP, VkSwapchainCreateInfoKHR, VkSwapchainKHR)
DESTROY(DestroySwapchainKHR, H_DSWAP, C_SWAP, VkSwapchainKHR)
CREATE(CreateImage, H_CIMAGE, C_IMAGE, VkImageCreateInfo, VkImage)
DESTROY(DestroyImage, H_DIMAGE, C_IMAGE, VkImage)
DESTROY(DestroyBuffer, H_DBUFFER, C_BUFFER, VkBuffer)
CREATE(CreateImageView, H_CVIEW, C_VIEW, VkImageViewCreateInfo, VkImageView)
DESTROY(DestroyImageView, H_DVIEW, C_VIEW, VkImageView)
CREATE(CreateDescriptorPool, H_CDPOOL, C_DPOOL, VkDescriptorPoolCreateInfo, VkDescriptorPool)
DESTROY(DestroyDescriptorPool, H_DDPOOL, C_DPOOL, VkDescriptorPool)
CREATE(CreateCommandPool, H_CCPOOL, C_CPOOL, VkCommandPoolCreateInfo, VkCommandPool)
DESTROY(DestroyCommandPool, H_DCPOOL, C_CPOOL, VkCommandPool)
CREATE(CreateAccelerationStructureKHR, H_CAS, C_AS, VkAccelerationStructureCreateInfoKHR, VkAccelerationStructureKHR)
DESTROY(DestroyAccelerationStructureKHR, H_DAS, C_AS, VkAccelerationStructureKHR)
CREATE(CreateShaderModule, H_CMODULE, C_MODULE, VkShaderModuleCreateInfo, VkShaderModule)
DESTROY(DestroyShaderModule, H_DMODULE, C_MODULE, VkShaderModule)
CREATE(CreateCuModuleNVX, H_CCUMOD, C_CUMOD, VkCuModuleCreateInfoNVX, VkCuModuleNVX)
DESTROY(DestroyCuModuleNVX, H_DCUMOD, C_CUMOD, VkCuModuleNVX)
CREATE(CreateCuFunctionNVX, H_CCUFN, C_CUFN, VkCuFunctionCreateInfoNVX, VkCuFunctionNVX)
DESTROY(DestroyCuFunctionNVX, H_DCUFN, C_CUFN, VkCuFunctionNVX)
CREATE(CreateSampler, H_CSAMPLER, C_SAMPLER, VkSamplerCreateInfo, VkSampler)
DESTROY(DestroySampler, H_DSAMPLER, C_SAMPLER, VkSampler)
DESTROY(DestroyPipeline, H_DPIPE, C_PIPE, VkPipeline)
static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateBuffer(VkDevice device, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *out) {
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H_CBUFFER, PFN_vkCreateBuffer)(device, info, a, out);
    if (r == VK_SUCCESS) { ADD(v, C_BUFFER, 1); if (info->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) { ADD(v, C_SPARSEBUF, 1); __atomic_add_fetch(&v->sparse_bytes, info->size, __ATOMIC_RELAXED); } }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateGraphicsPipelines(VkDevice device, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *i, const VkAllocationCallbacks *a, VkPipeline *p) {
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H_GFX, PFN_vkCreateGraphicsPipelines)(device, c, n, i, a, p);
    if (r == VK_SUCCESS) { ADD(v, C_GFX, (int64_t)n); ADD(v, C_PIPE, (int64_t)n); } return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateComputePipelines(VkDevice device, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *i, const VkAllocationCallbacks *a, VkPipeline *p) {
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H_COMPUTE, PFN_vkCreateComputePipelines)(device, c, n, i, a, p);
    if (r == VK_SUCCESS) { ADD(v, C_COMPUTE, (int64_t)n); ADD(v, C_PIPE, (int64_t)n); } return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateRayTracingPipelinesKHR(VkDevice device, VkDeferredOperationKHR o, VkPipelineCache c, uint32_t n, const VkRayTracingPipelineCreateInfoKHR *i, const VkAllocationCallbacks *a, VkPipeline *p) {
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H_RTPIPE, PFN_vkCreateRayTracingPipelinesKHR)(device, o, c, n, i, a, p);
    if (r == VK_SUCCESS) { ADD(v, C_RTPIPE, (int64_t)n); ADD(v, C_PIPE, (int64_t)n); } return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ml_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    struct dev *v = dev_of(KEY(device)); VkResult r = NEXT(v, H_ACMD, PFN_vkAllocateCommandBuffers)(device, info, out);
    if (r == VK_SUCCESS) ADD(v, C_CMDBUF, (int64_t)info->commandBufferCount); return r;
}
static VKAPI_ATTR void VKAPI_CALL ml_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer *bufs) {
    struct dev *v = dev_of(KEY(device)); ADD(v, C_CMDBUF, -(int64_t)n); NEXT(v, H_FCMD, PFN_vkFreeCommandBuffers)(device, pool, n, bufs);
}
#define HK(fn) {"vk" #fn, (PFN_vkVoidFunction)ml_##fn}
static const struct { const char *name; PFN_vkVoidFunction fn; } HOOK[NH] = {
    [H_GFX] = HK(CreateGraphicsPipelines), [H_COMPUTE] = HK(CreateComputePipelines), [H_RTPIPE] = HK(CreateRayTracingPipelinesKHR), [H_DPIPE] = HK(DestroyPipeline),
    [H_CSWAP] = HK(CreateSwapchainKHR), [H_DSWAP] = HK(DestroySwapchainKHR), [H_CIMAGE] = HK(CreateImage), [H_DIMAGE] = HK(DestroyImage),
    [H_CBUFFER] = HK(CreateBuffer), [H_DBUFFER] = HK(DestroyBuffer), [H_CVIEW] = HK(CreateImageView), [H_DVIEW] = HK(DestroyImageView),
    [H_CDPOOL] = HK(CreateDescriptorPool), [H_DDPOOL] = HK(DestroyDescriptorPool), [H_CCPOOL] = HK(CreateCommandPool), [H_DCPOOL] = HK(DestroyCommandPool),
    [H_ACMD] = HK(AllocateCommandBuffers), [H_FCMD] = HK(FreeCommandBuffers), [H_CAS] = HK(CreateAccelerationStructureKHR), [H_DAS] = HK(DestroyAccelerationStructureKHR),
    [H_CMODULE] = HK(CreateShaderModule), [H_DMODULE] = HK(DestroyShaderModule), [H_CCUMOD] = HK(CreateCuModuleNVX), [H_DCUMOD] = HK(DestroyCuModuleNVX),
    [H_CCUFN] = HK(CreateCuFunctionNVX), [H_DCUFN] = HK(DestroyCuFunctionNVX), [H_CSAMPLER] = HK(CreateSampler), [H_DSAMPLER] = HK(DestroySampler),
};
static VKAPI_ATTR void VKAPI_CALL ml_DestroyDevice(VkDevice device, const VkAllocationCallbacks *a) {
    struct dev *v = dev_of(KEY(device)); PFN_vkDestroyDevice d = v->destroy;
    pthread_mutex_lock(&LOCK); dump(); v->key = NULL; pthread_mutex_unlock(&LOCK);
    d(device, a);
}
static VKAPI_ATTR void VKAPI_CALL ml_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *a) {
    struct inst *n = inst_of(KEY(instance)); PFN_vkDestroyInstance d = n->destroy;
    pthread_mutex_lock(&LOCK); n->key = NULL; pthread_mutex_unlock(&LOCK);
    d(instance, a);
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ml_GetDeviceProcAddr(VkDevice device, const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ml_GetInstanceProcAddr(VkInstance instance, const char *name);

static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *instance) {
    VkLayerInstanceCreateInfo *l = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO)) l = (VkLayerInstanceCreateInfo *)l->pNext;
    if (!l) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkResult r = create(ci, a, instance);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&LOCK);
    if (!OUT) { const char *p = getenv("VKMEMLOG_OUT"); if (p) { char path[512]; snprintf(path, sizeof path, "%s.%d", p, (int)getpid()); OUT = fopen(path, "w"); } }
    for (int i = 0; i < 8; i++) if (!INST[i].key) {
        INST[i] = (struct inst){KEY(*instance), *instance, gipa, (PFN_vkDestroyInstance)gipa(*instance, "vkDestroyInstance"),
            (PFN_vkGetPhysicalDeviceMemoryProperties2)gipa(*instance, "vkGetPhysicalDeviceMemoryProperties2")};
        break;
    }
    pthread_mutex_unlock(&LOCK);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ml_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *device) {
    VkLayerDeviceCreateInfo *l = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO)) l = (VkLayerDeviceCreateInfo *)l->pNext;
    if (!l) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    struct inst *n = inst_of(KEY(phys));
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(n ? n->h : VK_NULL_HANDLE, "vkCreateDevice");
    VkResult r = create(phys, ci, a, device);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&LOCK);
    for (int i = 0; i < 8; i++) if (!DEV[i].key) {
        struct dev *v = &DEV[i]; memset(v, 0, sizeof *v);
        v->h = *device; v->phys = phys; v->inst = n; v->gdpa = gdpa;
        v->alloc = (PFN_vkAllocateMemory)gdpa(*device, "vkAllocateMemory"); v->free_ = (PFN_vkFreeMemory)gdpa(*device, "vkFreeMemory");
        v->destroy = (PFN_vkDestroyDevice)gdpa(*device, "vkDestroyDevice");
        for (int h = 0; h < NH; h++) v->next[h] = gdpa(*device, HOOK[h].name);
        if (n) { PFN_vkGetPhysicalDeviceMemoryProperties mp = (PFN_vkGetPhysicalDeviceMemoryProperties)n->gipa(n->h, "vkGetPhysicalDeviceMemoryProperties"); if (mp) mp(phys, &v->props); }
        for (uint32_t e = 0; e < ci->enabledExtensionCount; e++) if (!strcmp(ci->ppEnabledExtensionNames[e], VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) v->budget = 1;
        v->key = KEY(*device);
        if (OUT) { fprintf(OUT, "device %d made, memory budget extension %s, heaps %u\n", i, v->budget ? "on" : "off", v->props.memoryHeapCount); fflush(OUT); }
        break;
    }
    pthread_mutex_unlock(&LOCK);
    return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ml_GetDeviceProcAddr(VkDevice device, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)ml_GetDeviceProcAddr;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)ml_AllocateMemory;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)ml_FreeMemory;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)ml_DestroyDevice;
    struct dev *v = dev_of(KEY(device));
    if (!v) return NULL;
    for (int h = 0; h < NH; h++) if (!strcmp(name, HOOK[h].name)) return v->next[h] ? HOOK[h].fn : NULL;
    return v->gdpa(device, name);
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ml_GetInstanceProcAddr(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)ml_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)ml_CreateInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)ml_CreateDevice;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)ml_DestroyInstance;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)ml_GetDeviceProcAddr;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)ml_AllocateMemory;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)ml_FreeMemory;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)ml_DestroyDevice;
    struct inst *n = instance ? inst_of(KEY(instance)) : NULL;
    return n ? n->gipa(instance, name) : NULL;
}
__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = ml_GetInstanceProcAddr; v->pfnGetDeviceProcAddr = ml_GetDeviceProcAddr; v->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}

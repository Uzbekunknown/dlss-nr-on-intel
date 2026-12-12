#define _GNU_SOURCE
/*
 * nr_layer_async.c — GPU-shared decoupled asynchronous NR inside the Vulkan layer.
 *
 * All Vulkan calls go through `get_device_proc` (no direct `vk*` link dependency, matching
 * `nr_gpu_bridge.h` and `nr_menu.c`). Compiles on Linux (64/32-bit) and Windows (MSVC x64/x86).
 */
#ifdef _WIN32
#  define VK_USE_PLATFORM_WIN32_KHR
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  define VK_USE_PLATFORM_XLIB_KHR
#  include <pthread.h>
#  include <time.h>
#  include <unistd.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include "nr_gpu_bridge.h"
#include "nr_gpu_rpc.h"
#include "nr_layer_async.h"

#define NR_ASYNC_SLOTS 4u
#define NR_ASYNC_BUF_COUNT 10u
#define NR_ASYNC_MAX_ERRORS 4u

/* Push constants matching `src/engine/shaders/layer_async.comp` std430 Push block. */
struct nr_async_push {
    uint32_t mode;
    uint32_t width;
    uint32_t height;
    uint32_t lw;
    uint32_t lh;
    uint32_t fw;
    uint32_t fh;
    uint32_t flags;
    float strength;
    float release_thr;
    float hold_thr;
    float smooth_alpha;
};

typedef char nr_async_push_size_ok[(sizeof(struct nr_async_push) == 48) ? 1 : -1];

enum {
    NR_MODE_CAPTURE        = 0u,
    NR_MODE_DOWNSAMPLE_CUR = 1u,
    NR_MODE_DOWNSAMPLE_REF = 2u,
    NR_MODE_FLOW           = 3u,
    NR_MODE_MEDIAN         = 4u,
    NR_MODE_APPLY          = 5u,
};

enum {
    NR_ASYNC_IDLE     = 0,
    NR_ASYNC_RUNNING  = 1,
    NR_ASYNC_DONE_OK  = 2,
    NR_ASYNC_DONE_ERR = 3,
};

struct nr_local_buf {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
};

struct nr_gpu_async {
    struct nr_gpu_bridge *bridge;
    struct nr_gpu_async_cfg cfg;
    char socket_path[512];

    uint32_t width, height;
    uint32_t lw, lh;
    uint32_t fw, fh;
    int is_bgra;

    /* Local DEVICE_LOCAL buffers (bindings 0, 3..9; bindings 1 & 2 are bridge->input/output). */
    struct nr_local_buf cur_buf;
    struct nr_local_buf ref_given;
    struct nr_local_buf ref_edit;
    struct nr_local_buf luma_cur;
    struct nr_local_buf luma_ref;
    struct nr_local_buf flow_raw;
    struct nr_local_buf flow_smooth;
    struct nr_local_buf out_buf;

    /* Compute pipeline & descriptors. */
    VkShaderModule shader;
    VkDescriptorSetLayout ds_layout;
    VkDescriptorPool ds_pool;
    VkDescriptorSet ds;
    VkPipelineLayout pipe_layout;
    VkPipeline pipeline;

    /* Command buffer ring (per-frame non-blocking submissions). */
    VkCommandPool pool;
    VkCommandBuffer cmds[NR_ASYNC_SLOTS];
    VkFence fences[NR_ASYNC_SLOTS];
    int fence_pending[NR_ASYNC_SLOTS];
    uint32_t slot_next;

    /* Frame state (owned exclusively by present thread under device present_lock). */
    int have_ref;
    int submitted_any;
    uint64_t presents;
    uint64_t applied_frames;
    uint64_t launches;
    uint64_t harvests;
    uint64_t frames_since_launch;
    double last_launch_ms;
    uint32_t consecutive_errors;
    uint64_t total_net_us;
    double apply_submit_ms_sum;

    /* Worker thread synchronization (protects state, stop, pending_pkt, last_reply, last_ok). */
#ifdef _WIN32
    SRWLOCK lock;
    CONDITION_VARIABLE cond;
    HANDLE worker;
#else
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t worker;
#endif
    int worker_started;
    int stop;
    int state;
    struct nr_gpu_packet pending_pkt;
    struct nr_gpu_reply last_reply;
    int last_ok;

    /* Resolved Vulkan device entry points. */
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
    PFN_vkCreateDescriptorPool CreateDescriptorPool;
    PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
    PFN_vkCreateComputePipelines CreateComputePipelines;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDispatch CmdDispatch;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
    PFN_vkCmdCopyBuffer CmdCopyBuffer;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkResetFences ResetFences;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkQueueSubmit QueueSubmit;
};

static double now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER freq, cnt;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return freq.QuadPart ? (double)cnt.QuadPart * 1000.0 / (double)freq.QuadPart : 0.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
#endif
}

static void lock_state(struct nr_gpu_async *a)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&a->lock);
#else
    pthread_mutex_lock(&a->lock);
#endif
}

static void unlock_state(struct nr_gpu_async *a)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&a->lock);
#else
    pthread_mutex_unlock(&a->lock);
#endif
}

static void signal_worker(struct nr_gpu_async *a)
{
#ifdef _WIN32
    WakeConditionVariable(&a->cond);
#else
    pthread_cond_signal(&a->cond);
#endif
}

static void wait_worker_cond(struct nr_gpu_async *a)
{
#ifdef _WIN32
    SleepConditionVariableSRW(&a->cond, &a->lock, INFINITE, 0);
#else
    pthread_cond_wait(&a->cond, &a->lock);
#endif
}

static int parse_env_int(const char *name, int fallback)
{
    const char *v = getenv(name);
    if (!v || !*v) return fallback;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    return (end && end != v && !*end) ? (int)n : fallback;
}

static float parse_env_float(const char *name, float fallback)
{
    const char *v = getenv(name);
    if (!v || !*v) return fallback;
    char *end = NULL;
    float f = strtof(v, &end);
    return (end && end != v && !*end) ? f : fallback;
}

void nr_gpu_async_read_cfg(struct nr_gpu_async_cfg *cfg)
{
    memset(cfg, 0, sizeof *cfg);
    cfg->enabled = parse_env_int("NR_LAYER_GPU_ASYNC", 0) != 0;
    int cadence = parse_env_int("NR_LAYER_GPU_ASYNC_CADENCE", 1);
    if (cadence < 1) cadence = 1;
    if (cadence > 60) cadence = 60;
    cfg->cadence = (unsigned)cadence;
    cfg->interval_ms = parse_env_float("NR_LAYER_GPU_ASYNC_INTERVAL_MS", 0.0f);
    if (cfg->interval_ms < 0.0f) cfg->interval_ms = 0.0f;
    if (cfg->interval_ms > 2000.0f) cfg->interval_ms = 2000.0f;
    cfg->flow = parse_env_int("NR_LAYER_GPU_ASYNC_FLOW", 1) != 0;
    cfg->strength = parse_env_float("NR_LAYER_GPU_ASYNC_STRENGTH", 1.0f);
    if (cfg->strength < 0.0f) cfg->strength = 0.0f;
    if (cfg->strength > 2.0f) cfg->strength = 2.0f;
    cfg->release_thr = parse_env_float("NR_LAYER_GPU_ASYNC_RELEASE", 24.0f);
    if (cfg->release_thr < 2.0f) cfg->release_thr = 2.0f;
    if (cfg->release_thr > 255.0f) cfg->release_thr = 255.0f;
    cfg->hold_thr = parse_env_float("NR_LAYER_GPU_ASYNC_HOLD", 4.0f);
    if (cfg->hold_thr < 0.0f) cfg->hold_thr = 0.0f;
    if (cfg->hold_thr >= cfg->release_thr) cfg->hold_thr = cfg->release_thr - 1.0f;
    cfg->smooth_alpha = parse_env_float("NR_LAYER_GPU_ASYNC_SMOOTH", 0.65f);
    if (cfg->smooth_alpha < 0.05f) cfg->smooth_alpha = 0.05f;
    if (cfg->smooth_alpha > 1.0f) cfg->smooth_alpha = 1.0f;
}

static void set_reason(char *reason, size_t cap, const char *msg)
{
    if (reason && cap > 0) snprintf(reason, cap, "%s", msg);
}

static uint32_t find_device_local_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits)
{
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        VkMemoryPropertyFlags flags = mp->memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
            && !(flags & (VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_PROTECTED_BIT)))
            return i;
    }
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

static VkResult create_local_buf(struct nr_gpu_async *a, struct nr_local_buf *out,
                                 VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkDevice dev = a->bridge->device;
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult r = a->CreateBuffer(dev, &bi, NULL, &out->buf);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    a->GetBufferMemoryRequirements(dev, out->buf, &req);
    uint32_t type = find_device_local_type(&a->bridge->memory_properties, req.memoryTypeBits);
    if (type == UINT32_MAX) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    r = a->AllocateMemory(dev, &ai, NULL, &out->mem);
    if (r != VK_SUCCESS) return r;
    r = a->BindBufferMemory(dev, out->buf, out->mem, 0);
    if (r != VK_SUCCESS) return r;
    out->size = size;
    return VK_SUCCESS;
}

static void destroy_local_buf(struct nr_gpu_async *a, struct nr_local_buf *b)
{
    VkDevice dev = a->bridge->device;
    if (b->buf && a->DestroyBuffer) a->DestroyBuffer(dev, b->buf, NULL);
    if (b->mem && a->FreeMemory) a->FreeMemory(dev, b->mem, NULL);
    b->buf = VK_NULL_HANDLE;
    b->mem = VK_NULL_HANDLE;
    b->size = 0;
}

static int read_file_bytes(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long len = ftell(f);
    if (len <= 0 || (len & 3L) != 0 || len > 4 * 1024 * 1024) { fclose(f); return 0; }
    rewind(f);
    void *buf = malloc((size_t)len);
    if (!buf) { fclose(f); return 0; }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) { free(buf); fclose(f); return 0; }
    fclose(f);
    *out_data = buf;
    *out_size = (size_t)len;
    return 1;
}

/* Locate `layer_async.spv` from NR_LAYER_SPV_DIR, alongside libnr_layer.so, or one level up
 * (e.g. `work/layer-check/` -> `work/`). */
static int load_async_spv(const char *layer_dir, void **out_data, size_t *out_size)
{
    const char *shader_name = "layer_async.spv";
    char path[1024];
    const char *env_dir = getenv("NR_LAYER_SPV_DIR");
    if (env_dir && *env_dir) {
        snprintf(path, sizeof path, "%s/%s", env_dir, shader_name);
        if (read_file_bytes(path, out_data, out_size)) return 1;
    }
    if (layer_dir && *layer_dir) {
        snprintf(path, sizeof path, "%s/%s", layer_dir, shader_name);
        if (read_file_bytes(path, out_data, out_size)) return 1;
        snprintf(path, sizeof path, "%s/work/%s", layer_dir, shader_name);
        if (read_file_bytes(path, out_data, out_size)) return 1;
        snprintf(path, sizeof path, "%s/../%s", layer_dir, shader_name);
        if (read_file_bytes(path, out_data, out_size)) return 1;
    }
    snprintf(path, sizeof path, "work/%s", shader_name);
    if (read_file_bytes(path, out_data, out_size)) return 1;
    return 0;
}

#ifdef _WIN32
static DWORD WINAPI async_worker_main(LPVOID arg)
#else
static void *async_worker_main(void *arg)
#endif
{
    struct nr_gpu_async *a = (struct nr_gpu_async *)arg;
    for (;;) {
        struct nr_gpu_packet pkt;
        lock_state(a);
        while (!a->stop && a->state != NR_ASYNC_RUNNING)
            wait_worker_cond(a);
        if (a->stop) {
            unlock_state(a);
            break;
        }
        pkt = a->pending_pkt;
        unlock_state(a);

        struct nr_gpu_reply reply;
        memset(&reply, 0, sizeof reply);
        int ok = nr_gpu_rpc(a->socket_path, &pkt, &reply);

        lock_state(a);
        a->last_ok = ok;
        a->last_reply = reply;
        a->state = (ok && reply.status == NR_GPU_SUCCESS) ? NR_ASYNC_DONE_OK : NR_ASYNC_DONE_ERR;
        unlock_state(a);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static void wait_slot_fence(struct nr_gpu_async *a, uint32_t slot)
{
    if (!a->fence_pending[slot]) return;
    VkResult r = a->WaitForFences(a->bridge->device, 1, &a->fences[slot], VK_TRUE, NR_GPU_WAIT_NS);
    if (r == VK_SUCCESS || r == VK_ERROR_DEVICE_LOST) a->fence_pending[slot] = 0;
    if (r != VK_SUCCESS) a->bridge->error = r;
}

struct nr_gpu_async *nr_gpu_async_create(struct nr_gpu_bridge *bridge,
                                         const struct nr_gpu_async_cfg *cfg,
                                         const char *socket_path,
                                         PFN_vkGetDeviceProcAddr get_device_proc,
                                         PFN_vkGetPhysicalDeviceQueueFamilyProperties queue_props,
                                         const char *layer_dir,
                                         char *reason, size_t reason_cap)
{
    if (!bridge || !bridge->resources || !cfg || !socket_path || !*socket_path
        || !get_device_proc || !queue_props) {
        set_reason(reason, reason_cap, "async GPU init missing prerequisites");
        return NULL;
    }
    /* Verify the present queue family supports VK_QUEUE_COMPUTE_BIT. */
    uint32_t qcount = 0;
    queue_props(bridge->physical, &qcount, NULL);
    if (bridge->family >= qcount || !qcount || qcount > 65536u) {
        set_reason(reason, reason_cap, "invalid queue family for async compute");
        return NULL;
    }
    VkQueueFamilyProperties *qf = (VkQueueFamilyProperties *)malloc((size_t)qcount * sizeof *qf);
    if (!qf) { set_reason(reason, reason_cap, "OOM querying queue families"); return NULL; }
    queue_props(bridge->physical, &qcount, qf);
    int has_compute = (qf[bridge->family].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
    free(qf);
    if (!has_compute) {
        set_reason(reason, reason_cap, "present queue family lacks VK_QUEUE_COMPUTE_BIT");
        return NULL;
    }

    struct nr_gpu_async *a = (struct nr_gpu_async *)calloc(1, sizeof *a);
    if (!a) { set_reason(reason, reason_cap, "OOM allocating async state"); return NULL; }
    a->bridge = bridge;
    a->cfg = *cfg;
    snprintf(a->socket_path, sizeof a->socket_path, "%s", socket_path);
    a->width = bridge->width;
    a->height = bridge->height;
    a->lw = (a->width + 3u) >> 2u;
    a->lh = (a->height + 3u) >> 2u;
    a->fw = (a->lw + 3u) >> 2u;
    a->fh = (a->lh + 3u) >> 2u;
    a->is_bgra = (bridge->format == VK_FORMAT_B8G8R8A8_UNORM
                  || bridge->format == VK_FORMAT_B8G8R8A8_SRGB);
    a->frames_since_launch = cfg->cadence - 1u; /* increments to cadence on frame 0 -> immediate launch */
    a->last_launch_ms = -1e9;

#ifdef _WIN32
    InitializeSRWLock(&a->lock);
    InitializeConditionVariable(&a->cond);
#else
    pthread_mutex_init(&a->lock, NULL);
    pthread_cond_init(&a->cond, NULL);
#endif

#define LOAD(member, name) do { \
    a->member = (PFN_vk##name)get_device_proc(bridge->device, "vk" #name); \
    if (!a->member) { set_reason(reason, reason_cap, "missing vk" #name); nr_gpu_async_destroy(a); return NULL; } \
} while (0)
    LOAD(CreateBuffer, CreateBuffer);
    LOAD(DestroyBuffer, DestroyBuffer);
    LOAD(GetBufferMemoryRequirements, GetBufferMemoryRequirements);
    LOAD(AllocateMemory, AllocateMemory);
    LOAD(FreeMemory, FreeMemory);
    LOAD(BindBufferMemory, BindBufferMemory);
    LOAD(CreateShaderModule, CreateShaderModule);
    LOAD(DestroyShaderModule, DestroyShaderModule);
    LOAD(CreateDescriptorSetLayout, CreateDescriptorSetLayout);
    LOAD(DestroyDescriptorSetLayout, DestroyDescriptorSetLayout);
    LOAD(CreateDescriptorPool, CreateDescriptorPool);
    LOAD(DestroyDescriptorPool, DestroyDescriptorPool);
    LOAD(AllocateDescriptorSets, AllocateDescriptorSets);
    LOAD(UpdateDescriptorSets, UpdateDescriptorSets);
    LOAD(CreatePipelineLayout, CreatePipelineLayout);
    LOAD(DestroyPipelineLayout, DestroyPipelineLayout);
    LOAD(CreateComputePipelines, CreateComputePipelines);
    LOAD(DestroyPipeline, DestroyPipeline);
    LOAD(CreateCommandPool, CreateCommandPool);
    LOAD(DestroyCommandPool, DestroyCommandPool);
    LOAD(AllocateCommandBuffers, AllocateCommandBuffers);
    LOAD(ResetCommandBuffer, ResetCommandBuffer);
    LOAD(BeginCommandBuffer, BeginCommandBuffer);
    LOAD(EndCommandBuffer, EndCommandBuffer);
    LOAD(CmdPipelineBarrier, CmdPipelineBarrier);
    LOAD(CmdBindPipeline, CmdBindPipeline);
    LOAD(CmdBindDescriptorSets, CmdBindDescriptorSets);
    LOAD(CmdPushConstants, CmdPushConstants);
    LOAD(CmdDispatch, CmdDispatch);
    LOAD(CmdCopyImageToBuffer, CmdCopyImageToBuffer);
    LOAD(CmdCopyBufferToImage, CmdCopyBufferToImage);
    LOAD(CmdCopyBuffer, CmdCopyBuffer);
    LOAD(CreateFence, CreateFence);
    LOAD(DestroyFence, DestroyFence);
    LOAD(ResetFences, ResetFences);
    LOAD(WaitForFences, WaitForFences);
    LOAD(QueueSubmit, QueueSubmit);
#undef LOAD

    void *spv = NULL;
    size_t spv_size = 0;
    if (!load_async_spv(layer_dir, &spv, &spv_size)) {
        set_reason(reason, reason_cap, "layer_async.spv not found");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDevice dev = bridge->device;
    VkShaderModuleCreateInfo smi = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_size,
        .pCode = (const uint32_t *)spv,
    };
    VkResult r = a->CreateShaderModule(dev, &smi, NULL, &a->shader);
    free(spv);
    if (r != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreateShaderModule(layer_async.spv) failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDeviceSize px_bytes = (VkDeviceSize)a->width * a->height * 4u;
    VkDeviceSize luma_bytes = (VkDeviceSize)a->lw * a->lh * sizeof(float);
    VkDeviceSize flow_bytes = (VkDeviceSize)a->fw * a->fh * 2u * sizeof(float);
    if (luma_bytes < 16u) luma_bytes = 16u;
    if (flow_bytes < 16u) flow_bytes = 16u;

    VkBufferUsageFlags rw_xfer = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                               | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                               | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBufferUsageFlags rw_only = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

    if ((r = create_local_buf(a, &a->cur_buf, px_bytes, rw_xfer)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->ref_given, px_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->ref_edit, px_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->luma_cur, luma_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->luma_ref, luma_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->flow_raw, flow_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->flow_smooth, flow_bytes, rw_only)) != VK_SUCCESS
        || (r = create_local_buf(a, &a->out_buf, px_bytes, rw_xfer)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "local buffer allocation failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDescriptorSetLayoutBinding bindings[NR_ASYNC_BUF_COUNT];
    for (uint32_t i = 0; i < NR_ASYNC_BUF_COUNT; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[i].pImmutableSamplers = NULL;
    }
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = NR_ASYNC_BUF_COUNT,
        .pBindings = bindings,
    };
    if ((r = a->CreateDescriptorSetLayout(dev, &dsl_ci, NULL, &a->ds_layout)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreateDescriptorSetLayout failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDescriptorPoolSize pool_size = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = NR_ASYNC_BUF_COUNT,
    };
    VkDescriptorPoolCreateInfo dp_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    if ((r = a->CreateDescriptorPool(dev, &dp_ci, NULL, &a->ds_pool)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreateDescriptorPool failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDescriptorSetAllocateInfo ds_ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = a->ds_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &a->ds_layout,
    };
    if ((r = a->AllocateDescriptorSets(dev, &ds_ai, &a->ds)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "AllocateDescriptorSets failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkDescriptorBufferInfo dbis[NR_ASYNC_BUF_COUNT] = {
        { a->cur_buf.buf,     0, a->cur_buf.size },
        { bridge->input,      0, bridge->bytes },
        { bridge->output,     0, bridge->bytes },
        { a->ref_given.buf,   0, a->ref_given.size },
        { a->ref_edit.buf,    0, a->ref_edit.size },
        { a->luma_cur.buf,    0, a->luma_cur.size },
        { a->luma_ref.buf,    0, a->luma_ref.size },
        { a->flow_raw.buf,    0, a->flow_raw.size },
        { a->flow_smooth.buf, 0, a->flow_smooth.size },
        { a->out_buf.buf,     0, a->out_buf.size },
    };
    VkWriteDescriptorSet writes[NR_ASYNC_BUF_COUNT];
    for (uint32_t i = 0; i < NR_ASYNC_BUF_COUNT; ++i) {
        memset(&writes[i], 0, sizeof writes[i]);
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = a->ds;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &dbis[i];
    }
    a->UpdateDescriptorSets(dev, NR_ASYNC_BUF_COUNT, writes, 0, NULL);

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(struct nr_async_push),
    };
    VkPipelineLayoutCreateInfo pl_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &a->ds_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if ((r = a->CreatePipelineLayout(dev, &pl_ci, NULL, &a->pipe_layout)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreatePipelineLayout failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkComputePipelineCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = a->shader,
            .pName = "main",
        },
        .layout = a->pipe_layout,
    };
    if ((r = a->CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp_ci, NULL, &a->pipeline)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreateComputePipelines failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }

    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = bridge->family,
    };
    if ((r = a->CreateCommandPool(dev, &cpi, NULL, &a->pool)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "CreateCommandPool failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = a->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = NR_ASYNC_SLOTS,
    };
    if ((r = a->AllocateCommandBuffers(dev, &cbai, a->cmds)) != VK_SUCCESS) {
        set_reason(reason, reason_cap, "AllocateCommandBuffers failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }
    if (bridge->set_loader_data) {
        for (uint32_t i = 0; i < NR_ASYNC_SLOTS; ++i) {
            if ((r = bridge->set_loader_data(dev, a->cmds[i])) != VK_SUCCESS) {
                set_reason(reason, reason_cap, "set_loader_data failed");
                nr_gpu_async_destroy(a);
                return NULL;
            }
        }
    }
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (uint32_t i = 0; i < NR_ASYNC_SLOTS; ++i) {
        if ((r = a->CreateFence(dev, &fci, NULL, &a->fences[i])) != VK_SUCCESS) {
            set_reason(reason, reason_cap, "CreateFence failed");
            nr_gpu_async_destroy(a);
            return NULL;
        }
    }

#ifdef _WIN32
    a->worker = CreateThread(NULL, 0, async_worker_main, a, 0, NULL);
    if (!a->worker) {
        set_reason(reason, reason_cap, "CreateThread failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }
#else
    if (pthread_create(&a->worker, NULL, async_worker_main, a) != 0) {
        set_reason(reason, reason_cap, "pthread_create failed");
        nr_gpu_async_destroy(a);
        return NULL;
    }
#endif
    a->worker_started = 1;
    return a;
}

void nr_gpu_async_log_summary(const struct nr_gpu_async *a)
{
    if (!a || !a->presents) return;
    double mean_submit = a->presents ? a->apply_submit_ms_sum / (double)a->presents : 0.0;
    double mean_net = a->harvests ? (double)a->total_net_us / (1000.0 * (double)a->harvests) : 0.0;
    fprintf(stderr,
            "[nr_layer] gpu-async summary: %ux%u flow=%d cadence=%u interval=%.0fms presents=%llu applied=%llu "
            "launches=%llu harvests=%llu avg_submit=%.2f ms avg_net=%.2f ms\n",
            a->width, a->height, a->cfg.flow, a->cfg.cadence, (double)a->cfg.interval_ms,
            (unsigned long long)a->presents, (unsigned long long)a->applied_frames,
            (unsigned long long)a->launches, (unsigned long long)a->harvests,
            mean_submit, mean_net);
}

void nr_gpu_async_destroy(struct nr_gpu_async *a)
{
    if (!a) return;
    if (a->worker_started) {
        lock_state(a);
        a->stop = 1;
        signal_worker(a);
        unlock_state(a);
#ifdef _WIN32
        WaitForSingleObject(a->worker, INFINITE);
        CloseHandle(a->worker);
        a->worker = NULL;
#else
        pthread_join(a->worker, NULL);
#endif
        a->worker_started = 0;
    }
    VkDevice dev = a->bridge ? a->bridge->device : VK_NULL_HANDLE;
    if (dev) {
        for (uint32_t i = 0; i < NR_ASYNC_SLOTS; ++i)
            wait_slot_fence(a, i);
        for (uint32_t i = 0; i < NR_ASYNC_SLOTS; ++i)
            if (a->fences[i] && a->DestroyFence) a->DestroyFence(dev, a->fences[i], NULL);
        if (a->pool && a->DestroyCommandPool) a->DestroyCommandPool(dev, a->pool, NULL);
        if (a->pipeline && a->DestroyPipeline) a->DestroyPipeline(dev, a->pipeline, NULL);
        if (a->pipe_layout && a->DestroyPipelineLayout) a->DestroyPipelineLayout(dev, a->pipe_layout, NULL);
        if (a->ds_pool && a->DestroyDescriptorPool) a->DestroyDescriptorPool(dev, a->ds_pool, NULL);
        if (a->ds_layout && a->DestroyDescriptorSetLayout) a->DestroyDescriptorSetLayout(dev, a->ds_layout, NULL);
        if (a->shader && a->DestroyShaderModule) a->DestroyShaderModule(dev, a->shader, NULL);
        destroy_local_buf(a, &a->out_buf);
        destroy_local_buf(a, &a->flow_smooth);
        destroy_local_buf(a, &a->flow_raw);
        destroy_local_buf(a, &a->luma_ref);
        destroy_local_buf(a, &a->luma_cur);
        destroy_local_buf(a, &a->ref_edit);
        destroy_local_buf(a, &a->ref_given);
        destroy_local_buf(a, &a->cur_buf);
    }
#ifndef _WIN32
    pthread_cond_destroy(&a->cond);
    pthread_mutex_destroy(&a->lock);
#endif
    free(a);
}

static void rec_compute_barrier(struct nr_gpu_async *a, VkCommandBuffer cb,
                                VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                                VkPipelineStageFlags dst_stage, VkAccessFlags dst_access)
{
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
    };
    a->CmdPipelineBarrier(cb, src_stage, dst_stage, 0, 1, &mb, 0, NULL, 0, NULL);
}

static void rec_dispatch(struct nr_gpu_async *a, VkCommandBuffer cb,
                         struct nr_async_push *pc, uint32_t mode, uint32_t w, uint32_t h)
{
    pc->mode = mode;
    a->CmdPushConstants(cb, a->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *pc, pc);
    a->CmdDispatch(cb, (w + 7u) >> 3u, (h + 7u) >> 3u, 1u);
}

int nr_gpu_async_present(struct nr_gpu_async *a,
                         VkImage image, VkQueue queue,
                         uint32_t wait_count, const VkSemaphore *waits,
                         VkSemaphore signal,
                         int *waits_consumed_out,
                         uint32_t *out_net_us,
                         int *out_applied)
{
    if (waits_consumed_out) *waits_consumed_out = 0;
    if (out_net_us) *out_net_us = 0;
    if (out_applied) *out_applied = 0;

    if (!a) return 0;
    struct nr_gpu_bridge *b = a->bridge;
    if (!b || !b->resources || b->error != VK_SUCCESS || !image || !queue
        || (b->bound_queue && b->bound_queue != queue))
        return 0;

    double t_start = now_ms();

    /* Poll worker status without blocking. */
    int state;
    uint32_t net_us = 0;
    lock_state(a);
    state = a->state;
    if (state == NR_ASYNC_DONE_OK) {
        net_us = a->last_reply.detail;
    }
    unlock_state(a);

    int harvest = 0;
    if (state == NR_ASYNC_DONE_OK) {
        harvest = 1;
        a->consecutive_errors = 0;
        b->captured = 0;
    } else if (state == NR_ASYNC_DONE_ERR) {
        /* Daemon failed or declined; it did NOT signal bridge->done. Reset to IDLE cleanly. */
        lock_state(a);
        a->state = NR_ASYNC_IDLE;
        unlock_state(a);
        b->captured = 0;
        a->consecutive_errors++;
        if (a->consecutive_errors >= NR_ASYNC_MAX_ERRORS) return 0;
        state = NR_ASYNC_IDLE;
    }

    a->frames_since_launch++;
    int interval_ok = (a->cfg.interval_ms <= 0.0f)
                   || ((t_start - a->last_launch_ms) >= (double)a->cfg.interval_ms);
    int can_launch = (state == NR_ASYNC_IDLE || harvest)
                  && (a->frames_since_launch >= a->cfg.cadence)
                  && interval_ok;

    /* Pick next command buffer slot in ring and ensure its previous submit finished. */
    uint32_t slot = a->slot_next;
    a->slot_next = (slot + 1u) % NR_ASYNC_SLOTS;
    wait_slot_fence(a, slot);
    if (b->error != VK_SUCCESS)
        return (b->error == VK_ERROR_DEVICE_LOST) ? -1 : 0;

    VkCommandBuffer cb = a->cmds[slot];
    VkFence fence = a->fences[slot];
    VkDevice dev = b->device;
    VkResult r = a->ResetCommandBuffer(cb, 0);
    if (r == VK_SUCCESS) r = a->ResetFences(dev, 1, &fence);
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (r == VK_SUCCESS) r = a->BeginCommandBuffer(cb, &bi);
    if (r != VK_SUCCESS) { b->error = r; return (r == VK_ERROR_DEVICE_LOST) ? -1 : 0; }

    /* Order against prior frames' local compute/transfer ops on this queue (zero sync hazards). */
    if (a->submitted_any) {
        rec_compute_barrier(a, cb,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }

    struct nr_async_push pc = {
        .mode = 0,
        .width = a->width,
        .height = a->height,
        .lw = a->lw,
        .lh = a->lh,
        .fw = a->fw,
        .fh = a->fh,
        .flags = (a->is_bgra ? 1u : 0u)
               | (a->cfg.flow ? 2u : 0u)
               | (a->have_ref ? 4u : 0u),
        .strength = a->cfg.strength,
        .release_thr = a->cfg.release_thr,
        .hold_thr = a->cfg.hold_thr,
        .smooth_alpha = a->cfg.smooth_alpha,
    };

    a->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, a->pipeline);
    a->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, a->pipe_layout,
                             0, 1, &a->ds, 0, NULL);

    /* 1. Harvest completed daemon result into local ref_given + ref_edit (+ luma_ref). */
    if (harvest) {
        VkBufferMemoryBarrier acq[2];
        acq[0] = nr_gpu_bridge_buffer_barrier(b->input, b->bytes,
            VK_QUEUE_FAMILY_EXTERNAL, b->family, 0, VK_ACCESS_SHADER_READ_BIT);
        acq[1] = nr_gpu_bridge_buffer_barrier(b->output, b->bytes,
            VK_QUEUE_FAMILY_EXTERNAL, b->family, 0, VK_ACCESS_SHADER_READ_BIT);
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 2, acq, 0, NULL);

        rec_dispatch(a, cb, &pc, NR_MODE_CAPTURE, a->width, a->height);
        rec_compute_barrier(a, cb,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);

        if (a->cfg.flow) {
            rec_dispatch(a, cb, &pc, NR_MODE_DOWNSAMPLE_REF, a->lw, a->lh);
            rec_compute_barrier(a, cb,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
    }

    int will_have_ref = a->have_ref || harvest;

    /* 2. Copy current swapchain image -> local cur_buf (always, when launching or applying). */
    int need_cur = can_launch || will_have_ref;
    if (need_cur) {
        VkImageMemoryBarrier img_in = nr_gpu_bridge_image_barrier(
            image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &img_in);

        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { a->width, a->height, 1 },
        };
        a->CmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                a->cur_buf.buf, 1, &region);

        VkBufferMemoryBarrier cur_rdy = nr_gpu_bridge_buffer_barrier(
            a->cur_buf.buf, a->cur_buf.size, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, NULL, 1, &cur_rdy, 0, NULL);
    }

    /* 3. Launch next background daemon job: copy cur_buf -> bridge->input and hand off ownership. */
    if (can_launch) {
        /* If bridge->input is still marked external (e.g. after error), acquire before overwrite. */
        int cur_in_ext = harvest ? 0 : b->input_external;
        int cur_out_ext = harvest ? 0 : b->output_external;
        if (cur_in_ext) {
            VkBufferMemoryBarrier acq_in = nr_gpu_bridge_buffer_barrier(b->input, b->bytes,
                VK_QUEUE_FAMILY_EXTERNAL, b->family, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &acq_in, 0, NULL);
        }
        VkBufferCopy bc = { .srcOffset = 0, .dstOffset = 0, .size = b->bytes };
        a->CmdCopyBuffer(cb, a->cur_buf.buf, b->input, 1, &bc);

        VkBufferMemoryBarrier rel[2];
        uint32_t rel_n = 0;
        rel[rel_n++] = nr_gpu_bridge_buffer_barrier(b->input, b->bytes,
            b->family, VK_QUEUE_FAMILY_EXTERNAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        if (!cur_out_ext) {
            rel[rel_n++] = nr_gpu_bridge_buffer_barrier(b->output, b->bytes,
                b->family, VK_QUEUE_FAMILY_EXTERNAL, 0, 0);
        }
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, rel_n, rel, 0, NULL);
    }

    /* 4. Apply cached NR residual to current frame (with optional coarse block-matching flow). */
    if (will_have_ref) {
        if (a->cfg.flow) {
            rec_dispatch(a, cb, &pc, NR_MODE_DOWNSAMPLE_CUR, a->lw, a->lh);
            rec_compute_barrier(a, cb,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

            rec_dispatch(a, cb, &pc, NR_MODE_FLOW, a->fw, a->fh);
            rec_compute_barrier(a, cb,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);

            rec_dispatch(a, cb, &pc, NR_MODE_MEDIAN, a->fw, a->fh);
            rec_compute_barrier(a, cb,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }

        rec_dispatch(a, cb, &pc, NR_MODE_APPLY, a->width, a->height);

        VkBufferMemoryBarrier out_rdy = nr_gpu_bridge_buffer_barrier(
            a->out_buf.buf, a->out_buf.size, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkImageMemoryBarrier img_dst = nr_gpu_bridge_image_barrier(
            image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        a->CmdPipelineBarrier(cb,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &out_rdy, 1, &img_dst);

        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { a->width, a->height, 1 },
        };
        a->CmdCopyBufferToImage(cb, a->out_buf.buf, image,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier img_out = nr_gpu_bridge_image_barrier(
            image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &img_out);
    } else if (need_cur) {
        VkImageMemoryBarrier img_out = nr_gpu_bridge_image_barrier(
            image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_READ_BIT, 0);
        a->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &img_out);
    }

    r = a->EndCommandBuffer(cb);
    if (r != VK_SUCCESS) { b->error = r; return (r == VK_ERROR_DEVICE_LOST) ? -1 : 0; }

    /* Build wait/signal semaphore arrays. */
    uint32_t total_waits = wait_count + ((harvest && !b->fenced) ? 1u : 0u);
    VkSemaphore stack_waits[8];
    VkPipelineStageFlags stack_stages[8];
    VkSemaphore *w_sems = stack_waits;
    VkPipelineStageFlags *w_stages = stack_stages;
    if (total_waits > 8u) {
        w_sems = (VkSemaphore *)malloc((size_t)total_waits * sizeof *w_sems);
        w_stages = (VkPipelineStageFlags *)malloc((size_t)total_waits * sizeof *w_stages);
        if (!w_sems || !w_stages) { free(w_sems); free(w_stages); return 0; }
    }
    for (uint32_t i = 0; i < wait_count; ++i) {
        w_sems[i] = waits[i];
        w_stages[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    if (harvest && !b->fenced) {
        w_sems[wait_count] = b->done;
        w_stages[wait_count] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }

    VkSemaphore s_sems[2];
    uint32_t s_count = 0;
    if (signal) s_sems[s_count++] = signal;
    if (can_launch && !b->fenced) s_sems[s_count++] = b->ready;

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = total_waits,
        .pWaitSemaphores = total_waits ? w_sems : NULL,
        .pWaitDstStageMask = total_waits ? w_stages : NULL,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
        .signalSemaphoreCount = s_count,
        .pSignalSemaphores = s_count ? s_sems : NULL,
    };
    r = a->QueueSubmit(queue, 1, &si, fence);
    if (total_waits > 8u) { free(w_sems); free(w_stages); }
    if (r != VK_SUCCESS) {
        b->error = r;
        return (r == VK_ERROR_DEVICE_LOST) ? -1 : 0;
    }

    a->fence_pending[slot] = 1;
    a->submitted_any = 1;
    b->bound_queue = queue;
    if (waits_consumed_out) *waits_consumed_out = 1;

    if (harvest) {
        a->have_ref = 1;
        a->harvests++;
        a->total_net_us += net_us;
        if (out_net_us) *out_net_us = net_us;
    }
    if (can_launch) {
        b->input_external = 1;
        b->output_external = 1;
        b->captured = 1;
        /* Legacy fenced protocol 2 needs GPU copy finished before RPC FRAME is sent. */
        if (b->fenced) wait_slot_fence(a, slot);
        lock_state(a);
        nr_gpu_bridge_packet(b, NR_GPU_FRAME, &a->pending_pkt);
        a->state = NR_ASYNC_RUNNING;
        signal_worker(a);
        unlock_state(a);
        a->launches++;
        a->frames_since_launch = 0;
        a->last_launch_ms = t_start;
    } else {
        if (harvest) {
            b->input_external = 0;
            b->output_external = 0;
            lock_state(a);
            a->state = NR_ASYNC_IDLE;
            unlock_state(a);
        }
    }

    if (!signal) {
        wait_slot_fence(a, slot);
        if (b->error != VK_SUCCESS)
            return (b->error == VK_ERROR_DEVICE_LOST) ? -1 : 0;
    }

    a->presents++;
    if (will_have_ref) a->applied_frames++;
    if (out_applied) *out_applied = will_have_ref ? 1 : 0;
    a->apply_submit_ms_sum += now_ms() - t_start;
    return 1;
}

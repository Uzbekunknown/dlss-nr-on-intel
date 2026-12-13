#ifndef NR_LAYER_ASYNC_H
#define NR_LAYER_ASYNC_H
/*
 * nr_layer_async — GPU-shared decoupled asynchronous NR inside the Vulkan layer.
 *
 * Instead of blocking the game's present queue on `nr_gpu_rpc(NR_GPU_FRAME)` (12-30 ms),
 * this module:
 *   1. Runs `nr_gpu_rpc` on a dedicated background worker thread while the game continues
 *      presenting freely at full speed;
 *   2. Snapshots each completed daemon answer into local device memory as an exact 3x10-bit
 *      signed residual (`answer - given`);
 *   3. On every present, applies the latest cached residual to the current swapchain image via
 *      `layer_async.spv` (~0.4-1.0 ms): optional 1/4-res coarse-to-fine block-matching flow +
 *      3x3 color-consistency clamp (with static-HUD rescue), zero CPU stall on the daemon.
 *
 * Activated by `NR_LAYER_GPU_ASYNC=1` alongside `NR_GPU_TRANSPORT=1` and `NR_LAYER_LIVE=1`.
 * The default synchronous `gpu-shared` path is untouched when unset or 0.
 */
#include <stdint.h>
#include <vulkan/vulkan.h>

struct nr_gpu_bridge;
struct nr_gpu_async;

/* Configuration parsed once from environment (`NR_LAYER_GPU_ASYNC*`). */
struct nr_gpu_async_cfg {
    int enabled;           /* NR_LAYER_GPU_ASYNC=1 */
    unsigned cadence;      /* NR_LAYER_GPU_ASYNC_CADENCE (min presents between launches, >= 1) */
    float interval_ms;     /* NR_LAYER_GPU_ASYNC_INTERVAL_MS (min ms between launches, default 0) */
    int flow;              /* NR_LAYER_GPU_ASYNC_FLOW (0 or 1, default 1) */
    float strength;        /* NR_LAYER_GPU_ASYNC_STRENGTH (default 1.0) */
    float release_thr;     /* NR_LAYER_GPU_ASYNC_RELEASE (levels of 255, default 18.0) */
    float hold_thr;        /* NR_LAYER_GPU_ASYNC_HOLD (levels of 255, default 3.0) */
    float smooth_alpha;    /* NR_LAYER_GPU_ASYNC_SMOOTH (0.05..1.0, default 0.80) */
    int copy_queue;        /* NR_LAYER_GPU_ASYNC_COPY_QUEUE (0 or 1, default 1) */
};

/* Optional non-graphics transfer/compute queue used to copy already-completed frames into
 * bridge->input without waiting behind deep game 3D render queues. */
struct nr_gpu_async_copy_queue {
    VkQueue queue;
    uint32_t family;
    int shared;            /* 1 = game also submits to `queue`; wrap QueueSubmit with lock/unlock */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void *lock_ctx;
};

void nr_gpu_async_read_cfg(struct nr_gpu_async_cfg *cfg);

/* Create local compute pipeline, buffers, command ring, and background RPC worker for `bridge`.
 * `copy_q` may be NULL or have `copy_q->queue == VK_NULL_HANDLE` to use single-queue mode.
 * Returns NULL on failure (caller falls back to synchronous GPU transport) and writes a short
 * diagnostic into `reason` when non-NULL. */
struct nr_gpu_async *nr_gpu_async_create(struct nr_gpu_bridge *bridge,
                                         const struct nr_gpu_async_cfg *cfg,
                                         const char *socket_path,
                                         PFN_vkGetDeviceProcAddr get_device_proc,
                                         PFN_vkGetPhysicalDeviceQueueFamilyProperties queue_props,
                                         const struct nr_gpu_async_copy_queue *copy_q,
                                         const char *layer_dir,
                                         char *reason, size_t reason_cap);

/* Returns the copy queue family index in use, or -1 if single-queue fallback is active. */
int nr_gpu_async_copy_family(const struct nr_gpu_async *a);

/* Stop worker thread (waiting for any in-flight RPC), drain local fences, and free all resources.
 * Safe to call with NULL. */
void nr_gpu_async_destroy(struct nr_gpu_async *a);

/* Non-blocking decoupled present step.
 * - `wait_count`/`waits`: game's present wait semaphores (consumed iff `*waits_consumed_out == 1`).
 * - `signal`: per-swapchain-image semaphore to signal when the modified image is ready for present
 *   (may be VK_NULL_HANDLE, in which case the local submit fence is waited on briefly).
 * - `out_net_us`: if a background daemon job completed on this present, receives its reported
 *   network time in microseconds; 0 otherwise.
 * - `out_applied`: set to 1 if a cached NR residual was applied to `image`, 0 on initial pass-through.
 *
 * Returns:
 *   1  success (image handled; caller forwards present waiting on `signal` if provided)
 *   0  recoverable daemon error / fallback requested (image untouched; caller may retry or fall back)
 *  -1  fatal device error (`VK_ERROR_DEVICE_LOST`)
 */
int nr_gpu_async_present(struct nr_gpu_async *a,
                         VkImage image, VkQueue queue,
                         uint32_t wait_count, const VkSemaphore *waits,
                         VkSemaphore signal,
                         int *waits_consumed_out,
                         uint32_t *out_net_us,
                         int *out_applied);

/* Summary counters for stderr diagnostics on teardown. */
void nr_gpu_async_log_summary(const struct nr_gpu_async *a);

#endif /* NR_LAYER_ASYNC_H */

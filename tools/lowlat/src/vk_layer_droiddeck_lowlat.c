// VK_LAYER_DROIDDECK_low_latency: frame limiter that sleeps before the game starts a frame instead of after it has
// queued one. Idea from Winlator-NeuralScale's fsr4_layer.c (GPL-3.0).
// $DROIDDECK_LOWLAT_DIR (else $TMPDIR/droiddeck-lowlat) holds "control" ("fps=60 frames=1 follow=1": follow keeps frames just ahead of the display) and receives
// stats-<pid> and frames-<pid> (id, presented, shown, target in us, raised, slipped); without that folder the layer only passes calls on.
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lowlat_pace.h"

#define EXPORT __attribute__((visibility("default")))
#define RING 8
#define IDS 64
#define TRACE 16384
#define RECORDED 4096
#define CONTROL_CHECK_NS 250000000ll
#define REPORT_NS 1000000000ll
#define GPU_TIMEOUT_NS 200000000ull
#define SPIN_NS 500000ll
#define STYPE_PRESENT_ID 1000294000
#define STYPE_PRESENT_ID2 1000479001

// Same layout for VkPresentIdKHR and VkPresentId2KHR.
struct present_id { VkStructureType sType; const void *pNext; uint32_t count; const uint64_t *ids; };
struct present_wait2 { VkStructureType sType; const void *pNext; uint64_t id; uint64_t timeout; };
typedef VkResult(VKAPI_PTR *wait_fn)(VkDevice, VkSwapchainKHR, uint64_t, uint64_t);
typedef VkResult(VKAPI_PTR *wait2_fn)(VkDevice, VkSwapchainKHR, const struct present_wait2 *);

struct sum { int64_t total, max; uint32_t n; };

struct inst {
    struct inst *next;
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance destroy;
};

struct dev {
    struct dev *next;
    VkDevice handle;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice destroy;
    PFN_vkQueuePresentKHR present;
    PFN_vkQueueSubmit submit;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkResetFences reset_fences;
    PFN_vkWaitForFences wait_fences;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkAcquireNextImage2KHR acquire2;
    wait_fn wait_present;
    wait2_fn wait_present2;

    pthread_mutex_t lock;
    VkFence fence[RING];
    int armed[RING];
    uint64_t frame;
    struct lowlat_pace pace;
    int64_t last_present, reported;
    struct sum interval, gpu_wait, slept, acquired, shown, first_shown, last_shown;
    struct { uint64_t id; int64_t at, first, last; } ids[IDS];
    int64_t first, last;  // when the first and last command buffers submitted since the last present were recorded
    PFN_vkEndCommandBuffer end;
    PFN_vkQueueSubmit2 submit2, submit2_khr;
    char trace[TRACE];
    size_t traced;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct inst *g_insts;
static struct dev *g_devs;
static char g_dir[512];

// When each command buffer was recorded. The game can be frames ahead of the thread that submits and presents them.
static struct { _Atomic(void *) cb; _Atomic int64_t at; } g_recorded[RECORDED];

static size_t recorded_slot(const void *cb) { return ((uintptr_t)cb >> 4) * 2654435761u % RECORDED; }

static pthread_mutex_t g_control_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_checked;
static int g_on, g_fps, g_frames = 1, g_follow;

__attribute__((constructor)) static void init(void) {
    const char *dir = getenv("DROIDDECK_LOWLAT_DIR"), *tmp = getenv("TMPDIR");
    if (dir && *dir) snprintf(g_dir, sizeof(g_dir), "%s", dir);
    else snprintf(g_dir, sizeof(g_dir), "%s/droiddeck-lowlat", tmp && *tmp ? tmp : "/tmp");
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void sleep_until(int64_t at) {
    int64_t wake = at - SPIN_NS;
    if (wake > now_ns()) {
        struct timespec ts = {wake / 1000000000ll, wake % 1000000000ll};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    }
    while (now_ns() < at) sched_yield();
}

static void add(struct sum *s, int64_t v) {
    s->total += v;
    s->n++;
    if (v > s->max) s->max = v;
}

static int control(int64_t now, int *fps, int *frames, int *follow) {
    pthread_mutex_lock(&g_control_lock);
    if (!g_checked || now - g_checked >= CONTROL_CHECK_NS) {
        g_checked = now;
        g_on = access(g_dir, F_OK) == 0;
        g_fps = 0;
        g_frames = 1;
        g_follow = 0;
        char path[600];
        snprintf(path, sizeof(path), "%s/control", g_dir);
        FILE *f = g_on ? fopen(path, "re") : NULL;
        if (f) {
            char word[64];
            while (fscanf(f, "%63s", word) == 1) {
                sscanf(word, "fps=%d", &g_fps);
                sscanf(word, "frames=%d", &g_frames);
                sscanf(word, "follow=%d", &g_follow);
            }
            fclose(f);
        }
        if (g_fps < 0 || g_fps > 1000) g_fps = 0;
        if (g_frames < 0) g_frames = 0;
        g_follow = g_follow != 0;
        if (g_frames > RING - 2) g_frames = RING - 2;
    }
    int on = g_on;
    *fps = g_fps;
    *frames = g_frames;
    *follow = g_follow;
    pthread_mutex_unlock(&g_control_lock);
    return on;
}

static void *key(const void *obj) { return *(void *const *)obj; }

static struct inst *inst_for(const void *obj) {
    struct inst *r;
    pthread_mutex_lock(&g_lock);
    for (r = g_insts; r && key(r->handle) != key(obj); r = r->next) {}
    pthread_mutex_unlock(&g_lock);
    return r;
}

static struct dev *dev_for(const void *obj) {
    struct dev *r;
    pthread_mutex_lock(&g_lock);
    for (r = g_devs; r && key(r->handle) != key(obj); r = r->next) {}
    pthread_mutex_unlock(&g_lock);
    return r;
}

static double avg(const struct sum *s) { return s->n ? s->total / 1e6 / s->n : -1; }

// Called with d->lock held.
static void report(struct dev *d, int64_t now, int fps, int frames, int follow) {
    if (!d->reported) d->reported = now;
    if (now - d->reported < REPORT_NS) return;
    char path[600];
    snprintf(path, sizeof(path), "%s/stats-%d", g_dir, (int)getpid());
    FILE *f = fopen(path, "ae");
    if (f) {
        fprintf(f, "t=%.1f cap=%d frames=%d fps=%.1f interval_max=%.2f gpu_wait=%.2f slept=%.2f acquire=%.2f "
                   "present_to_shown=%.2f shown_max=%.2f shown_n=%u "
                   "follow=%d target=%.2f lowest=%.2f raised=%d rest=%d slipped=%d uneven=%.2f floor=%d first_to_shown=%.2f last_to_shown=%.2f\n",
                now / 1e9, fps, frames, d->interval.n * 1e9 / (double)(now - d->reported), d->interval.max / 1e6,
                avg(&d->gpu_wait), avg(&d->slept), avg(&d->acquired), avg(&d->shown), d->shown.max / 1e6, d->shown.n,
                follow, d->pace.target / 1e6, d->pace.lowest / 1e6, d->pace.raised, d->pace.rest, d->pace.slipped,
                d->pace.uneven / 1e6, d->pace.floor,
                avg(&d->first_shown), avg(&d->last_shown));
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s/frames-%d", g_dir, (int)getpid());
    if (d->traced && (f = fopen(path, "ae"))) {
        fwrite(d->trace, 1, d->traced, f);
        fclose(f);
    }
    d->traced = 0;
    d->reported = now;
    memset(&d->interval, 0, sizeof(d->interval));
    memset(&d->gpu_wait, 0, sizeof(d->gpu_wait));
    memset(&d->slept, 0, sizeof(d->slept));
    memset(&d->acquired, 0, sizeof(d->acquired));
    memset(&d->shown, 0, sizeof(d->shown));
    memset(&d->first_shown, 0, sizeof(d->first_shown));
    memset(&d->last_shown, 0, sizeof(d->last_shown));
}

// Waits until at most `frames` presented frames are unfinished on the GPU. Called with d->lock held.
static void drain(struct dev *d, VkQueue queue, int frames) {
    uint64_t n = d->frame;
    uint32_t slot = n % RING;
    if (!d->fence[slot]) {
        VkFenceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (d->create_fence(d->handle, &ci, NULL, &d->fence[slot]) != VK_SUCCESS) { d->fence[slot] = VK_NULL_HANDLE; return; }
    }
    if (d->armed[slot]) {
        if (d->wait_fences(d->handle, 1, &d->fence[slot], VK_TRUE, GPU_TIMEOUT_NS) != VK_SUCCESS) return;
        d->armed[slot] = 0;
    }
    if (d->reset_fences(d->handle, 1, &d->fence[slot]) != VK_SUCCESS) return;
    if (d->submit(queue, 0, NULL, d->fence[slot]) != VK_SUCCESS) return;
    d->armed[slot] = 1;
    d->frame = n + 1;
    if (n < (uint64_t)frames) return;
    uint32_t old = (n - (uint64_t)frames) % RING;
    if (d->armed[old] && d->wait_fences(d->handle, 1, &d->fence[old], VK_TRUE, GPU_TIMEOUT_NS) == VK_SUCCESS)
        d->armed[old] = 0;
}

static VkResult VKAPI_CALL EndCommandBuffer(VkCommandBuffer cb) {
    struct dev *d = dev_for(cb);
    if (!d) return VK_ERROR_DEVICE_LOST;
    size_t i = recorded_slot(cb);
    atomic_store(&g_recorded[i].at, now_ns());
    atomic_store(&g_recorded[i].cb, (void *)cb);
    return d->end(cb);
}

// Called with d->lock held.
static void note_submitted(struct dev *d, VkCommandBuffer cb) {
    size_t i = recorded_slot(cb);
    if (atomic_load(&g_recorded[i].cb) != (void *)cb) return;
    int64_t at = atomic_load(&g_recorded[i].at);
    if (!d->first || at < d->first) d->first = at;
    if (at > d->last) d->last = at;
}

static VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence) {
    struct dev *d = dev_for(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_lock(&d->lock);
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t j = 0; j < infos[i].commandBufferCount; j++) note_submitted(d, infos[i].pCommandBuffers[j]);
    pthread_mutex_unlock(&d->lock);
    return d->submit(queue, count, infos, fence);
}

static void note_submitted2(struct dev *d, uint32_t count, const VkSubmitInfo2 *infos) {
    pthread_mutex_lock(&d->lock);
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t j = 0; j < infos[i].commandBufferInfoCount; j++) note_submitted(d, infos[i].pCommandBufferInfos[j].commandBuffer);
    pthread_mutex_unlock(&d->lock);
}

static VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence) {
    struct dev *d = dev_for(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    note_submitted2(d, count, infos);
    return d->submit2(queue, count, infos, fence);
}

static VkResult VKAPI_CALL QueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence) {
    struct dev *d = dev_for(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    note_submitted2(d, count, infos);
    return d->submit2_khr(queue, count, infos, fence);
}

static VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR *info) {
    struct dev *d = dev_for(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    int64_t in = now_ns();
    int fps, frames, follow;
    if (!control(in, &fps, &frames, &follow)) return d->present(queue, info);

    pthread_mutex_lock(&d->lock);
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext) {
        if ((int)s->sType != STYPE_PRESENT_ID && (int)s->sType != STYPE_PRESENT_ID2) continue;
        const struct present_id *p = (const struct present_id *)s;
        if (p->count && p->ids && p->ids[0]) {
            d->ids[p->ids[0] % IDS].id = p->ids[0];
            d->ids[p->ids[0] % IDS].at = in;
            d->ids[p->ids[0] % IDS].first = d->first;
            d->ids[p->ids[0] % IDS].last = d->last;
        }
    }
    d->first = d->last = 0;
    pthread_mutex_unlock(&d->lock);

    VkResult r = d->present(queue, info);

    int64_t until = 0, before = 0;
    pthread_mutex_lock(&d->lock);
    if (d->last_present) add(&d->interval, in - d->last_present);
    d->last_present = in;
    if (fps && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) {
        int64_t t = now_ns();
        drain(d, queue, frames);
        before = now_ns();
        add(&d->gpu_wait, before - t);
        until = lowlat_next(&d->pace, before, fps, follow);
    } else {
        d->pace.fps = 0;
    }
    pthread_mutex_unlock(&d->lock);

    if (until > before) sleep_until(until);

    pthread_mutex_lock(&d->lock);
    int64_t out = now_ns();
    if (until) add(&d->slept, out - before);
    report(d, out, fps, frames, follow);
    pthread_mutex_unlock(&d->lock);
    return r;
}

static void note_acquire(struct dev *d, int64_t from) {
    int64_t took = now_ns() - from;
    pthread_mutex_lock(&d->lock);
    add(&d->acquired, took);
    pthread_mutex_unlock(&d->lock);
}

static VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence,
                                            uint32_t *index) {
    struct dev *d = dev_for(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    int64_t from = now_ns();
    VkResult r = d->acquire(device, sc, timeout, sem, fence, index);
    note_acquire(d, from);
    return r;
}

static VkResult VKAPI_CALL AcquireNextImage2(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    struct dev *d = dev_for(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    int64_t from = now_ns();
    VkResult r = d->acquire2(device, info, index);
    note_acquire(d, from);
    return r;
}

static void note_shown(struct dev *d, uint64_t id) {
    int64_t now = now_ns();
    pthread_mutex_lock(&d->lock);
    if (id && d->ids[id % IDS].id == id) {
        add(&d->shown, now - d->ids[id % IDS].at);
        if (d->ids[id % IDS].first) {
            add(&d->first_shown, now - d->ids[id % IDS].first);
            add(&d->last_shown, now - d->ids[id % IDS].last);
        }
        lowlat_shown(&d->pace, now, now - d->ids[id % IDS].at);
        int n = snprintf(d->trace + d->traced, TRACE - d->traced, "%lld %lld %lld %lld %d %d\n", (long long)id,
                         (long long)(d->ids[id % IDS].at / 1000), (long long)(now / 1000), (long long)(d->pace.target / 1000),
                         d->pace.raised, d->pace.slipped);
        if (n > 0 && (size_t)n < TRACE - d->traced) d->traced += (size_t)n;
        d->ids[id % IDS].id = 0;
    }
    pthread_mutex_unlock(&d->lock);
}

static VkResult VKAPI_CALL WaitForPresent(VkDevice device, VkSwapchainKHR sc, uint64_t id, uint64_t timeout) {
    struct dev *d = dev_for(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    VkResult r = d->wait_present(device, sc, id, timeout);
    if (r == VK_SUCCESS) note_shown(d, id);
    return r;
}

static VkResult VKAPI_CALL WaitForPresent2(VkDevice device, VkSwapchainKHR sc, const struct present_wait2 *info) {
    struct dev *d = dev_for(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    VkResult r = d->wait_present2(device, sc, info);
    if (r == VK_SUCCESS) note_shown(d, info->id);
    return r;
}

static VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *out) {
    VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)ci->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo *)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    struct inst *in = calloc(1, sizeof(*in));
    if (!in) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS) { free(in); return r; }
    in->handle = *out;
    in->gipa = gipa;
    in->destroy = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
    pthread_mutex_lock(&g_lock);
    in->next = g_insts;
    g_insts = in;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
    if (!instance) return;
    struct inst *in = inst_for(instance);
    if (!in) return;
    pthread_mutex_lock(&g_lock);
    for (struct inst **p = &g_insts; *p; p = &(*p)->next)
        if (*p == in) { *p = in->next; break; }
    pthread_mutex_unlock(&g_lock);
    PFN_vkDestroyInstance destroy = in->destroy;
    free(in);
    if (destroy) destroy(instance, alloc);
}

static VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc,
                                        VkDevice *out) {
    VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)ci->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo *)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    struct inst *in = inst_for(pd);
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(in ? in->handle : VK_NULL_HANDLE, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    struct dev *d = calloc(1, sizeof(*d));
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkResult r = create(pd, ci, alloc, out);
    if (r != VK_SUCCESS) { free(d); return r; }
    d->handle = *out;
    d->gdpa = gdpa;
    pthread_mutex_init(&d->lock, NULL);
#define LOAD(field, name) d->field = (__typeof__(d->field))gdpa(*out, name)
    LOAD(destroy, "vkDestroyDevice");
    LOAD(present, "vkQueuePresentKHR");
    LOAD(submit, "vkQueueSubmit");
    LOAD(create_fence, "vkCreateFence");
    LOAD(destroy_fence, "vkDestroyFence");
    LOAD(reset_fences, "vkResetFences");
    LOAD(wait_fences, "vkWaitForFences");
    LOAD(end, "vkEndCommandBuffer");
    LOAD(submit2, "vkQueueSubmit2");
    LOAD(submit2_khr, "vkQueueSubmit2KHR");
    LOAD(acquire, "vkAcquireNextImageKHR");
    LOAD(acquire2, "vkAcquireNextImage2KHR");
    LOAD(wait_present, "vkWaitForPresentKHR");
    LOAD(wait_present2, "vkWaitForPresent2KHR");
#undef LOAD
    pthread_mutex_lock(&g_lock);
    d->next = g_devs;
    g_devs = d;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc) {
    if (!device) return;
    struct dev *d = dev_for(device);
    if (!d) return;
    pthread_mutex_lock(&g_lock);
    for (struct dev **p = &g_devs; *p; p = &(*p)->next)
        if (*p == d) { *p = d->next; break; }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < RING; i++) {
        if (!d->fence[i]) continue;
        if (d->armed[i]) d->wait_fences(device, 1, &d->fence[i], VK_TRUE, GPU_TIMEOUT_NS);
        d->destroy_fence(device, d->fence[i], NULL);
    }
    PFN_vkDestroyDevice destroy = d->destroy;
    pthread_mutex_destroy(&d->lock);
    free(d);
    if (destroy) destroy(device, alloc);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DroidDeckLowLat_GetDeviceProcAddr(VkDevice device, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)DroidDeckLowLat_GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)DestroyDevice;
    struct dev *d = dev_for(device);
    if (!d) return NULL;
    if (!strcmp(name, "vkQueuePresentKHR") && d->present) return (PFN_vkVoidFunction)QueuePresent;
    if (!strcmp(name, "vkEndCommandBuffer") && d->end) return (PFN_vkVoidFunction)EndCommandBuffer;
    if (!strcmp(name, "vkQueueSubmit") && d->submit) return (PFN_vkVoidFunction)QueueSubmit;
    if (!strcmp(name, "vkQueueSubmit2") && d->submit2) return (PFN_vkVoidFunction)QueueSubmit2;
    if (!strcmp(name, "vkQueueSubmit2KHR") && d->submit2_khr) return (PFN_vkVoidFunction)QueueSubmit2KHR;
    if (!strcmp(name, "vkAcquireNextImageKHR") && d->acquire) return (PFN_vkVoidFunction)AcquireNextImage;
    if (!strcmp(name, "vkAcquireNextImage2KHR") && d->acquire2) return (PFN_vkVoidFunction)AcquireNextImage2;
    if (!strcmp(name, "vkWaitForPresentKHR") && d->wait_present) return (PFN_vkVoidFunction)WaitForPresent;
    if (!strcmp(name, "vkWaitForPresent2KHR") && d->wait_present2) return (PFN_vkVoidFunction)WaitForPresent2;
    return d->gdpa(device, name);
}

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DroidDeckLowLat_GetInstanceProcAddr(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)CreateInstance;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)DestroyInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)CreateDevice;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)DroidDeckLowLat_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)DroidDeckLowLat_GetDeviceProcAddr;
    if (!instance) return NULL;
    struct inst *in = inst_for(instance);
    return in ? in->gipa(instance, name) : NULL;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL DroidDeckLowLat_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = DroidDeckLowLat_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = DroidDeckLowLat_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}

// Drives the built layer over a fake driver whose GPU takes GPU_NS per frame: test_lowlat_layer LAYER.so DIR
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ll + t.tv_nsec; }
static void until(int64_t at) { struct timespec t = {at / 1000000000ll, at % 1000000000ll}; clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL); }

static void *table[4];
static struct { void *key; } obj = {table};
static int64_t gpu_ns, gpu_free;
static struct fence { int64_t done; int live; } fences[64];
static int made, freed, submits, misuse;

static VkResult VKAPI_CALL create_fence(VkDevice d, const VkFenceCreateInfo *c, const VkAllocationCallbacks *a, VkFence *f) {
    fences[made].live = 1; *f = (VkFence)(uintptr_t)&fences[made++]; return VK_SUCCESS;
}
static void VKAPI_CALL destroy_fence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { freed++; }
static VkResult VKAPI_CALL reset_fences(VkDevice d, uint32_t n, const VkFence *f) {
    struct fence *x = (struct fence *)(uintptr_t)*f;
    if (x->done > now()) misuse++;
    x->done = 0; return VK_SUCCESS;
}
static VkResult VKAPI_CALL wait_fences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t) {
    struct fence *x = (struct fence *)(uintptr_t)*f;
    if (!x->done) misuse++;
    if (x->done > now()) until(x->done);
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL submit(VkQueue q, uint32_t n, const VkSubmitInfo *i, VkFence f) {
    submits++; ((struct fence *)(uintptr_t)f)->done = gpu_free; return VK_SUCCESS;
}
static int64_t worst_lag;
static VkResult VKAPI_CALL present(VkQueue q, const VkPresentInfoKHR *i) {
    int64_t t = now();
    gpu_free = (gpu_free > t ? gpu_free : t) + gpu_ns;
    if (gpu_free - t > worst_lag) worst_lag = gpu_free - t;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL end_cb(VkCommandBuffer c) { return VK_SUCCESS; }
static VkResult VKAPI_CALL submit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *i, VkFence f) { return VK_SUCCESS; }
static VkResult VKAPI_CALL wait_present(VkDevice d, VkSwapchainKHR s, uint64_t id, uint64_t t) { usleep(5000); return VK_SUCCESS; }
static VkResult VKAPI_CALL create_device(VkPhysicalDevice p, const VkDeviceCreateInfo *c, const VkAllocationCallbacks *a, VkDevice *d) { *d = (VkDevice)&obj; return VK_SUCCESS; }
static VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *c, const VkAllocationCallbacks *a, VkInstance *i) { *i = (VkInstance)&obj; return VK_SUCCESS; }
static void VKAPI_CALL destroy_device(VkDevice d, const VkAllocationCallbacks *a) {}
static void VKAPI_CALL destroy_instance(VkInstance d, const VkAllocationCallbacks *a) {}
static PFN_vkVoidFunction VKAPI_CALL gdpa(VkDevice d, const char *n) {
#define F(s, f) if (!strcmp(n, s)) return (PFN_vkVoidFunction)f
    F("vkCreateFence", create_fence); F("vkDestroyFence", destroy_fence); F("vkResetFences", reset_fences);
    F("vkWaitForFences", wait_fences); F("vkQueueSubmit", submit); F("vkQueuePresentKHR", present); F("vkDestroyDevice", destroy_device);
    F("vkEndCommandBuffer", end_cb); F("vkQueueSubmit2", submit2); F("vkWaitForPresentKHR", wait_present);
    return NULL;
}
static PFN_vkVoidFunction VKAPI_CALL gipa(VkInstance i, const char *n) {
    F("vkCreateInstance", create_instance); F("vkCreateDevice", create_device); F("vkDestroyInstance", destroy_instance);
    return NULL;
}

static char dir[400];
static void set(const char *text) {
    char p[500]; snprintf(p, sizeof(p), "%s/control", dir);
    FILE *f = fopen(p, "w"); fputs(text, f); fclose(f);
    usleep(300000);
}
static int fails;
static void check(const char *what, double got, double lo, double hi) {
    int ok = got >= lo && got <= hi; fails += !ok;
    printf("%s %-44s %.2f (want %.2f to %.2f)\n", ok ? "ok  " : "FAIL", what, got, lo, hi);
}
static PFN_vkQueuePresentKHR qp;
static double run(int n, int64_t cpu_ns) {
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    qp((VkQueue)&obj, &pi);
    worst_lag = 0;
    int64_t t = now();
    for (int i = 0; i < n; i++) { if (cpu_ns) until(now() + cpu_ns); qp((VkQueue)&obj, &pi); }
    return (now() - t) / 1e6 / n;
}

int main(int argc, char **argv) {
    snprintf(dir, sizeof(dir), "%s", argv[2]);
    setenv("DROIDDECK_LOWLAT_DIR", dir, 1);
    void *h = dlopen(argv[1], RTLD_NOW);
    if (!h) { puts(dlerror()); return 2; }
    PFN_vkNegotiateLoaderLayerInterfaceVersion neg = (PFN_vkNegotiateLoaderLayerInterfaceVersion)dlsym(h, "DroidDeckLowLat_NegotiateLoaderLayerInterfaceVersion");
    VkNegotiateLayerInterface v = {.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT, .loaderLayerInterfaceVersion = 2};
    neg(&v);
    VkLayerInstanceLink il = {.pfnNextGetInstanceProcAddr = gipa};
    VkLayerInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, .function = VK_LAYER_LINK_INFO, .u.pLayerInfo = &il};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &ic};
    VkInstance inst; VkDevice dev;
    ((PFN_vkCreateInstance)v.pfnGetInstanceProcAddr(NULL, "vkCreateInstance"))(&ici, NULL, &inst);
    VkLayerDeviceLink dl = {.pfnNextGetInstanceProcAddr = gipa, .pfnNextGetDeviceProcAddr = gdpa};
    VkLayerDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, .function = VK_LAYER_LINK_INFO, .u.pLayerInfo = &dl};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &dc};
    ((PFN_vkCreateDevice)v.pfnGetInstanceProcAddr(inst, "vkCreateDevice"))((VkPhysicalDevice)&obj, &dci, NULL, &dev);
    qp = (PFN_vkQueuePresentKHR)v.pfnGetDeviceProcAddr(dev, "vkQueuePresentKHR");

    gpu_ns = 1000000;
    check("no folder: frame ms with 2 ms of CPU", run(50, 2000000), 2.0, 3.0);
    check("no folder: our submits", submits, 0, 0);
    mkdir(dir, 0755);
    usleep(300000);
    check("folder, no cap: our submits", (run(50, 2000000), submits), 0, 0);
    set("fps=60 frames=1\n");
    check("60 cap: frame ms", run(120, 3000000), 16.55, 16.80);
    set("fps=40 frames=1\n");
    check("40 cap, changed live: frame ms", run(80, 3000000), 24.85, 25.15);
    set("fps=60 frames=1\n");
    run(5, 0);
    until(now() + 200000000);
    check("after a 200 ms stall: frame ms, no burst", run(20, 1000000), 15.8, 16.9);
    gpu_ns = 25000000;
    check("GPU slower than the cap: frame ms", run(40, 1000000), 24.5, 26.0);
    check("  most GPU work queued at a present, ms", worst_lag / 1e6, 25, 51);
    set("fps=60 frames=0\n");
    run(3, 0);
    check("frames=0: frame ms", run(40, 1000000), 24.5, 27.5);
    check("  most GPU work queued at a present, ms", worst_lag / 1e6, 24, 26);
    set("fps=0\n");
    int before = submits;
    run(20, 1000000);
    check("cap removed: our submits", submits - before, 0, 0);
    // Two command buffers recorded 12 and 4 ms before they are submitted and presented; the frame is shown 5 ms later.
    PFN_vkEndCommandBuffer ecb = (PFN_vkEndCommandBuffer)v.pfnGetDeviceProcAddr(dev, "vkEndCommandBuffer");
    PFN_vkQueueSubmit2 qs2 = (PFN_vkQueueSubmit2)v.pfnGetDeviceProcAddr(dev, "vkQueueSubmit2");
    PFN_vkWaitForPresentKHR wfp = (PFN_vkWaitForPresentKHR)v.pfnGetDeviceProcAddr(dev, "vkWaitForPresentKHR");
    static struct { void *key; char pad[56]; } cbs[2] = {{table}, {table}};
    for (uint64_t id = 1; id <= 130; id++) {
        ecb((VkCommandBuffer)&cbs[0]);
        usleep(8000);
        ecb((VkCommandBuffer)&cbs[1]);
        usleep(4000);
        VkCommandBufferSubmitInfo ci[2] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = (VkCommandBuffer)&cbs[0]},
                                           {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = (VkCommandBuffer)&cbs[1]}};
        VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 2, .pCommandBufferInfos = ci};
        qs2((VkQueue)&obj, 1, &si, VK_NULL_HANDLE);
        VkPresentIdKHR pid = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = &pid};
        qp((VkQueue)&obj, &pi);
        wfp(dev, VK_NULL_HANDLE, id, 0);
    }
    char path[500], line[700];
    double first = -1, last = -1, shown = -1;
    snprintf(path, sizeof(path), "%s/stats-%d", dir, (int)getpid());
    for (FILE *f = fopen(path, "r"); f && fgets(line, sizeof(line), f);) {
        sscanf(strstr(line, "first_to_shown="), "first_to_shown=%lf last_to_shown=%lf", &first, &last);
        sscanf(strstr(line, "present_to_shown="), "present_to_shown=%lf", &shown);
    }
    check("present to shown, ms", shown, 5, 6.5);
    check("last recorded to shown, ms", last, 9, 11);
    check("first recorded to shown, ms", first, 17, 20);

    ((PFN_vkDestroyDevice)v.pfnGetDeviceProcAddr(dev, "vkDestroyDevice"))(dev, NULL);
    check("fences left", made - freed, 0, 0);
    check("fence misuse", misuse, 0, 0);
    printf("%s\n", fails ? "FAILED" : "PASSED");
    return fails != 0;
}

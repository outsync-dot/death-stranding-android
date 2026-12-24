/*
 * hp_fsr4.c - FSR 4 Lite in place of the game's FSR 2 (Death Stranding, W64_FSR4=1).
 *
 * The game has FSR 2 built in and calls ffxFsr2ContextDispatch once a frame. runtime/src/zzz_ds_compat.c points that
 * call here. The same inputs (colour, depth, motion, jitter) go to libmlr_fsr4lite.so (third_party/fsr4lite, GPL-3.0,
 * opened with dlopen), which records its passes into the game's own command list through vkd3d-proton's Vulkan interop.
 * Returns 0 whenever it cannot run (still being built, missing driver feature, unexpected input): the caller then runs
 * the game's FSR 2 for that frame, as without this file.
 */
#define COBJMACROS
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vkd3d.h>
#include <vkd3d_dxgi.h>
#include <vkd3d_device_vkd3d_ext.h>

void w64_log(const char *fmt, ...);
PFN_vkGetInstanceProcAddr hp_d3d12_gipa(void);

/* third_party/fsr4lite/fsr4lite_bridge.h; keep in step */
typedef struct { PFN_vkGetInstanceProcAddr gipa; VkInstance instance; VkPhysicalDevice physical; VkDevice device;
                 VkPipelineCache cache; uint32_t float16, int_dot, compute_derivatives, android_buffers; } F4Device;
typedef struct { VkImage image; VkImageView view; VkFormat format; VkImageLayout layout; } F4Image;
typedef struct { F4Image color, depth, motion, output, exposure; uint32_t output_storage, render_w, render_h, out_w, out_h;
                 float jitter_x, jitter_y, mv_scale_x, mv_scale_y, pre_exposure; uint32_t reset, auto_exposure, npu; } F4Frame;
typedef struct { uint32_t npu, gpu_us, npu_us; const char *reason; } F4Result;

/* The game's FfxFsr2DispatchDescription (FSR 2.0, x64), as ds.exe 0x141d3c2f0 fills it. */
typedef struct { void *resource; uint32_t type, format, width, height, depth, mips, flags, state; uint64_t data, param; } FfxRes;
typedef struct { void *cmd; FfxRes color, depth, motion, exposure, reactive, transparency, output; float jitter[2], mv_scale[2];
                 uint32_t render_w, render_h; uint8_t sharpen; float sharpness, frame_ms, pre_exposure; uint8_t reset;
                 float znear, zfar, fov; } FfxDispatch;
_Static_assert(sizeof(FfxRes) == 0x38 && offsetof(FfxDispatch, output) == 0x158 && offsetof(FfxDispatch, jitter) == 0x190 &&
               offsetof(FfxDispatch, render_w) == 0x1a0 && offsetof(FfxDispatch, pre_exposure) == 0x1b4 &&
               offsetof(FfxDispatch, reset) == 0x1b8, "FSR 2 dispatch layout");

static void *(*p_create)(const F4Device *, uint32_t, uint32_t, int, const char *);
static int (*p_ready)(const void *);
static const char *(*p_reason)(const void *);
static int (*p_record)(void *, VkCommandBuffer, const F4Frame *, F4Result *);
static void (*p_destroy)(void *);

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static ID3D12DXVKInteropDevice1 *g_interop;
static F4Device g_dev;
static PFN_vkCreateImageView p_view;
static PFN_vkDestroyImageView p_unview;
static int g_init;                 /* 0 = not tried, 1 = usable, -1 = no */
static void *g_ctx, *g_old;        /* engine for g_w x g_h; the one before it, until the GPU is done with it */
static uint32_t g_w, g_h, g_old_at;
static int g_state;                /* 0 = none, 1 = being built, 2 = ready, -1 = failed (atomic) */
static uint32_t g_frame, g_done;
static int g_was_off = 1;          /* the last frame was not ours: the history is stale */

/* Views by resource. Each entry holds a reference, so a freed image cannot be mistaken for a new one. */
typedef struct { ID3D12Resource *res; VkImage image; VkImageView view; VkFormat format; uint32_t used; } View;
static View g_views[24];

static void f4_log(int prio, const char *tag, const char *msg) { (void)tag; w64_log("[fsr4]%s %s", prio >= 6 ? " error:" : "", msg); }

static int init(ID3D12GraphicsCommandList *cl)
{
    void *lib = dlopen("libmlr_fsr4lite.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { w64_log("[fsr4] library does not load: %s", dlerror()); return 0; }
    void (*set_log)(void (*)(int, const char *, const char *)) = (void *)dlsym(lib, "fsr4l_set_log");
    p_create = (void *)dlsym(lib, "fsr4l_create"); p_ready = (void *)dlsym(lib, "fsr4l_ready");
    p_reason = (void *)dlsym(lib, "fsr4l_reason"); p_record = (void *)dlsym(lib, "fsr4l_record");
    p_destroy = (void *)dlsym(lib, "fsr4l_destroy");
    if (!set_log || !p_create || !p_ready || !p_reason || !p_record || !p_destroy) { w64_log("[fsr4] library lacks a function"); return 0; }
    set_log(f4_log);

    ID3D12Device *d = NULL;
    if (FAILED(ID3D12GraphicsCommandList_GetDevice(cl, &IID_ID3D12Device, (void **)&d)) || !d) return 0;
    HRESULT hr = ID3D12Device_QueryInterface(d, &IID_ID3D12DXVKInteropDevice1, (void **)&g_interop);
    ID3D12Device_Release(d);
    if (FAILED(hr) || !g_interop) { w64_log("[fsr4] no Vulkan interop (%#x)", (unsigned)hr); return 0; }
    g_dev.gipa = hp_d3d12_gipa();
    ID3D12DXVKInteropDevice1_GetVulkanHandles(g_interop, &g_dev.instance, &g_dev.physical, &g_dev.device);
    const VkPhysicalDeviceFeatures2 *f = NULL;
    ID3D12DXVKInteropDevice1_GetDeviceFeatures(g_interop, &f);
    for (const VkBaseInStructure *s = (const void *)f; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
            g_dev.float16 = ((const VkPhysicalDeviceVulkan12Features *)s)->shaderFloat16;
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
            g_dev.int_dot = ((const VkPhysicalDeviceVulkan13Features *)s)->shaderIntegerDotProduct;
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR)
            g_dev.compute_derivatives = ((const VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR *)s)->computeDerivativeGroupQuads;
    }
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)g_dev.gipa(g_dev.instance, "vkGetDeviceProcAddr");
    if (!gdpa) return 0;
    p_view = (PFN_vkCreateImageView)gdpa(g_dev.device, "vkCreateImageView");
    p_unview = (PFN_vkDestroyImageView)gdpa(g_dev.device, "vkDestroyImageView");
    w64_log("[fsr4] float16 %u, integer dot product %u, compute derivatives %u", g_dev.float16, g_dev.int_dot, g_dev.compute_derivatives);
    return p_view && p_unview;
}

static void *build(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "fsr4_build");
    setpriority(PRIO_PROCESS, (id_t)gettid(), 5);   /* the game goes first */
    void *c = p_create(&g_dev, g_w, g_h, 1 /* the game's depth is reversed */, "");
    if (!p_ready(c)) {
        w64_log("[fsr4] cannot run at %ux%u: %s; FSR 2 stays", g_w, g_h, p_reason(c));
        if (c) p_destroy(c);
        __atomic_store_n(&g_state, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    g_ctx = c;
    w64_log("[fsr4] ready for %ux%u", g_w, g_h);
    __atomic_store_n(&g_state, 2, __ATOMIC_RELEASE);
    return NULL;
}

/* A typeless resource has no format of its own to view it with. */
static VkFormat view_format(uint32_t dxgi, VkFormat vk)
{
    switch (dxgi) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS: return VK_FORMAT_R16G16_SFLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return vk;
    }
}
static int is_depth(VkFormat f) { return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT && f != VK_FORMAT_S8_UINT; }

static int image(const FfxRes *r, F4Image *out)
{
    ID3D12Resource *res = r->resource;
    UINT64 h = 0, off = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    if (!res || FAILED(ID3D12DXVKInteropDevice1_GetVulkanResourceInfo1(g_interop, res, &h, &off, &fmt)) || !h || !fmt) return 0;
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(res);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1) return 0;
    out->image = (VkImage)(uintptr_t)h;
    out->format = view_format((uint32_t)desc.Format, fmt);
    /* FSR 2 is called with every texture in the compute-read state and leaves it there */
    ID3D12DXVKInteropDevice1_GetVulkanImageLayout(g_interop, res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &out->layout);
    View *slot = NULL;
    for (int i = 0; i < 24; i++) {
        View *v = &g_views[i];
        if (v->res == res && v->image == out->image) { v->used = g_frame; out->view = v->view; return 1; }
        if (!v->res) { slot = v; break; }
        if (!slot || v->used < slot->used) slot = v;
    }
    if (slot->res) {
        if (g_frame - slot->used < 8) return 0;     /* still in flight; cannot happen with four images a frame */
        p_unview(g_dev.device, slot->view, NULL);
        ID3D12Resource_Release(slot->res);
        memset(slot, 0, sizeof *slot);
    }
    VkImageViewCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = out->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = out->format,
        .subresourceRange = { is_depth(out->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkImageView view = VK_NULL_HANDLE;
    if (p_view(g_dev.device, &ci, NULL, &view) != VK_SUCCESS) return 0;
    ID3D12Resource_AddRef(res);
    *slot = (View){ res, out->image, view, out->format, g_frame };
    out->view = view;
    w64_log("[fsr4] image %ux%u: DXGI format %u, Vulkan format %d, layout %d, flags %#x", (unsigned)desc.Width, desc.Height,
            (unsigned)desc.Format, (int)out->format, (int)out->layout, (unsigned)desc.Flags);
    return 1;
}

/* Views nobody used for a while: let go of the game's textures (a new resolution, a menu). */
static void sweep(void)
{
    for (int i = 0; i < 24; i++) {
        View *v = &g_views[i];
        if (!v->res || g_frame - v->used < 300) continue;
        p_unview(g_dev.device, v->view, NULL);
        ID3D12Resource_Release(v->res);
        View *last = v;
        for (int k = i + 1; k < 24 && g_views[k].res; k++) last = &g_views[k];
        *v = *last;
        memset(last, 0, sizeof *last);
        i--;
    }
    if (g_old && g_frame - g_old_at > 300) { p_destroy(g_old); g_old = NULL; }
}

static int dispatch(const FfxDispatch *d)
{
    ID3D12GraphicsCommandList *cl = d->cmd;
    g_frame++;
    if (!g_init) g_init = init(cl) ? 1 : -1;
    if (g_init < 0) return 0;
    sweep();
    uint32_t w = d->output.width, h = d->output.height;
    int st = __atomic_load_n(&g_state, __ATOMIC_ACQUIRE);
    if (st == 1) return 0;
    if (w != g_w || h != g_h) {
        if (g_old || !w || !h) return 0;
        g_old = g_ctx; g_old_at = g_frame; g_ctx = NULL;
        g_w = w; g_h = h;
        __atomic_store_n(&g_state, 1, __ATOMIC_RELEASE);
        pthread_t t;
        if (pthread_create(&t, NULL, build, NULL)) { __atomic_store_n(&g_state, -1, __ATOMIC_RELEASE); return 0; }
        pthread_detach(t);
        return 0;
    }
    if (st != 2) return 0;

    F4Frame f;
    memset(&f, 0, sizeof f);
    if (!image(&d->color, &f.color) || !image(&d->depth, &f.depth) || !image(&d->motion, &f.motion) || !image(&d->output, &f.output)) {
        static int once;
        if (!once++) w64_log("[fsr4] an input cannot be read; FSR 2 stays");
        return 0;
    }
    f.output_storage = 1;                          /* FSR 2 writes it as a UAV too */
    f.render_w = d->render_w; f.render_h = d->render_h; f.out_w = w; f.out_h = h;
    f.jitter_x = d->jitter[0]; f.jitter_y = d->jitter[1];
    f.mv_scale_x = d->mv_scale[0]; f.mv_scale_y = d->mv_scale[1];
    f.pre_exposure = d->pre_exposure;
    f.reset = d->reset || g_was_off;
    f.auto_exposure = 1;                           /* the flag the game creates its FSR 2 context with */

    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (FAILED(ID3D12DXVKInteropDevice1_BeginVkCommandBufferInterop(g_interop, (ID3D12CommandList *)cl, &cb)) || !cb) return 0;
    F4Result r;
    memset(&r, 0, sizeof r);
    int ok = p_record(g_ctx, cb, &f, &r);
    ID3D12DXVKInteropDevice1_EndVkCommandBufferInterop(g_interop, (ID3D12CommandList *)cl);
    if (!ok) {
        static int n;
        if (n++ < 5) w64_log("[fsr4] frame not recorded: %s", r.reason ? r.reason : "?");
        return 0;
    }
    if (g_done++ % 600 == 0 || g_done == 60)
        w64_log("[fsr4] frame %u: %ux%u -> %ux%u, GPU %u us, jitter %.3f %.3f, motion scale %.1f %.1f, pre-exposure %.3f", g_done,
                f.render_w, f.render_h, w, h, r.gpu_us, f.jitter_x, f.jitter_y, f.mv_scale_x, f.mv_scale_y, f.pre_exposure);
    return 1;
}

int hp_fsr4_dispatch(const void *desc)
{
    if (!desc || !((const FfxDispatch *)desc)->cmd) return 0;
    pthread_mutex_lock(&g_mu);
    int ok = dispatch(desc);
    g_was_off = !ok;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

/*
 * hp_d3d12.c - Direct3D 12 for the recompiled 64-bit guest, backed by vkd3d-proton (native).
 *
 * Same model as gfx/hp_d3d11.cpp: no wrapper objects. The guest is identity-mapped and gets
 * vkd3d-proton's own COM pointers; runtime/src/native_call.c forwards its vtable calls with
 * integer arguments mapped positionally. That works for D3D12 because
 *   - vkd3d-proton's headers force WIDL_EXPLICIT_AGGREGATE_RETURNS, so methods returning a
 *     struct (GetDesc, GetCPUDescriptorHandleForHeapStart, GetResourceAllocationInfo, ...)
 *     take the result pointer as the argument after `this`, exactly like the MSVC ABI;
 *   - descriptor handles passed by value are 8 bytes: integer class in both ABIs;
 *   - WCHAR is 16-bit in vkd3d-proton native, as on Windows.
 * Methods with float arguments are found here (hp_d3d12_classify) and called by native_call.c.
 *
 * Built only for the Death Stranding profile (W64_GAME_DS); see gfx/vkd3d/prepare.py.
 */
#define COBJMACROS
#include <stdint.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stddef.h>
#include <vkd3d.h>
#include <vkd3d_dxgi.h>

void w64_log(const char *fmt, ...);
extern char w64_userdir[1024];

/* progress counters for the shader overlay (hooks patched into vkd3d by gfx/vkd3d/prepare.py) */
static uint64_t g_stat_pso, g_stat_rt;
uint64_t hp_d3d12_clear_rtv_fn, hp_d3d12_draw_fn, hp_d3d12_draw_idx_fn;
/* more command-list / device entry points for the frame log (native_call.c, HP_D3D12_FRAMELOG) */
uint64_t hp_d3d12_fn_setpso, hp_d3d12_fn_omset, hp_d3d12_fn_dispatch, hp_d3d12_fn_barrier, hp_d3d12_fn_copytex,
         hp_d3d12_fn_copyres, hp_d3d12_fn_creatertv, hp_d3d12_fn_clearuav_f, hp_d3d12_fn_clearuav_u, hp_d3d12_fn_execind,
         hp_d3d12_fn_g32c, hp_d3d12_fn_g32cs, hp_d3d12_fn_gcbv, hp_d3d12_fn_gtable, hp_d3d12_fn_c32cs, hp_d3d12_fn_ctable, hp_d3d12_fn_ccbv, hp_d3d12_fn_grs, hp_d3d12_fn_cgps, hp_d3d12_fn_cps, hp_d3d12_fn_fence_seoc, hp_d3d12_fn_fence_done, hp_d3d12_fn_createheap,
         hp_d3d12_fn_ccr[4];
void hp_vkd3d_stat(int what)
{
    uint64_t n = __atomic_add_fetch(what ? &g_stat_rt : &g_stat_pso, 1, __ATOMIC_RELAXED);
    if (!what && n % 1000 == 0) w64_log("[shaders] %llu pipelines created", (unsigned long long)n);
    if (what && n == 1) w64_log("[shaders] first render-target bind after %llu pipelines", (unsigned long long)g_stat_pso);
}
void hp_d3d12_stats(uint64_t *pso, uint64_t *rt)
{
    *pso = __atomic_load_n(&g_stat_pso, __ATOMIC_RELAXED);
    *rt = __atomic_load_n(&g_stat_rt, __ATOMIC_RELAXED);
}
void w64_sem_release(uint64_t h);

/* ---- guest Win32 handles signalled by vkd3d-proton (gfx/vkd3d/prepare.py) ---- */
void hp_vkd3d_event_set(HANDLE h) { w64_sem_release((uint64_t)(uintptr_t)h); }
uint64_t w64_sem_create(int32_t initial, int32_t max);
int w64_sem_waiters(uint64_t h);
int hp_vkd3d_sem_waiters(HANDLE h) { return w64_sem_waiters((uint64_t)(uintptr_t)h); }   /* game threads waiting on it */
HANDLE hp_vkd3d_sem_create(UINT initial) { return (HANDLE)(uintptr_t)w64_sem_create((int32_t)initial, 16); }
void hp_vkd3d_sem_release(HANDLE h, UINT count)
{
    while (count--) w64_sem_release((uint64_t)(uintptr_t)h);
}

/* ---- instance / device ---- */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct vkd3d_instance *g_instance;

#ifdef __ANDROID__
static const char *const g_inst_ext[] = { "VK_KHR_surface", "VK_KHR_android_surface",
    "VK_KHR_get_surface_capabilities2", "VK_KHR_surface_maintenance1", "VK_EXT_surface_maintenance1" };
#else
static const char *const g_inst_ext[] = { "VK_KHR_surface", "VK_KHR_xlib_surface",
    "VK_KHR_get_surface_capabilities2", "VK_KHR_surface_maintenance1", "VK_EXT_surface_maintenance1" };
#endif
static const char *const g_dev_ext[] = { "VK_KHR_swapchain" };

/* Vulkan entry point: the system loader, or on Android the driver vk_driver.cpp selected
 * (the same one it hands to DXVK through dxvkAndroidSetInstanceProcAddr). */
extern VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name);
static PFN_vkGetInstanceProcAddr g_gipa;
void hp_d3d12_set_instance_proc_addr(void *entry) { if (entry) g_gipa = (PFN_vkGetInstanceProcAddr)entry; }
static PFN_vkGetInstanceProcAddr hp_vk_get_instance_proc_addr(void) { return g_gipa ? g_gipa : vkGetInstanceProcAddr; }
PFN_vkGetInstanceProcAddr hp_d3d12_gipa(void) { return hp_vk_get_instance_proc_addr(); }

static HRESULT instance_get(struct vkd3d_instance **out)
{
    HRESULT hr = S_OK;
    pthread_mutex_lock(&g_mu);
    if (!g_instance) {
        /* Decima asks for feature level 12_0. vkd3d-proton grants 12_0 only with tiled resources
         * tier 2 (sparse residency), which Lavapipe and Turnip (Adreno) do not have. Report 12_0
         * anyway unless the user sets VKD3D_FEATURE_LEVEL: a game that really uses tiled
         * resources will then fail at CreateReservedResource, not at device creation. */
        setenv("VKD3D_FEATURE_LEVEL", "12_0", 0);
#ifdef __ANDROID__
        /* stderr is not visible on Android: send vkd3d's messages to a file in the user directory */
        if (!getenv("VKD3D_LOG_FILE") && w64_userdir[0]) {
            char lf[1100];
            snprintf(lf, sizeof lf, "%s/vkd3d.log", w64_userdir);
            setenv("VKD3D_LOG_FILE", lf, 0);
            setenv("VKD3D_DEBUG", "warn", 0);
        }
        /* vkd3d's pipeline cache defaults to the working directory, which an app cannot write:
         * keep it in the user directory so compiled pipelines survive between launches */
        if (!getenv("VKD3D_SHADER_CACHE_PATH") && w64_userdir[0]) {
            char cp[1100];
            snprintf(cp, sizeof cp, "%s/vkd3d_cache", w64_userdir);
            mkdir(cp, 0755);
            setenv("VKD3D_SHADER_CACHE_PATH", cp, 0);
        }
#endif
        w64_log("[d3d12] VKD3D_FEATURE_LEVEL=%s", getenv("VKD3D_FEATURE_LEVEL"));
        struct vkd3d_instance_create_info ci;
        memset(&ci, 0, sizeof ci);
        ci.pfn_vkGetInstanceProcAddr = hp_vk_get_instance_proc_addr();
        ci.optional_instance_extensions = g_inst_ext;
        ci.optional_instance_extension_count = sizeof g_inst_ext / sizeof g_inst_ext[0];
        hr = vkd3d_create_instance(&ci, &g_instance);
        w64_log("[d3d12] vkd3d_create_instance -> %#x", (unsigned)hr);
    }
    if (g_instance) vkd3d_instance_incref(g_instance);
    *out = g_instance;
    pthread_mutex_unlock(&g_mu);
    return hr;
}

static VkPhysicalDevice pick_physical_device(struct vkd3d_instance *inst)
{
    VkInstance vi = vkd3d_instance_get_vk_instance(inst);
    PFN_vkGetInstanceProcAddr gipa = hp_vk_get_instance_proc_addr();
    PFN_vkEnumeratePhysicalDevices enum_pd = (PFN_vkEnumeratePhysicalDevices)gipa(vi, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties props = (PFN_vkGetPhysicalDeviceProperties)gipa(vi, "vkGetPhysicalDeviceProperties");
    VkPhysicalDevice pds[8];
    uint32_t n = 8;
    if (!enum_pd || enum_pd(vi, &n, pds) < 0 || !n) return VK_NULL_HANDLE;
    /* HP_D3D12_GPU=<index> overrides; default: the first device (one GPU on phones). */
    const char *e = getenv("HP_D3D12_GPU");
    uint32_t pick = e && *e ? (uint32_t)atoi(e) : 0;
    if (pick >= n) pick = 0;
    for (uint32_t i = 0; i < n && props; i++) {
        VkPhysicalDeviceProperties p;
        props(pds[i], &p);
        w64_log("[d3d12] VkPhysicalDevice %u: %s (Vulkan %u.%u)%s", i, p.deviceName,
                VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), i == pick ? " <-" : "");
    }
    return pds[pick];
}

/* D3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL, REFIID, void **device) */
int32_t hp_d3d12_create_device(void *adapter, uint32_t level, const void *riid, void **out)
{
    struct vkd3d_instance *inst = NULL;
    HRESULT hr = instance_get(&inst);
    if (FAILED(hr) || !inst) return hr ? hr : E_FAIL;

    struct vkd3d_device_create_info ci;
    memset(&ci, 0, sizeof ci);
    ci.minimum_feature_level = (D3D_FEATURE_LEVEL)level;
    ci.instance = inst;
    ci.vk_physical_device = pick_physical_device(inst);
    ci.optional_device_extensions = g_dev_ext;
    ci.optional_device_extension_count = sizeof g_dev_ext / sizeof g_dev_ext[0];
    ci.parent = (IUnknown *)adapter;   /* DXVK's IDXGIAdapter (native object) or NULL */
    if (adapter) {
        /* The adapter is DXVK native's: its DXGI_ADAPTER_DESC has 4-byte WCHARs (Description[128]
         * = 512 bytes), so the LUID sits at 512 + 4*4 + 3*8 = 552, not where vkd3d's 2-byte layout
         * puts it. Call GetDesc (IDXGIAdapter vtable slot 8) into a large buffer. */
        IUnknown *a = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface((IUnknown *)adapter, &IID_IDXGIAdapter, (void **)&a)) && a) {
            uint8_t desc[1024];
            memset(desc, 0, sizeof desc);
            HRESULT (STDMETHODCALLTYPE *get_desc)(IUnknown *, void *) =
                (HRESULT (STDMETHODCALLTYPE *)(IUnknown *, void *))(*(void ***)a)[8];
            if (SUCCEEDED(get_desc(a, desc))) memcpy(&ci.adapter_luid, desc + 552, sizeof ci.adapter_luid);
            IUnknown_Release(a);
        }
    }
    if (!ci.vk_physical_device) {
        vkd3d_instance_decref(inst);
        w64_log("[d3d12] no Vulkan device");
        return DXGI_ERROR_UNSUPPORTED;
    }
    void *dev = NULL;
    hr = vkd3d_create_device(&ci, (REFIID)riid, out ? &dev : NULL);
    vkd3d_instance_decref(inst);
    w64_log("[d3d12] D3D12CreateDevice(adapter %p, level %#x, out %p) -> %#x device %p", adapter, level, (void *)out,
            (unsigned)hr, dev);
    if (out) *out = SUCCEEDED(hr) ? dev : NULL;
    /* debug: remember the command list's ClearRenderTargetView entry point (native_call.c can
     * then recolour clears: HP_D3D12_CLEAR_MAGENTA=1 tells "presentation broken" from "content black") */
    if (SUCCEEDED(hr) && dev && !hp_d3d12_clear_rtv_fn) {
        ID3D12Device *d = dev;
        ID3D12CommandAllocator *al = NULL;
        ID3D12GraphicsCommandList *cl = NULL;
        if (SUCCEEDED(ID3D12Device_CreateCommandAllocator(d, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&al)) &&
            SUCCEEDED(ID3D12Device_CreateCommandList(d, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl))) {
            hp_d3d12_clear_rtv_fn = (uint64_t)(uintptr_t)cl->lpVtbl->ClearRenderTargetView;
            hp_d3d12_draw_fn = (uint64_t)(uintptr_t)cl->lpVtbl->DrawInstanced;
            hp_d3d12_draw_idx_fn = (uint64_t)(uintptr_t)cl->lpVtbl->DrawIndexedInstanced;
            hp_d3d12_fn_setpso = (uint64_t)(uintptr_t)cl->lpVtbl->SetPipelineState;
            hp_d3d12_fn_omset = (uint64_t)(uintptr_t)cl->lpVtbl->OMSetRenderTargets;
            hp_d3d12_fn_dispatch = (uint64_t)(uintptr_t)cl->lpVtbl->Dispatch;
            hp_d3d12_fn_barrier = (uint64_t)(uintptr_t)cl->lpVtbl->ResourceBarrier;
            hp_d3d12_fn_copytex = (uint64_t)(uintptr_t)cl->lpVtbl->CopyTextureRegion;
            hp_d3d12_fn_copyres = (uint64_t)(uintptr_t)cl->lpVtbl->CopyResource;
            hp_d3d12_fn_clearuav_f = (uint64_t)(uintptr_t)cl->lpVtbl->ClearUnorderedAccessViewFloat;
            hp_d3d12_fn_clearuav_u = (uint64_t)(uintptr_t)cl->lpVtbl->ClearUnorderedAccessViewUint;
            hp_d3d12_fn_execind = (uint64_t)(uintptr_t)cl->lpVtbl->ExecuteIndirect;
            hp_d3d12_fn_creatertv = (uint64_t)(uintptr_t)d->lpVtbl->CreateRenderTargetView;
            hp_d3d12_fn_cgps = (uint64_t)(uintptr_t)d->lpVtbl->CreateGraphicsPipelineState;
            hp_d3d12_fn_createheap = (uint64_t)(uintptr_t)d->lpVtbl->CreateHeap;
            {
                ID3D12Fence *fe = NULL;
                if (SUCCEEDED(ID3D12Device_CreateFence(d, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fe)) && fe) {
                    hp_d3d12_fn_fence_seoc = (uint64_t)(uintptr_t)fe->lpVtbl->SetEventOnCompletion;
                    hp_d3d12_fn_fence_done = (uint64_t)(uintptr_t)fe->lpVtbl->GetCompletedValue;
                    ID3D12Fence_Release(fe);
                }
            }
            /* CreateCommittedResource and its Device4/8/10 variants: all take (this, heap props, heap
             * flags, desc, ...) with the resource desc's leading fields in the same layout. */
            hp_d3d12_fn_ccr[0] = (uint64_t)(uintptr_t)d->lpVtbl->CreateCommittedResource;
            {
                ID3D12Device4 *d4 = NULL; ID3D12Device8 *d8 = NULL; ID3D12Device10 *d10 = NULL;
                if (SUCCEEDED(ID3D12Device_QueryInterface(d, &IID_ID3D12Device4, (void **)&d4)) && d4) {
                    hp_d3d12_fn_ccr[1] = (uint64_t)(uintptr_t)d4->lpVtbl->CreateCommittedResource1;
                    ID3D12Device4_Release(d4);
                }
                if (SUCCEEDED(ID3D12Device_QueryInterface(d, &IID_ID3D12Device8, (void **)&d8)) && d8) {
                    hp_d3d12_fn_ccr[2] = (uint64_t)(uintptr_t)d8->lpVtbl->CreateCommittedResource2;
                    ID3D12Device8_Release(d8);
                }
                if (SUCCEEDED(ID3D12Device_QueryInterface(d, &IID_ID3D12Device10, (void **)&d10)) && d10) {
                    hp_d3d12_fn_ccr[3] = (uint64_t)(uintptr_t)d10->lpVtbl->CreateCommittedResource3;
                    ID3D12Device10_Release(d10);
                }
            }
            {   /* ID3D12Device2::CreatePipelineState (stream description) */
                ID3D12Device2 *d2 = NULL;
                if (SUCCEEDED(ID3D12Device_QueryInterface(d, &IID_ID3D12Device2, (void **)&d2)) && d2) {
                    hp_d3d12_fn_cps = (uint64_t)(uintptr_t)d2->lpVtbl->CreatePipelineState;
                    ID3D12Device2_Release(d2);
                }
            }
            hp_d3d12_fn_g32c = (uint64_t)(uintptr_t)cl->lpVtbl->SetGraphicsRoot32BitConstant;
            hp_d3d12_fn_g32cs = (uint64_t)(uintptr_t)cl->lpVtbl->SetGraphicsRoot32BitConstants;
            hp_d3d12_fn_gcbv = (uint64_t)(uintptr_t)cl->lpVtbl->SetGraphicsRootConstantBufferView;
            hp_d3d12_fn_gtable = (uint64_t)(uintptr_t)cl->lpVtbl->SetGraphicsRootDescriptorTable;
            hp_d3d12_fn_c32cs = (uint64_t)(uintptr_t)cl->lpVtbl->SetComputeRoot32BitConstants;
            hp_d3d12_fn_ctable = (uint64_t)(uintptr_t)cl->lpVtbl->SetComputeRootDescriptorTable;
            hp_d3d12_fn_ccbv = (uint64_t)(uintptr_t)cl->lpVtbl->SetComputeRootConstantBufferView;
            hp_d3d12_fn_grs = (uint64_t)(uintptr_t)cl->lpVtbl->SetGraphicsRootSignature;
            ID3D12GraphicsCommandList_Close(cl);
        }
        if (cl) ID3D12GraphicsCommandList_Release(cl);
        if (al) ID3D12CommandAllocator_Release(al);
    }
    return hr;
}

/* HP_D3D12_RSLOG=1: log each root signature the game serializes (v1.0 layout) */
static void rs_log(const D3D12_ROOT_SIGNATURE_DESC *d)
{
    static int on = -1;
    if (on < 0) on = getenv("HP_D3D12_RSLOG") != NULL;
    if (!on || !d) return;
    static const char *rt[] = {"SRV", "UAV", "CBV", "SMP"};
    char buf[4096]; size_t o = 0;
    o += snprintf(buf + o, sizeof buf - o, "[d3d12] root sig %u params, %u static samplers, flags %#x:",
                  d->NumParameters, d->NumStaticSamplers, d->Flags);
    for (UINT i = 0; i < d->NumParameters && o < sizeof buf - 64; i++) {
        const D3D12_ROOT_PARAMETER *p = &d->pParameters[i];
        switch (p->ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            o += snprintf(buf + o, sizeof buf - o, " [table vis%u", p->ShaderVisibility);
            for (UINT r = 0; r < p->DescriptorTable.NumDescriptorRanges && o < sizeof buf - 64; r++) {
                const D3D12_DESCRIPTOR_RANGE *g = &p->DescriptorTable.pDescriptorRanges[r];
                o += snprintf(buf + o, sizeof buf - o, " %s%u+%d@s%u", g->RangeType < 4 ? rt[g->RangeType] : "?",
                              g->BaseShaderRegister, (int)g->NumDescriptors, g->RegisterSpace);
            }
            o += snprintf(buf + o, sizeof buf - o, "]");
            break;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            o += snprintf(buf + o, sizeof buf - o, " [const b%u@s%u x%u vis%u]", p->Constants.ShaderRegister,
                          p->Constants.RegisterSpace, p->Constants.Num32BitValues, p->ShaderVisibility);
            break;
        default:
            o += snprintf(buf + o, sizeof buf - o, " [root %s %u@s%u vis%u]",
                          p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ? "CBV" :
                          p->ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? "SRV" : "UAV",
                          p->Descriptor.ShaderRegister, p->Descriptor.RegisterSpace, p->ShaderVisibility);
        }
    }
    w64_log("%s", buf);
}

int32_t hp_d3d12_serialize_root_signature(const void *desc, uint32_t version, void **blob, void **error_blob)
{
    rs_log((const D3D12_ROOT_SIGNATURE_DESC *)desc);
    return vkd3d_serialize_root_signature((const D3D12_ROOT_SIGNATURE_DESC *)desc, (D3D_ROOT_SIGNATURE_VERSION)version,
                                          (ID3DBlob **)blob, (ID3DBlob **)error_blob);
}
int32_t hp_d3d12_serialize_versioned_root_signature(const void *desc, void **blob, void **error_blob)
{
    return vkd3d_serialize_versioned_root_signature((const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *)desc,
                                                    (ID3DBlob **)blob, (ID3DBlob **)error_blob);
}
int32_t hp_d3d12_create_root_signature_deserializer(const void *data, uint64_t size, const void *riid, void **out)
{
    return vkd3d_create_root_signature_deserializer(data, (SIZE_T)size, (REFIID)riid, out);
}
int32_t hp_d3d12_create_versioned_root_signature_deserializer(const void *data, uint64_t size, const void *riid, void **out)
{
    return vkd3d_create_versioned_root_signature_deserializer(data, (SIZE_T)size, (REFIID)riid, out);
}

/* ---- methods the generic forwarding cannot call (float arguments) ---- */
enum { NK_D12_CLEAR_DSV = 100, NK_D12_DEPTH_BOUNDS = 101 };

#define SLOT(vtbl_type, method) ((int)(offsetof(vtbl_type, method) / sizeof(void *)))

int hp_d3d12_classify(void *self, uint64_t fn)
{
    IUnknown *u = (IUnknown *)self;
    void **vt = *(void ***)self;
    const int s_clear = SLOT(ID3D12GraphicsCommandListVtbl, ClearDepthStencilView);
    const int s_bounds = SLOT(ID3D12GraphicsCommandList1Vtbl, OMSetDepthBounds);
    if ((uint64_t)(uintptr_t)vt[s_clear] != fn && (uint64_t)(uintptr_t)vt[s_bounds] != fn) return 0;
    void *p = NULL;
    if (FAILED(IUnknown_QueryInterface(u, &IID_ID3D12GraphicsCommandList, &p)) || !p) return 0;
    IUnknown_Release((IUnknown *)p);
    if (p != self) return 0;
    if ((uint64_t)(uintptr_t)vt[s_clear] == fn) return NK_D12_CLEAR_DSV;
    void *p1 = NULL;
    if (SUCCEEDED(IUnknown_QueryInterface(u, &IID_ID3D12GraphicsCommandList1, &p1)) && p1) {
        IUnknown_Release((IUnknown *)p1);
        if (p1 == self && (uint64_t)(uintptr_t)vt[s_bounds] == fn) return NK_D12_DEPTH_BOUNDS;
    }
    return 0;
}

/* (this, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS, FLOAT depth, UINT8 stencil, UINT n, const D3D12_RECT *) */
void hp_d3d12_clear_dsv(uint64_t fn, void *self, uint64_t dsv, uint32_t flags, float depth, uint8_t stencil, uint32_t n,
                        const void *rects)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    h.ptr = (SIZE_T)dsv;
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList *, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8,
                                 UINT, const D3D12_RECT *))(uintptr_t)fn)((ID3D12GraphicsCommandList *)self, h,
                                                                           (D3D12_CLEAR_FLAGS)flags, depth, stencil, n,
                                                                           (const D3D12_RECT *)rects);
}
void hp_d3d12_depth_bounds(uint64_t fn, void *self, float lo, float hi)
{
    ((void (STDMETHODCALLTYPE *)(ID3D12GraphicsCommandList1 *, FLOAT, FLOAT))(uintptr_t)fn)((ID3D12GraphicsCommandList1 *)self,
                                                                                         lo, hi);
}

#ifdef __ANDROID__
/* Death Stranding sizes its GPU memory pools from the video memory DXGI reports (adapter
 * DedicatedVideoMemory and QueryVideoMemoryInfo budget). On a unified-memory phone DXVK reports
 * most of RAM (capped at 8 GB), the game then reserved ~3.6 GB and Android's low-memory killer
 * stopped it. Report a 2 GB card instead; HP_VRAM_MB overrides. Set before the game asks. */
__attribute__((constructor)) static void hp_ds_vram_default(void)
{
    setenv("HP_VRAM_MB", "2048", 0);
}
#endif

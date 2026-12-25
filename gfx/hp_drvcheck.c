/*
 * hp_drvcheck.c - "Check graphics driver" in the launcher: what the selected Vulkan driver offers, compared with what
 * vkd3d-proton (Direct3D 12) needs, and whether a Direct3D 12 device can be created. Needs no game files.
 *
 * Runs in a process of its own (DriverCheck.java, ":check"), so a driver that crashes takes nothing else down. Every
 * line is flushed at once: after a crash the report ends at the step that failed.
 */
#define COBJMACROS
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <vkd3d.h>
#include <vkd3d_dxgi.h>

PFN_vkGetInstanceProcAddr hp_d3d12_gipa(void);
int32_t hp_d3d12_create_device(void *adapter, uint32_t level, const void *riid, void **out);
int32_t hp_dxgi_create_factory(uint32_t flags, const void *riid, void **out);

static FILE *g_f;
static int g_missing;

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_f, fmt, ap);
    va_end(ap);
    fputc('\n', g_f);
    fflush(g_f);
}

/* need: 2 = Direct3D 12 does not start without it, 1 = expect missing or wrong graphics, 0 = for information */
static void feat(const char *name, int have, int need)
{
    if (!have && need == 2) g_missing++;
    out("  %-44s %s%s", name, have ? "yes" : "NO", have ? "" : need == 2 ? "   <- needed to start" : need == 1 ? "   <- wrong or missing graphics likely" : "");
}

static const char *const g_ext_need[] = {
    "VK_KHR_push_descriptor", "VK_KHR_maintenance5", "VK_EXT_vertex_attribute_divisor", "VK_KHR_swapchain",
};
static const char *const g_ext_info[] = {
    "VK_EXT_robustness2", "VK_KHR_robustness2", "VK_KHR_maintenance6", "VK_EXT_transform_feedback", "VK_EXT_custom_border_color",
    "VK_EXT_depth_clip_enable", "VK_EXT_mutable_descriptor_type", "VK_VALVE_mutable_descriptor_type", "VK_EXT_descriptor_buffer",
    "VK_EXT_extended_dynamic_state3", "VK_EXT_graphics_pipeline_library", "VK_EXT_dynamic_rendering_unused_attachments",
    "VK_EXT_fragment_shader_interlock", "VK_EXT_conditional_rendering", "VK_EXT_memory_budget", "VK_EXT_swapchain_maintenance1",
};

static void device_report(PFN_vkGetInstanceProcAddr gipa, VkInstance vi, VkPhysicalDevice pd)
{
#define P(n) PFN_##n n = (PFN_##n)gipa(vi, #n)
    P(vkGetPhysicalDeviceProperties2);
    P(vkGetPhysicalDeviceFeatures2);
    P(vkGetPhysicalDeviceFormatProperties);
    P(vkGetPhysicalDeviceMemoryProperties);
    P(vkEnumerateDeviceExtensionProperties);
#undef P
    uint32_t n = 0;
    VkExtensionProperties *ex = NULL;
    if (vkEnumerateDeviceExtensionProperties && vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) >= 0 && n
            && (ex = calloc(n, sizeof *ex))) vkEnumerateDeviceExtensionProperties(pd, NULL, &n, ex);
    if (!ex) n = 0;
#define HAS(x) ({ int h_ = 0; for (uint32_t i_ = 0; i_ < n; i_++) if (!strcmp(ex[i_].extensionName, x)) h_ = 1; h_; })

    VkPhysicalDeviceProperties p10;
    PFN_vkGetPhysicalDeviceProperties props1 = (PFN_vkGetPhysicalDeviceProperties)gipa(vi, "vkGetPhysicalDeviceProperties");
    memset(&p10, 0, sizeof p10);
    if (props1) props1(pd, &p10);
    int v12 = p10.apiVersion >= VK_API_VERSION_1_2, v13 = p10.apiVersion >= VK_API_VERSION_1_3;
    out("GPU: %s (vendor %#x, device %#x)", p10.deviceName, p10.vendorID, p10.deviceID);
    out("Vulkan: %u.%u.%u", VK_API_VERSION_MAJOR(p10.apiVersion), VK_API_VERSION_MINOR(p10.apiVersion), VK_API_VERSION_PATCH(p10.apiVersion));
    if (vkGetPhysicalDeviceProperties2 && v12) {
        VkPhysicalDeviceDriverProperties dp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp };
        vkGetPhysicalDeviceProperties2(pd, &p2);
        out("Driver: %s | %s (id %d)", dp.driverName, dp.driverInfo, (int)dp.driverID);
    }
    if (!vkGetPhysicalDeviceFeatures2) { out("no vkGetPhysicalDeviceFeatures2"); free(ex); return; }

    /* only structures the driver knows go into the chain */
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceRobustness2FeaturesEXT rb = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
    VkPhysicalDeviceMaintenance6FeaturesKHR m6 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR };
#define CHAIN(s) ((s).pNext = f2.pNext, f2.pNext = &(s))
    if (v12) { CHAIN(f11); CHAIN(f12); }
    if (v13) CHAIN(f13);
    if (HAS("VK_EXT_robustness2") || HAS("VK_KHR_robustness2")) CHAIN(rb);
    if (HAS("VK_KHR_maintenance5") || p10.apiVersion >= VK_API_VERSION_1_4) CHAIN(m5);
    if (HAS("VK_KHR_maintenance6") || p10.apiVersion >= VK_API_VERSION_1_4) CHAIN(m6);
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    const VkPhysicalDeviceFeatures *f = &f2.features;

    out("\nNeeded by Direct3D 12 (vkd3d-proton):");
    feat("Vulkan 1.3", v13, 2);
    for (size_t i = 0; i < sizeof g_ext_need / sizeof *g_ext_need; i++)
        feat(g_ext_need[i], HAS(g_ext_need[i]) || (p10.apiVersion >= VK_API_VERSION_1_4 && i < 2), 2);
    feat("maintenance5", m5.maintenance5, 2);
    feat("nullDescriptor", rb.nullDescriptor, 2);
    feat("shaderDrawParameters", f11.shaderDrawParameters, 2);
    feat("samplerMirrorClampToEdge", f12.samplerMirrorClampToEdge, 2);
    feat("maintenance6", m6.maintenance6, 1);
    feat("robustBufferAccess2", rb.robustBufferAccess2, 1);
    feat("robustImageAccess2", rb.robustImageAccess2, 1);
    out("\nUsed by the game or by Direct3D 12 feature levels:");
#define F(x, need) feat(#x, f->x, need)
    F(textureCompressionBC, 1);
    F(vertexPipelineStoresAndAtomics, 1); F(fragmentStoresAndAtomics, 1); F(geometryShader, 1); F(tessellationShader, 1);
    F(shaderClipDistance, 1); F(shaderCullDistance, 1); F(multiViewport, 1); F(fillModeNonSolid, 0); F(independentBlend, 1);
    F(dualSrcBlend, 1); F(multiDrawIndirect, 1); F(drawIndirectFirstInstance, 1); F(depthClamp, 1); F(depthBiasClamp, 1);
    F(samplerAnisotropy, 0); F(imageCubeArray, 1); F(shaderInt16, 0); F(shaderInt64, 0); F(logicOp, 0);
    F(shaderStorageImageReadWithoutFormat, 1); F(shaderStorageImageWriteWithoutFormat, 1); F(shaderStorageImageExtendedFormats, 1);
    F(shaderImageGatherExtended, 1); F(occlusionQueryPrecise, 0); F(pipelineStatisticsQuery, 0);
    F(sparseBinding, 0); F(sparseResidencyBuffer, 0); F(sparseResidencyImage2D, 0);
    feat("descriptorIndexing", f12.descriptorIndexing, 1);
    feat("runtimeDescriptorArray", f12.runtimeDescriptorArray, 1);
    feat("bufferDeviceAddress", f12.bufferDeviceAddress, 1);
    feat("timelineSemaphore", f12.timelineSemaphore, 2);
    feat("scalarBlockLayout", f12.scalarBlockLayout, 0);
    feat("shaderFloat16", f12.shaderFloat16, 0);
    feat("dynamicRendering", f13.dynamicRendering, 2);
    feat("synchronization2", f13.synchronization2, 2);
    feat("subgroupSizeControl", f13.subgroupSizeControl, 0);
    feat("shaderDemoteToHelperInvocation", f13.shaderDemoteToHelperInvocation, 0);
    out("\nOther extensions:");
    for (size_t i = 0; i < sizeof g_ext_info / sizeof *g_ext_info; i++) feat(g_ext_info[i], HAS(g_ext_info[i]), 0);

    static const struct { VkFormat f; const char *n; } fm[] = {
        { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "BC1" }, { VK_FORMAT_BC3_UNORM_BLOCK, "BC3" }, { VK_FORMAT_BC4_UNORM_BLOCK, "BC4" },
        { VK_FORMAT_BC5_UNORM_BLOCK, "BC5" }, { VK_FORMAT_BC6H_UFLOAT_BLOCK, "BC6H" }, { VK_FORMAT_BC7_UNORM_BLOCK, "BC7" },
        { VK_FORMAT_ASTC_4x4_UNORM_BLOCK, "ASTC 4x4" }, { VK_FORMAT_EAC_R11G11_UNORM_BLOCK, "EAC RG11" },
        { VK_FORMAT_D24_UNORM_S8_UINT, "D24S8" }, { VK_FORMAT_D32_SFLOAT_S8_UINT, "D32S8" },
        { VK_FORMAT_B10G11R11_UFLOAT_PACK32, "R11G11B10F" }, { VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F" },
    };
    out("\nTexture formats (sampled / render target / storage):");
    for (size_t i = 0; i < sizeof fm / sizeof *fm; i++) {
        VkFormatProperties fp = { 0 };
        vkGetPhysicalDeviceFormatProperties(pd, fm[i].f, &fp);
        VkFormatFeatureFlags o = fp.optimalTilingFeatures;
        out("  %-12s %s / %s / %s", fm[i].n, o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT ? "yes" : "NO",
            o & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? "yes" : "no",
            o & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ? "yes" : "no");
    }
    const VkPhysicalDeviceLimits *l = &p10.limits;
    out("\nLimits: push constants %u, bound sets %u, per-stage sampled images %u, storage buffers %u, storage images %u, "
        "colour attachments %u, uniform range %u, storage offset alignment %u",
        l->maxPushConstantsSize, l->maxBoundDescriptorSets, l->maxPerStageDescriptorSampledImages, l->maxPerStageDescriptorStorageBuffers,
        l->maxPerStageDescriptorStorageImages, l->maxColorAttachments, l->maxUniformBufferRange, (unsigned)l->minStorageBufferOffsetAlignment);
    if (vkGetPhysicalDeviceProperties2 && v13) {
        VkPhysicalDeviceVulkan13Properties v = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &v };
        vkGetPhysicalDeviceProperties2(pd, &p2);
        out("Texel buffer alignment: storage %u%s, uniform %u%s", (unsigned)v.storageTexelBufferOffsetAlignmentBytes,
            v.storageTexelBufferOffsetSingleTexelAlignment ? " (one texel)" : "", (unsigned)v.uniformTexelBufferOffsetAlignmentBytes,
            v.uniformTexelBufferOffsetSingleTexelAlignment ? " (one texel)" : "");
    }
    if (vkGetPhysicalDeviceMemoryProperties) {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pd, &mp);
        for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
            out("Memory heap %u: %llu MB, flags %#x", i, (unsigned long long)(mp.memoryHeaps[i].size >> 20), mp.memoryHeaps[i].flags);
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
            out("Memory type %u: heap %u, flags %#x", i, mp.memoryTypes[i].heapIndex, mp.memoryTypes[i].propertyFlags);
    }
    out("\nAll %u device extensions:", n);
    for (uint32_t i = 0; i < n; i++) out("  %s r.%u", ex[i].extensionName, ex[i].specVersion);
    free(ex);
#undef F
#undef CHAIN
#undef HAS
}

void hp_driver_check(const char *path, const char *gpu, const char *driver)
{
    if (!(g_f = fopen(path, "w"))) return;
    out("GPU found by the app: %s", gpu);
    out("%s", driver);
    PFN_vkGetInstanceProcAddr gipa = hp_d3d12_gipa();
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkInstance vi = NULL;
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ci.pApplicationInfo = &ai;
    int r = create ? (int)create(&ci, NULL, &vi) : -1;
    out("vkCreateInstance: %d", r);
    if (r == 0 && vi) {
        PFN_vkEnumeratePhysicalDevices en = (PFN_vkEnumeratePhysicalDevices)gipa(vi, "vkEnumeratePhysicalDevices");
        PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)gipa(vi, "vkDestroyInstance");
        VkPhysicalDevice pd[4];
        uint32_t n = 4;
        r = en ? (int)en(vi, &n, pd) : -1;
        out("Vulkan devices: %u (result %d)\n", r >= 0 ? n : 0, r);
        for (uint32_t i = 0; r >= 0 && i < n; i++) device_report(gipa, vi, pd[i]);
        if (destroy) destroy(vi, NULL);
    }

    out("\nStep 1, DXGI adapter (DXVK) ...");
    IDXGIFactory1 *fac = NULL;
    IDXGIAdapter1 *ad = NULL;
    int32_t hr = hp_dxgi_create_factory(0, &IID_IDXGIFactory1, (void **)&fac);
    int32_t ha = -1;
    if (hr >= 0 && fac) ha = IDXGIFactory1_EnumAdapters1(fac, 0, &ad);
    out("Step 1: factory %#x, adapter %#x %s", (unsigned)hr, (unsigned)ha, ad ? "ok" : "FAILED");
    out("Step 2, Direct3D 12 device (vkd3d-proton) ...");
    ID3D12Device *dev = NULL;
    hr = hp_d3d12_create_device(ad, 0xc000 /* 12_0, what the game asks for */, &IID_ID3D12Device, (void **)&dev);
    out("Step 2: %#x %s", (unsigned)hr, dev ? "ok" : "FAILED");
    if (dev) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o;
        memset(&o, 0, sizeof o);
        if (ID3D12Device_CheckFeatureSupport(dev, D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o) >= 0)
            out("Tiled resources tier %d, resource binding tier %d, typed UAV loads %d", o.TiledResourcesTier, o.ResourceBindingTier, o.TypedUAVLoadAdditionalFormats);
        ID3D12CommandQueue *q = NULL;
        ID3D12Fence *fe = NULL;
        D3D12_COMMAND_QUEUE_DESC qd;
        memset(&qd, 0, sizeof qd);
        out("Step 3, command queue ...");
        hr = ID3D12Device_CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue, (void **)&q);
        if (hr >= 0) hr = ID3D12Device_CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fe);
        if (hr >= 0) hr = ID3D12CommandQueue_Signal(q, fe, 1);
        int done = 0;
        struct timespec ts = { 0, 10000000 };
        for (int i = 0; hr >= 0 && i < 300 && !(done = ID3D12Fence_GetCompletedValue(fe) >= 1); i++) nanosleep(&ts, NULL);
        out("Step 3: %#x %s", (unsigned)hr, done ? "ok" : "FAILED");
        if (done) out("\nRESULT: Direct3D 12 starts on this driver (%d needed features missing).", g_missing);
        else out("\nRESULT: the Direct3D 12 device does not run work.");
    } else out("\nRESULT: Direct3D 12 does not start on this driver (%d needed features missing).", g_missing);
    fclose(g_f);
    g_f = NULL;
}

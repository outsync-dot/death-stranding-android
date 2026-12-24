"""Prepare the pinned vkd3d-proton (LGPL-2.1, Direct3D 12 -> Vulkan) for this runtime.

  prepare.py <vkd3d-proton checkout> <output dir>

vkd3d-proton is built natively (no Wine) and linked into the runtime, like DXVK native
(gfx/dxvk/prepare.py). The guest is identity-mapped and receives vkd3d-proton's own COM
objects; runtime/src/native_call.c forwards the guest's vtable calls.

Patches (each asserts its anchor, so a different revision fails loudly):
  - Win32 event/semaphore HANDLEs the game passes in (ID3D12Fence::SetEventOnCompletion,
    ID3D12Device1::SetEventOnMultipleFenceCompletion) are the runtime's guest handles, not
    eventfds: signal them through the runtime (hp_vkd3d_event_set / hp_vkd3d_sem_release).
    Handles vkd3d-proton creates for itself stay eventfds.
  - The swapchain frame-latency waitable the game waits on is a guest semaphore
    (hp_vkd3d_sem_create).
"""
import argparse, pathlib, shutil, subprocess

PIN = "16ff748bd71a8662ac993fdf66f79370357608c4"   # v3.2
ap = argparse.ArgumentParser()
ap.add_argument("source", type=pathlib.Path)
ap.add_argument("output", type=pathlib.Path)
args = ap.parse_args()
rev = subprocess.check_output(["git", "-C", str(args.source), "rev-parse", "HEAD"], text=True).strip()
if rev != PIN:
    raise SystemExit("Unexpected vkd3d-proton revision: " + rev)
if args.output.exists():
    shutil.rmtree(args.output)
shutil.copytree(args.source, args.output, ignore=shutil.ignore_patterns(".git"))


def replace(path, old, new, count=1):
    f = args.output / path
    t = f.read_text()
    if t.count(old) < 1:
        raise SystemExit(f"Patch mismatch: {path}: {old[:60]!r}")
    f.write_text(t.replace(old, new, count) if count else t.replace(old, new))


H = "include/private/vkd3d_native_sync_handle.h"
replace(H,
    "typedef struct { int fd; enum vkd3d_native_sync_handle_type type; } vkd3d_native_sync_handle;\n#endif",
    "typedef struct { int fd; enum vkd3d_native_sync_handle_type type; HANDLE guest; } vkd3d_native_sync_handle;\n"
    "/* hp runtime: guest Win32 handles passed in by the game */\n"
    "void hp_vkd3d_event_set(HANDLE h);\n"
    "void hp_vkd3d_sem_release(HANDLE h, UINT count);\n"
    "HANDLE hp_vkd3d_sem_create(UINT initial);\n"
    "#endif")
replace(H,
    "    return a.fd == b.fd;\n#endif",
    "    return a.fd == b.fd && a.guest == b.guest;\n#endif")
replace(H,
    "    handle.fd = (int)(intptr_t)os_handle;\n",
    "    /* hp runtime: the handle is a guest Win32 handle, never an fd */\n"
    "    handle.fd = -1;\n"
    "    handle.guest = os_handle;\n"
    "    handle.type = os_handle ? type : VKD3D_NATIVE_SYNC_HANDLE_TYPE_NONE;\n"
    "    return handle;\n")
replace(H,
    "    if (handle.type != VKD3D_NATIVE_SYNC_HANDLE_TYPE_NONE)\n    {\n        const uint64_t value = count;",
    "    if (handle.type != VKD3D_NATIVE_SYNC_HANDLE_TYPE_NONE && handle.guest)\n    {\n"
    "        if (handle.type == VKD3D_NATIVE_SYNC_HANDLE_TYPE_SEMAPHORE)\n"
    "            hp_vkd3d_sem_release(handle.guest, count);\n"
    "        else\n"
    "            hp_vkd3d_event_set(handle.guest);\n"
    "        return 0;\n"
    "    }\n"
    "    if (handle.type != VKD3D_NATIVE_SYNC_HANDLE_TYPE_NONE)\n    {\n        const uint64_t value = count;")
replace(H,
    "    flags = EFD_CLOEXEC;\n",
    "    handle->guest = NULL;\n    flags = EFD_CLOEXEC;\n")
replace(H,
    "#else\n        close(handle.fd);\n#endif",
    "#else\n        if (!handle.guest)\n            close(handle.fd);\n#endif")
# The swapchain's frame-latency waitable is handed to the game (GetFrameLatencyWaitableObject,
# then WaitForSingleObject): make it a guest semaphore instead of an eventfd.
S = "libs/vkd3d/swapchain.c"
replace(S,
    "        if (FAILED(hr = vkd3d_native_sync_handle_create(chain->frame_latency,\n"
    "                VKD3D_NATIVE_SYNC_HANDLE_TYPE_SEMAPHORE, &chain->frame_latency_event)))\n",
    "#ifndef _WIN32\n"
    "        chain->frame_latency_event = vkd3d_native_sync_handle_wrap(hp_vkd3d_sem_create(chain->frame_latency),\n"
    "                VKD3D_NATIVE_SYNC_HANDLE_TYPE_SEMAPHORE);\n"
    "        hr = vkd3d_native_sync_handle_is_valid(chain->frame_latency_event) ? S_OK : E_OUTOFMEMORY;\n"
    "        if (FAILED(hr))\n"
    "#else\n"
    "        if (FAILED(hr = vkd3d_native_sync_handle_create(chain->frame_latency,\n"
    "                VKD3D_NATIVE_SYNC_HANDLE_TYPE_SEMAPHORE, &chain->frame_latency_event)))\n"
    "#endif\n")
replace(S,
    "    /* Ensure that we don't return fd 0 which would confuse the caller. */\n",
    "    if (swapchain->frame_latency_event.guest)\n"
    "        return swapchain->frame_latency_event.guest;\n"
    "    /* Ensure that we don't return fd 0 which would confuse the caller. */\n")
# Android: bionic declares renameat2 only from API 30 (the app targets 29); use the syscall.
F = "libs/vkd3d-common/file_utils.c"
replace(F,
    "    return renameat2(AT_FDCWD, from_path, AT_FDCWD, to_path, RENAME_NOREPLACE) == 0;\n",
    "#if defined(__ANDROID__)\n"
    "    return syscall(__NR_renameat2, AT_FDCWD, from_path, AT_FDCWD, to_path, 1 /* RENAME_NOREPLACE */) == 0;\n"
    "#else\n"
    "    return renameat2(AT_FDCWD, from_path, AT_FDCWD, to_path, RENAME_NOREPLACE) == 0;\n"
    "#endif\n")
replace(F, "#include \"vkd3d_file_utils.h\"\n",
    "#include \"vkd3d_file_utils.h\"\n#if defined(__ANDROID__)\n#include <unistd.h>\n#include <sys/syscall.h>\n#include <fcntl.h>\n#endif\n")
# Android: bionic's aligned_alloc fails for very large alignments (a shader-visible heap of
# 1M descriptors asks for 32 MB alignment), which vkd3d reports as E_OUTOFMEMORY from
# CreateDescriptorHeap. Over-allocate with malloc (untouched pages are never committed) and keep
# the original pointer just below the aligned block.
M = "include/private/vkd3d_memory.h"
replace(M,
    "#else\n    return aligned_alloc(alignment, align(size, alignment));\n#endif\n",
    "#elif defined(__ANDROID__)\n"
    "    void *raw, *p;\n"
    "    if (alignment < sizeof(void *))\n"
    "        alignment = sizeof(void *);\n"
    "    if (!(raw = malloc(size + alignment + sizeof(void *))))\n"
    "        return NULL;\n"
    "    p = (void *)(((uintptr_t)raw + sizeof(void *) + alignment - 1) & ~(uintptr_t)(alignment - 1));\n"
    "    ((void **)p)[-1] = raw;\n"
    "    return p;\n"
    "#else\n    return aligned_alloc(alignment, align(size, alignment));\n#endif\n")
replace(M,
    "#else\n    free(ptr);\n#endif\n}\n\n#endif  /* __VKD3D_MEMORY_H */",
    "#elif defined(__ANDROID__)\n    if (ptr)\n        free(((void **)ptr)[-1]);\n"
    "#else\n    free(ptr);\n#endif\n}\n\n#endif  /* __VKD3D_MEMORY_H */")

# The swapchain treats VK_EXT_swapchain_maintenance1 (a device feature) as implying the instance
# has VK_KHR_get_surface_capabilities2. The instance is created by the runtime; if that extension
# is missing (Turnip under adrenotools), the entry point is NULL and the first present crashes.
replace("libs/vkd3d/swapchain.c",
    "            queue->device->device_info.swapchain_maintenance1_features.swapchainMaintenance1 == VK_TRUE;\n",
    "            queue->device->device_info.swapchain_maintenance1_features.swapchainMaintenance1 == VK_TRUE &&\n"
    "            queue->device->vk_procs.vkGetPhysicalDeviceSurfaceCapabilities2KHR != NULL;\n")

# Progress hooks for the launcher's shader overlay (gfx/hp_d3d12.c): pipelines created, and
# render-target binds (the game drawing real frames).
replace("libs/vkd3d/state.c",
    "    struct d3d12_cached_pipeline_state cached_pso;\n    struct d3d12_pipeline_state *object;\n    HRESULT hr;\n\n"
    "    if (!(object = vkd3d_malloc(sizeof(*object))))\n",
    "    struct d3d12_cached_pipeline_state cached_pso;\n    struct d3d12_pipeline_state *object;\n    HRESULT hr;\n\n"
    "    { extern void hp_vkd3d_stat(int what); hp_vkd3d_stat(0); }\n"
    "    if (!(object = vkd3d_malloc(sizeof(*object))))\n")
replace("libs/vkd3d/command.c",
    "        BOOL single_descriptor_handle, const D3D12_CPU_DESCRIPTOR_HANDLE *depth_stencil_descriptor)\n{\n"
    "    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList(iface);\n    const struct d3d12_rtv_desc *rtv_desc;\n",
    "        BOOL single_descriptor_handle, const D3D12_CPU_DESCRIPTOR_HANDLE *depth_stencil_descriptor)\n{\n"
    "    struct d3d12_command_list *list = impl_from_ID3D12GraphicsCommandList(iface);\n    const struct d3d12_rtv_desc *rtv_desc;\n"
    "    if (render_target_descriptor_count) { extern void hp_vkd3d_stat(int what); hp_vkd3d_stat(1); }\n")

print("vkd3d-proton prepared:", args.output)

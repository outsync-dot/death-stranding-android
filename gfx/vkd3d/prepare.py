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
Then hp.patch: our larger changes (frame generation and frame spacing, memory savings, idle pipeline unloading,
sending a frame in pieces). To change it, edit the files in the output directory, then `prepare.py <checkout>
<output dir> --save` writes them back to hp.patch. Edits that are not saved are lost to the build: the output
directory is made anew whenever this script or the patch changes (the old one is kept next to it, .old).
"""
import argparse, difflib, os, pathlib, re, shutil, subprocess, tempfile

PIN = "16ff748bd71a8662ac993fdf66f79370357608c4"   # v3.2
ap = argparse.ArgumentParser()
ap.add_argument("source", type=pathlib.Path)
ap.add_argument("output", type=pathlib.Path)
ap.add_argument("--save", action="store_true", help="write the output directory's changes to hp.patch")
args = ap.parse_args()
PATCH = pathlib.Path(__file__).resolve().parent / "hp.patch"
rev = subprocess.check_output(["git", "-C", str(args.source), "rev-parse", "HEAD"], text=True).strip()
if rev != PIN:
    raise SystemExit("Unexpected vkd3d-proton revision: " + rev)


def pinned(name):
    return subprocess.check_output(["git", "-C", str(args.source), "-c", "core.longpaths=true", "show", PIN + ":" + name]
                                   ).decode("utf-8").replace("\r\n", "\n")


def longpath(p):        # Windows: past the 260 character limit
    return "\\\\?\\" + os.path.abspath(p) if os.name == "nt" else p


def write(f, text):
    f.parent.mkdir(parents=True, exist_ok=True)
    f.write_bytes(text.encode("utf-8"))


edited = args.output
patched = re.findall(r"(?m)^\+\+\+ b/(\S+)", PATCH.read_text(encoding="utf-8")) if PATCH.exists() else []
if args.save:
    # the same steps on the pinned files alone; what is left between them and the edited tree is the patch
    args.output = pathlib.Path(tempfile.mkdtemp())
    listing = subprocess.check_output(["git", "-C", str(args.source), "-c", "core.longpaths=true", "ls-tree", "-r", "--name-only", PIN,
                                       "libs/", "include/"], text=True).split()
    for name in listing:
        if name.endswith((".c", ".h")):
            write(args.output / name, pinned(name))
else:
    if args.output.exists():
        old = args.output.with_name(args.output.name + ".old")
        if old.exists():
            shutil.rmtree(longpath(old))
        args.output.rename(old)
    shutil.copytree(longpath(args.source), longpath(args.output), ignore=shutil.ignore_patterns(".git"))
    for name in patched:        # from the pin, whatever the checkout's working files hold
        write(args.output / name, pinned(name))


def replace(path, old, new, count=1):
    f = args.output / path
    t = f.read_bytes().decode("utf-8").replace("\r\n", "\n")
    if t.count(old) < 1:
        raise SystemExit(f"Patch mismatch: {path}: {old[:60]!r}")
    write(f, t.replace(old, new, count) if count else t.replace(old, new))


# The picture goes to the screen with alpha 1: Unreal leaves 0 there, which Android shows as black (HP_OPAQUE, swapchain.c).
# Not in hp.patch, which holds only .c and .h files.
if not args.save:
    replace("libs/vkd3d/shaders/fs_swapchain_fullscreen.frag", "FragColor = textureLod(Tex, vUV, 0.0);",
        "FragColor = vec4(textureLod(Tex, vUV, 0.0).rgb, 1.0);")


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

# Drivers that lack a few things vkd3d-proton insists on (Mali: PanVK, malisx2): go on and say so in the log instead of
# refusing the device. Nothing vkd3d calls is missing without them: maintenance6 brings no function it uses, and without
# robust access or transform feedback queries only out-of-range accesses and those queries go wrong. What it cannot run
# without (null descriptors, push descriptors, maintenance5, ...) is still refused.
D = "libs/vkd3d/device.c"
replace(D,
    '        ERR("Lacking support for transform feedback.\\n");\n        return E_INVALIDARG;\n',
    '        ERR("Lacking support for transform feedback queries, going on without.\\n");\n')
replace(D,
    '        ERR("Robustness2 features not supported. This is required.\\n");\n        return E_INVALIDARG;\n',
    '        ERR("robustBufferAccess2 %u, robustImageAccess2 %u: going on without full robustness.\\n",\n'
    '                physical_device_info->robustness2_features.robustBufferAccess2,\n'
    '                physical_device_info->robustness2_features.robustImageAccess2);\n')
replace(D,
    "    if (!physical_device_info->maintenance_5_features.maintenance5 ||\n"
    "            !physical_device_info->maintenance_6_features.maintenance6)\n",
    "    if (!physical_device_info->maintenance_6_features.maintenance6)\n"
    '        ERR("maintenance6 is not supported, going on without.\\n");\n'
    "    if (!physical_device_info->maintenance_5_features.maintenance5)\n")
# Qualcomm's driver (Adreno 840) reports a coarser alignment for texel buffer views than Direct3D 12's one texel.
replace(D,
    '        ERR("Lacking support for single texel alignment.\\n");\n        return E_INVALIDARG;\n',
    '        ERR("Texel buffer alignment: storage %u (single texel %u), uniform %u (single texel %u): going on, buffer views may be off.\\n",\n'
    '                (unsigned int)physical_device_info->vulkan_1_3_properties.storageTexelBufferOffsetAlignmentBytes,\n'
    '                physical_device_info->vulkan_1_3_properties.storageTexelBufferOffsetSingleTexelAlignment,\n'
    '                (unsigned int)physical_device_info->vulkan_1_3_properties.uniformTexelBufferOffsetAlignmentBytes,\n'
    '                physical_device_info->vulkan_1_3_properties.uniformTexelBufferOffsetSingleTexelAlignment);\n')

# A Vulkan 1.4 driver has maintenance5 and 6 built in and need not list them as extensions (some Turnip builds do not):
# ask for 1.4 where the loader has it, take them as supported, do not enable them by name, and load the functions under
# their 1.4 names.
replace("include/vkd3d.h", "#define VKD3D_MAX_API_VERSION VK_API_VERSION_1_3", "#define VKD3D_MAX_API_VERSION VK_API_VERSION_1_4")
replace(D, "static bool has_extension(",
    "/* hp: Vulkan version of the instance; maintenance5 and 6 come with the driver's Vulkan 1.4, not as extensions */\n"
    "static uint32_t hp_instance_version;\nstatic bool hp_core_maintenance5, hp_core_maintenance6;\n\nstatic bool has_extension(")
replace(D, "        loader_version = VKD3D_MAX_API_VERSION;\n",
    "        loader_version = VKD3D_MAX_API_VERSION;\n    hp_instance_version = loader_version;\n")
replace(D, "    if (get_spec_version(vk_extensions, count, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) < 3)\n",
    "    {\n"
    "        VkPhysicalDeviceProperties hp_props;\n"
    "        bool hp_14;\n"
    "        VK_CALL(vkGetPhysicalDeviceProperties(physical_device, &hp_props));\n"
    "        hp_14 = hp_props.apiVersion >= VK_API_VERSION_1_4 && hp_instance_version >= VK_API_VERSION_1_4;\n"
    "        if ((hp_core_maintenance5 = hp_14 && !vulkan_info->KHR_maintenance5))\n"
    "            vulkan_info->KHR_maintenance5 = true;\n"
    "        if ((hp_core_maintenance6 = hp_14 && !vulkan_info->KHR_maintenance6))\n"
    "            vulkan_info->KHR_maintenance6 = true;\n"
    "    }\n\n"
    "    if (get_spec_version(vk_extensions, count, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME) < 3)\n")
replace(D, "        if (*supported)\n            extensions[extension_count++] = optional_extensions[i].extension_name;\n",
    "        if ((hp_core_maintenance5 && !strcmp(optional_extensions[i].extension_name, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) ||\n"
    "                (hp_core_maintenance6 && !strcmp(optional_extensions[i].extension_name, VK_KHR_MAINTENANCE_6_EXTENSION_NAME)))\n"
    "            continue;\n"
    "        if (*supported)\n            extensions[extension_count++] = optional_extensions[i].extension_name;\n")
replace("libs/vkd3d/utils.c", '    TRACE("Loaded procs for VkDevice %p.\\n", device);\n',
    "#define HP_CORE_PFN(name) if (!procs->name##KHR) procs->name##KHR = (void *)procs->vkGetDeviceProcAddr(device, #name);\n"
    "    HP_CORE_PFN(vkCmdBindIndexBuffer2)\n    HP_CORE_PFN(vkGetRenderingAreaGranularity)\n"
    "    HP_CORE_PFN(vkGetDeviceImageSubresourceLayout)\n    HP_CORE_PFN(vkGetImageSubresourceLayout2)\n#undef HP_CORE_PFN\n\n"
    '    TRACE("Loaded procs for VkDevice %p.\\n", device);\n')

if args.save:
    out = []
    for name in listing:
        if name.endswith((".c", ".h")) and (edited / name).exists():
            a = (args.output / name).read_bytes().decode("utf-8")
            b = (edited / name).read_bytes().decode("utf-8").replace("\r\n", "\n")
            if a != b:
                out += difflib.unified_diff(a.splitlines(True), b.splitlines(True), "a/" + name, "b/" + name)
    write(PATCH, "".join(out))
    shutil.rmtree(args.output)
    print("saved:", PATCH, len(out), "lines")
else:
    if patched:
        # outside any repository as far as git is concerned, so that it applies the patch as plain files
        env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(args.output.resolve().parent))
        subprocess.run(["git", "apply", "--whitespace=nowarn", str(PATCH)], cwd=args.output, env=env, check=True)
    print("vkd3d-proton prepared:", args.output)

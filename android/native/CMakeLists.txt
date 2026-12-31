cmake_minimum_required(VERSION 3.22)
project(wdrecomp C CXX)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
option(W64_LAZY_JIT "Clean-room on-device Cranelift ARM64 JIT (zero lifted game code)" ON)
set(DXVK_SOURCE "${ROOT}/build/dxvk-src" CACHE PATH "DXVK prepared by gfx/dxvk/prepare.py + shaders.py")
set(RE2_JIT_LIB "${ROOT}/jit/target/aarch64-linux-android/release/libre2jit.a" CACHE FILEPATH "Cranelift ARM64 static library for Lazy JIT")

# Ensure every shared library (SDL3, libmain, adrenotools hooks) is 16-KiB ELF page aligned for Android 15+.
add_link_options("-Wl,-z,max-page-size=16384")

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${ROOT}/third_party/SDL3-3.2.12 sdl3)

add_subdirectory(${ROOT}/gfx/dxvk dxvk)

set(ADRENO_DIR "")
if(EXISTS ${ROOT}/third_party/libadrenotools/CMakeLists.txt)
  set(ADRENO_DIR ${ROOT}/third_party/libadrenotools)
  add_subdirectory(${ADRENO_DIR} adrenotools)
endif()

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${ROOT}/runtime/src/*.c)
add_library(main SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.c ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver.cpp
    ${RT_SOURCES} ${ROOT}/runtime/include/eh64.c ${ROOT}/gfx/hp_d3d11.cpp)
target_include_directories(main PRIVATE ${ROOT}/runtime/include ${ROOT}/runtime/src ${ROOT}/third_party/stb)
if(W64_LAZY_JIT)
  target_compile_definitions(main PRIVATE W64_LAZY_JIT=1)
endif()
option(W64_GAME_DS "Target Death Stranding (Decima, D3D12)" ON)
option(W64_GAME_E33 "Expedition 33, on top of W64_GAME_DS (its Direct3D 12 parts)" OFF)
if(W64_GAME_E33)
  target_compile_definitions(main PRIVATE W64_GAME_E33=1)
endif()
if(W64_GAME_DS)
  target_compile_definitions(main PRIVATE W64_GAME_DS=1)
  # Direct3D 12 through vkd3d-proton (static, built by tools/build_vkd3d.sh android)
  set(VKD3D_BUILD "${ROOT}/build/vkd3d-android" CACHE PATH "vkd3d-proton Android build dir")
  set(VKD3D_SRC "${ROOT}/build/vkd3d-src")
  target_sources(main PRIVATE ${ROOT}/gfx/hp_d3d12.c ${ROOT}/gfx/hp_fsr4.c ${ROOT}/gfx/hp_drvcheck.c)
  set_source_files_properties(${ROOT}/gfx/hp_d3d12.c ${ROOT}/gfx/hp_fsr4.c ${ROOT}/gfx/hp_drvcheck.c PROPERTIES INCLUDE_DIRECTORIES
      "${VKD3D_SRC}/include;${VKD3D_BUILD}/include;${VKD3D_SRC}/khronos/Vulkan-Headers/include")
  set(V ${VKD3D_BUILD})
  target_link_libraries(main PRIVATE -Wl,--start-group
      ${V}/libs/vkd3d/libvkd3d-proton.a ${V}/libs/vkd3d-shader/libvkd3d-shader.a ${V}/libs/vkd3d-common/libvkd3d_common.a
      ${V}/subprojects/dxil-spirv/libdxil-spirv.a ${V}/subprojects/dxil-spirv/libdxbc_spv_module.a
      ${V}/subprojects/dxil-spirv/subprojects/dxbc-spirv/libdxbc_spv.a
      ${V}/libs/d3d12core/libvkd3d-proton-d3d12core.so.p/main.c.o ${V}/libs/d3d12core/libvkd3d-proton-d3d12core.so.p/debug.c.o
      -Wl,--end-group)
endif()
# FSR 4 Lite (GPL-3.0, AMD's shaders and weights inside): a library of its own, dlopen()ed by gfx/hp_fsr4.c when chosen.
if(W64_GAME_DS AND EXISTS "${ROOT}/third_party/fsr4lite/fsr412_lite.c")
  set(FSR4 ${ROOT}/third_party/fsr4lite)
  add_library(mlr_fsr4lite SHARED ${FSR4}/fsr412_lite.c ${FSR4}/fsr4_qnn.c ${FSR4}/fsr4lite_bridge.c)
  set_target_properties(mlr_fsr4lite PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
  target_include_directories(mlr_fsr4lite PRIVATE ${FSR4})
  target_compile_options(mlr_fsr4lite PRIVATE -O2 -fvisibility=hidden -w -DNDEBUG)
  target_link_libraries(mlr_fsr4lite PRIVATE android dl log m)
endif()
if(ADRENO_DIR)
  target_compile_definitions(main PRIVATE WD_ADRENOTOOLS=1)
  target_link_libraries(main PRIVATE adrenotools)
  target_link_options(main PRIVATE "-Wl,--exclude-libs,libadrenotools.a:liblinkernsbypass.a")
endif()
target_compile_options(main PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -g -march=armv8-a -moutline-atomics -fwrapv -fno-strict-aliasing -ffp-contract=off -fsigned-char -Wno-unused-function>
    $<$<COMPILE_LANGUAGE:CXX>:-O2 -march=armv8-a -moutline-atomics -std=c++17 -w>)
target_link_libraries(main PRIVATE SDL3::SDL3-shared hp_dxvk vulkan log android m)
if(W64_LAZY_JIT)
  target_link_libraries(main PRIVATE "${RE2_JIT_LIB}" dl)
endif()
# FEX-Emu (FEXCore, MIT) as an alternative x86-64 translator, chosen at run time with W64_FEX=1.
# Static libraries from the FEX tree (Source/Tools/DsBridge), built for android arm64 into FEX_LIB_DIR.
set(FEX_LIB_DIR "${ROOT}/build/fex-android/lib" CACHE PATH "FEXCore + DsBridge static libraries")
if(EXISTS "${FEX_LIB_DIR}/libDsBridge.a" AND NOT W64_GAME_E33)   # Expedition 33 runs recompiled code only
  target_compile_definitions(main PRIVATE W64_FEX=1)
  set(F ${FEX_LIB_DIR})
  target_link_libraries(main PRIVATE -Wl,--start-group ${F}/libDsBridge.a ${F}/libFEXCore.a ${F}/libFEXCore_Base.a
      ${F}/libJemallocDummy.a ${F}/libfmt.a ${F}/libxxhash.a ${F}/libsoftfloat_3e.a ${F}/libcephes_128bit.a ${F}/libtiny-json.a
      -Wl,--end-group atomic)
endif()
set_target_properties(main PROPERTIES LINKER_LANGUAGE CXX)

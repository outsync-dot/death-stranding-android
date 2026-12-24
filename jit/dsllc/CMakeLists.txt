# Built inside LLVM 18.1.8 (tools/build_dsllc.sh): LLVM's optimiser, its ARM64 code generator and lld in one small program.
set(LLVM_LINK_COMPONENTS AArch64 Analysis AsmParser Core IRReader Passes Support Target TargetParser MC)
include_directories(${LLVM_MAIN_SRC_DIR}/../lld/include)
add_llvm_executable(dsllc dsllc.cpp)
target_link_libraries(dsllc PRIVATE lldELF lldCommon)

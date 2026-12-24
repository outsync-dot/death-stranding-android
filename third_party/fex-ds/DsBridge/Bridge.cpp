// ds-android: thin C interface over FEXCore for the Win64 runtime (runtime/src/w64_jit.c, W64_FEX).
// Guest addresses are host addresses. A branch to an address the runtime calls "host" (not inside a
// guest PE image) leaves the JIT through the syscall handler with State.rip = that address; the
// runtime's callback runs the native function / HLE and sets RIP to continue (or longjmps out).
#include "Common/HostFeatures.h"
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/LogManager.h>

#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <cstring>

extern "C" void fex_set_host_exit_check(bool (*Fn)(uint64_t));

namespace {
using namespace FEXCore;
using Thread = Core::InternalThreadState;

int (*g_host_exit)(uint64_t);
void (*g_on_exit)(void*);
void (*g_log)(const char*);
bool g_avx256_layout;
fextl::unique_ptr<Context::Context> CTX;

bool host_exit_check(uint64_t rip) {
  return g_host_exit(rip) != 0;
}

class Syscalls final : public HLE::SyscallHandler {
public:
  void HandleSyscall(Core::CpuStateFrame* Frame) override {
    g_on_exit(Frame->Thread->FrontendPtr);
  }
  std::optional<ExecutableFileSectionInfo> LookupExecutableFileSection(Thread*, uint64_t) override {
    return std::nullopt;
  }
  HLE::ExecutableRangeInfo QueryGuestExecutableRange(Thread*, uint64_t Address) override {
    return {0, UINT64_MAX, false};
  }
};

class Signals final : public SignalDelegator {};

// Guest CPU exception (int3, ud2, invalid instruction, #DE...): no SEH for these yet, log and stop.
void sync_exception(Context::Context*, Core::CpuStateFrame* Frame) {
  auto& F = Frame->SynchronousFaultData;
  char b[256];
  snprintf(b, sizeof b, "[fex] guest CPU exception: signal %u trap %u code %u at guest rip %#llx (fault addr %#llx)", F.Signal, F.TrapNo,
           F.err_code, (unsigned long long)Frame->State.rip, (unsigned long long)F.FaultAddress);
  if (g_log) {
    g_log(b);
  }
  fprintf(stderr, "%s\n", b);
  abort();
}

Syscalls* g_sys;
Signals* g_sig;
Core::CPUState::gdt_segment g_gdt[32] {};

void log_msg(LogMan::DebugLevels Level, const char* Msg) {
  if (Level > LogMan::DebugLevels::INFO) {
    return;
  }
  if (g_log) {
    char b[1024];
    snprintf(b, sizeof b, "[fex] %s", Msg);
    g_log(b);
  }
}
void log_assert(const char* Msg) {
  if (g_log) {
    char b[1024];
    snprintf(b, sizeof b, "[fex] ASSERT %s", Msg);
    g_log(b);
  }
}
} // namespace

extern "C" {

__attribute__((visibility("default"))) int fexb_init(int (*host_exit)(uint64_t), void (*on_exit)(void*), void (*log)(const char*), int tso,
                                                      int multiblock) {
  g_host_exit = host_exit;
  g_on_exit = on_exit;
  g_log = log;
  LogMan::Throw::InstallHandler(log_assert);
  LogMan::Msg::InstallHandler(log_msg);
  Config::Initialize();
  Config::Load();
  Config::ReloadMetaLayer();
  Config::Set(Config::CONFIG_IS64BIT_MODE, "1");
  Config::Set(Config::CONFIG_TSOENABLED, tso ? "1" : "0");
  Config::Set(Config::CONFIG_VECTORTSOENABLED, tso > 1 ? "1" : "0");
  Config::Set(Config::CONFIG_MEMCPYSETTSOENABLED, tso ? "1" : "0");
  Config::Set(Config::CONFIG_DISABLETELEMETRY, "1");
  Config::Set(Config::CONFIG_MULTIBLOCK, multiblock ? "1" : "0");

  auto HostFeatures = FEX::FetchHostFeatures(true);
  g_avx256_layout = HostFeatures.SupportsSVE256();
  CTX = Context::Context::CreateNewContext(HostFeatures);
  g_sig = new Signals;
  g_sys = new Syscalls;
  CTX->SetSignalDelegator(g_sig);
  CTX->SetSyscallHandler(g_sys);
  fex_set_host_exit_check(host_exit_check);
  if (!CTX->InitCore()) {
    return -1;
  }
  // One 64-bit code segment, as the Linux frontend sets it up.
  auto* GDT = &g_gdt[Core::CPUState::DEFAULT_USER_CS];
  Core::CPUState::SetGDTBase(GDT, 0);
  Core::CPUState::SetGDTLimit(GDT, 0xF'FFFFU);
  GDT->L = 1;
  GDT->D = 0;
  {
    char b[256];
    snprintf(b, sizeof b, "[fex] FEXCore ready (AVX %d, SVE256 %d, TSO %d, multiblock %d)", (int)HostFeatures.SupportsAVX(),
             (int)HostFeatures.SupportsSVE256(), tso, multiblock);
    if (g_log) {
      g_log(b);
    }
  }
  return 0;
}

__attribute__((visibility("default"))) void* fexb_thread_new(void) {
  Thread* T = CTX->CreateThread();
  auto& S = T->CurrentFrame->State;
  S.segment_arrays[Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = g_gdt;
  S.segment_arrays[Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = g_gdt;
  S.cs_idx = Core::CPUState::DEFAULT_USER_CS << 3;
  S.cs_cached = 0;
  S.mxcsr = 0x1F80;
  T->CurrentFrame->Pointers.SynchronousExceptionHandler = reinterpret_cast<uintptr_t>(&sync_exception);
  // Call-ret stack with a guard page on both sides, as FEX's Linux frontend sets it up.
  constexpr size_t Page = 4096, Size = Core::InternalThreadState::CALLRET_STACK_SIZE;
  auto Base = static_cast<uint8_t*>(mmap(nullptr, Size + 2 * Page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  T->CallRetStackBase = Base + Page;
  mprotect(T->CallRetStackBase, Size, PROT_READ | PROT_WRITE);
  S.callret_sp = reinterpret_cast<uint64_t>(T->CallRetStackBase) + Size / 4;
  return T;
}

__attribute__((visibility("default"))) void fexb_thread_free(void* t) {
  auto* T = static_cast<Thread*>(t);
  void* Base = static_cast<uint8_t*>(T->CallRetStackBase) - 4096;
  CTX->DestroyThread(T);
  munmap(Base, Core::InternalThreadState::CALLRET_STACK_SIZE + 2 * 4096);
}

__attribute__((visibility("default"))) void fexb_execute(void* t) {
  auto* T = static_cast<Thread*>(t);
  T->CurrentFrame->InSyscallInfo = 0;
  CTX->ExecuteThread(T);
}

__attribute__((visibility("default"))) uint64_t* fexb_gregs(void* t) {
  return static_cast<Thread*>(t)->CurrentFrame->State.gregs;
}
__attribute__((visibility("default"))) uint64_t* fexb_rip(void* t) {
  return &static_cast<Thread*>(t)->CurrentFrame->State.rip;
}
__attribute__((visibility("default"))) uint64_t* fexb_callret_sp(void* t) {
  return &static_cast<Thread*>(t)->CurrentFrame->State.callret_sp;
}
__attribute__((visibility("default"))) void fexb_set_gs(void* t, uint64_t base) {
  static_cast<Thread*>(t)->CurrentFrame->State.gs_cached = base;
}

__attribute__((visibility("default"))) void fexb_get_state(void* t, uint32_t* eflags, uint32_t* mxcsr, uint8_t (*xmm)[16], uint8_t (*ymm_hi)[16]) {
  auto* T = static_cast<Thread*>(t);
  auto& S = T->CurrentFrame->State;
  *eflags = CTX->ReconstructCompactedEFLAGS(T, false, nullptr, 0);
  *mxcsr = S.mxcsr;
  for (int i = 0; i < 16; i++) {
    if (g_avx256_layout) {
      memcpy(xmm[i], &S.xmm.avx.data[i][0], 16);
      memcpy(ymm_hi[i], &S.xmm.avx.data[i][2], 16);
    } else {
      memcpy(xmm[i], &S.xmm.sse.data[i][0], 16);
      memcpy(ymm_hi[i], &S.avx_high[i][0], 16);
    }
  }
}

__attribute__((visibility("default"))) void
fexb_set_state(void* t, uint32_t eflags, uint32_t mxcsr, const uint8_t (*xmm)[16], const uint8_t (*ymm_hi)[16]) {
  auto* T = static_cast<Thread*>(t);
  auto& S = T->CurrentFrame->State;
  CTX->SetFlagsFromCompactedEFLAGS(T, eflags);
  S.mxcsr = mxcsr;
  for (int i = 0; i < 16; i++) {
    if (g_avx256_layout) {
      memcpy(&S.xmm.avx.data[i][0], xmm[i], 16);
      memcpy(&S.xmm.avx.data[i][2], ymm_hi[i], 16);
    } else {
      memcpy(&S.xmm.sse.data[i][0], xmm[i], 16);
      memcpy(&S.avx_high[i][0], ymm_hi[i], 16);
    }
  }
}

// Replace FEX's CPUID with the embedder's (call before the first guest code runs).
extern "C" void fex_set_cpuid_override(bool (*Fn)(uint32_t, uint32_t, uint32_t*));
__attribute__((visibility("default"))) void fexb_set_cpuid(bool (*Fn)(uint32_t, uint32_t, uint32_t*)) {
  fex_set_cpuid_override(Fn);
}

// Live xmm register file of the thread (16 registers, *stride bytes apart; low 128 bits first).
__attribute__((visibility("default"))) uint8_t* fexb_xmm(void* t, uint32_t* stride) {
  auto& S = static_cast<Thread*>(t)->CurrentFrame->State;
  if (g_avx256_layout) {
    *stride = 32;
    return reinterpret_cast<uint8_t*>(&S.xmm.avx.data[0][0]);
  }
  *stride = 16;
  return reinterpret_cast<uint8_t*>(&S.xmm.sse.data[0][0]);
}

// Pointer handed to on_exit() when this thread leaves the JIT.
__attribute__((visibility("default"))) void fexb_set_user(void* t, void* user) {
  static_cast<Thread*>(t)->FrontendPtr = user;
}

// As fexb_guest_pc, but 0 unless host_pc is inside the block being run (profiler samples).
extern "C" bool fex_host_pc_in_block(Thread*, uint64_t);
__attribute__((visibility("default"))) uint64_t fexb_guest_pc_exact(void* t, uint64_t host_pc) {
  auto* T = static_cast<Thread*>(t);
  return T && fex_host_pc_in_block(T, host_pc) ? CTX->RestoreRIPFromHostPC(T, host_pc) : 0;
}

// Guest RIP for a host PC inside FEX JIT code (crash logs); 0 if unknown.
__attribute__((visibility("default"))) uint64_t fexb_guest_pc(void* t, uint64_t host_pc) {
  if (!t) {
    return 0;
  }
  return CTX->RestoreRIPFromHostPC(static_cast<Thread*>(t), host_pc);
}

} // extern "C"

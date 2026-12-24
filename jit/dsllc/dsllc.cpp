// The two jobs llvm_aot needs a compiler for, without clang:
//   dsllc [--device=new|older] [--limit=seconds] [-O1] -c in.ll -o out.o     same settings as docker/recompile/recompile.py gives clang
//   dsllc --link <ld.lld arguments>
#include "lld/Common/Driver.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include <signal.h>
#include <sys/prctl.h>
#include <unistd.h>
LLD_HAS_DRIVER(elf)
using namespace llvm;

static const char *NEW_CPU = "cortex-x3",
    *NEW_FEATURES = "+v9a,+bf16,+crc,+dotprod,+flagm,+fp-armv8,+fp16fml,+i8mm,+lse,+mte,+pauth,+perfmon,+predres,+spe,+ras,+rcpc,"
                    "+rdm,+sb,+neon,+ssbs,-sve,-sve2,-sve2-bitperm,-sve2-sha3,-sve2-aes,-sve2-sm4,+fullfp16,+fix-cortex-a53-835769,+outline-atomics",
    *OLD_FEATURES = "+neon,+v8.2a,+rcpc,+lse,+fullfp16,+dotprod,+fix-cortex-a53-835769,+outline-atomics";

int main(int argc, char **argv) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);     // end with the app
    if (argc > 1 && !strcmp(argv[1], "--link")) {
        std::vector<const char *> a(argv + 1, argv + argc);
        a[0] = "ld.lld";
        return lld::lldMain(a, outs(), errs(), {{lld::Gnu, &lld::elf::link}}).retCode;
    }
    std::string in, out; bool o1 = false, older = false;
    for (int i = 1; i < argc; i++) {
        StringRef a = argv[i];
        if (a == "-c" && i + 1 < argc) in = argv[++i];
        else if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (a == "-O1") o1 = true;
        else if (a.consume_front("--limit=")) { unsigned n = 0; a.getAsInteger(10, n); alarm(n); }
        else if (a == "--device=older") older = true;
        else if (a != "--device=new") { errs() << "dsllc: unknown argument " << a << "\n"; return 2; }
    }
    LLVMInitializeAArch64TargetInfo(); LLVMInitializeAArch64Target(); LLVMInitializeAArch64TargetMC(); LLVMInitializeAArch64AsmPrinter();
    LLVMInitializeAArch64AsmParser();
    LLVMContext ctx;
    SMDiagnostic err;
    auto m = parseIRFile(in, err, ctx);
    if (!m) { err.print("dsllc", errs()); return 1; }
    const char *triple = "aarch64-unknown-linux-android29";
    std::string e; const Target *t = TargetRegistry::lookupTarget(triple, e);
    if (!t) { errs() << e << "\n"; return 1; }
    TargetOptions opt;
    opt.AllowFPOpFusion = FPOpFusion::Standard;
    opt.UseInitArray = true;
    opt.DebuggerTuning = DebuggerKind::GDB;
    std::unique_ptr<TargetMachine> tm(t->createTargetMachine(triple, older ? "generic" : NEW_CPU, older ? OLD_FEATURES : NEW_FEATURES, opt,
        Reloc::PIC_, std::nullopt, o1 ? CodeGenOptLevel::Less : CodeGenOptLevel::Default));
    m->setTargetTriple(triple); m->setDataLayout(tm->createDataLayout());

    PipelineTuningOptions pto;
    pto.LoopVectorization = pto.SLPVectorization = false;
    pto.LoopInterleaving = pto.LoopUnrolling = pto.CallGraphProfile = true;
    PassBuilder pb(tm.get(), pto);
    LoopAnalysisManager lam; FunctionAnalysisManager fam; CGSCCAnalysisManager cam; ModuleAnalysisManager mam;
    TargetLibraryInfoImpl tlii((Triple(triple)));
    fam.registerPass([&] { return TargetLibraryAnalysis(tlii); });
    pb.registerModuleAnalyses(mam); pb.registerCGSCCAnalyses(cam); pb.registerFunctionAnalyses(fam); pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cam, mam);
    pb.buildPerModuleDefaultPipeline(o1 ? OptimizationLevel::O1 : OptimizationLevel::O2).run(*m, mam);

    std::error_code ec; raw_fd_ostream os(out + ".tmp", ec, sys::fs::OF_None);
    if (ec) { errs() << out << ": " << ec.message() << "\n"; return 1; }
    legacy::PassManager pm;
    pm.add(new TargetLibraryInfoWrapperPass(tlii));
    if (tm->addPassesToEmitFile(pm, os, nullptr, CodeGenFileType::ObjectFile, true)) return 1;
    pm.run(*m); os.close();
    if (os.has_error()) { errs() << out << ": " << os.error().message() << "\n"; os.clear_error(); return 1; }     // disk full
    if ((ec = sys::fs::rename(out + ".tmp", out))) { errs() << ec.message() << "\n"; return 1; }
    outs().flush(); errs().flush();
    _Exit(0);       // no use tidying up memory
}

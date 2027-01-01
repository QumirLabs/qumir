#pragma once

#include "llvm_codegen.h"

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/Pass.h>

namespace NQumir::NCodeGen {

#if LLVM_VERSION_MAJOR == 22
// X86CompressEVEX of LLVM 22 may erase the only definition of a mask register, and the code then
// reads a wrong mask: https://github.com/llvm/llvm-project/pull/198220. No option turns the pass off.
class TMachineCodePasses : public llvm::legacy::PassManager {
public:
    void add(llvm::Pass* pass) override {
        if (pass->getPassName() == "Compressing EVEX instrs when possible") {
            delete pass;
            return;
        }
        PassManager::add(pass);
    }
};
#else
using TMachineCodePasses = llvm::legacy::PassManager;
#endif

struct TLLVMModuleArtifacts : ILLVMModuleArtifacts {
    std::unique_ptr<llvm::LLVMContext> Ctx;
    std::unique_ptr<llvm::Module> Module;
    std::vector<std::string> FunctionNames; // defined (non-declaration) function names in module
    bool NativeCode = false;
    std::string TargetFeatures;
    bool DebugPoints = false;
    const std::vector<std::string>& GetDefinedFunctionNames() const override { return FunctionNames; }
    void PrintModule(std::ostream& os) const override;
    void GenerateBitcode(std::ostream& os) const override;
    void Generate(std::ostream& os, bool generateAsm, bool generateObj) const override;
};

} // namespace NQumir::NCodeGen

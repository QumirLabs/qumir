#include "locals2ssa.h"
#include "locals2ssa_common.h"
#include "qumir/ir/builder.h"

#include <qumir/ir/passes/analysis/cfg.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include <iostream>

namespace NQumir {
namespace NIR {

using namespace NLiterals;

namespace NPasses {

namespace {

// Implements the sealed-block SSA construction algorithm described by Braun
// et al., "Simple and Efficient Construction of Static Single Assignment Form", CC 2013,
// doi:10.1007/978-3-642-37051-9_6: https://c9x.me/compile/bib/braun13cc.pdf
struct TSSABuilder : NDetail::TSSABuilderBase {
    TSSABuilder(TModule& module, TFunction& function)
        : TSSABuilderBase(module, function)
    {}

    std::optional<TOperand> MaybeCurrent(int localIdx, TLabel blockLabel) {
        auto it = CurrentDef.find(localIdx);
        if (it != CurrentDef.end()) {
            auto it2 = it->second.find(blockLabel);
            if (it2 != it->second.end()) {
                return Resolve(it2->second);
            }
        }
        return {};
    }

    void WriteVariable(int localIdx, TLabel blockLabel, TOperand value) {
        CurrentDef[localIdx][blockLabel] = value;
    }

    TOperand ReadVariable(int localIdx, TLabel blockLabel) {
        if (auto maybeCurrent = MaybeCurrent(localIdx, blockLabel)) {
            return *maybeCurrent;
        }

        return ReadVariableRecursive(localIdx, blockLabel);
    }

    TOperand ReadVariableRecursive(int localIdx, TLabel blockLabel) {
        TOperand result;
        auto& block = Function.Blocks[Function.GetBlockIdx(blockLabel)];
        const int numPreds = (int)block.Pred.size();

        if (numPreds == 0 || !ReachableBlocks.contains(blockLabel)) {
            // Braun et al. assume every block is reachable. A cycle of single-predecessor
            // blocks unreachable from entry would recurse forever, so cut it with undef.
            return TOperand{TImm{0, Module.Types.I(EKind::Undef)}};
        }

        if (numPreds == 1) {
            result = ReadVariable(localIdx, block.Pred.front());
        } else if (!SealedBlocks.contains(blockLabel)) {
            auto newTmp = TTmp{Function.NextTmpIdx++};
            IncompletePhis[blockLabel].push_back(PhiInfo {
                .Local = localIdx,
                .DstTmp = newTmp,
            });
            Function.SetType(newTmp, Function.LocalTypes[localIdx]);
            result = newTmp;
        } else {
            auto dst = TTmp{Function.NextTmpIdx++};
            PhiInfo phi {
                .Local = localIdx,
                .DstTmp = dst,
            };
            Function.SetType(dst, Function.LocalTypes[localIdx]);
            WriteVariable(localIdx, blockLabel, dst);
            result = AddPhiOperands(localIdx, blockLabel, phi);
        }

        WriteVariable(localIdx, blockLabel, result);
        return result;
    }

    TOperand AddPhiOperands(int localIdx, TLabel blockLabel, PhiInfo& phi) {
        auto blockIdx = Function.GetBlockIdx(blockLabel);
        for (auto pred : Function.Blocks[blockIdx].Pred) {
            phi.Incoming.push_back({ReadVariable(localIdx, pred), pred});
        }

        auto* instr = MaterializePhiInstr(blockLabel, phi);
        return tryRemoveTrivialPhi(*instr);
    }

    void SealBlock(TLabel blockLabel) {
        if (SealedBlocks.contains(blockLabel)) {
            return;
        }
        SealedBlocks.insert(blockLabel);

        auto maybeIncompletePhis = IncompletePhis.find(blockLabel);
        if (maybeIncompletePhis == IncompletePhis.end()) {
            return;
        }
        auto& incompletePhis = maybeIncompletePhis->second;
        for (auto& phi : incompletePhis) {
            AddPhiOperands(phi.Local, blockLabel, phi);
        }
    }

    void Run() {
        BuildCfg(Function);
        auto rpo = ComputeRPO(Function);
        ReachableBlocks.insert(rpo.begin(), rpo.end());
        AddPreexistingPhiUsers();
        std::vector<int> openPredCount(Function.Blocks.size());
        for (auto& block : Function.Blocks) {
            openPredCount[block.Label.Idx] = block.Pred.size();
            if (openPredCount[block.Label.Idx] == 0) {
                SealBlock(block.Label);
            }
        }

        // Pre-compute which locals are safe to promote
        ComputeLocalPromotable();

        // SSA conversion
        for (auto blockLabel : rpo) {
            auto& block = Function.Blocks[Function.GetBlockIdx(blockLabel)];
            for (auto& instr : block.Instrs) {
                switch (instr.Op) {
                    case "stre"_op: {
                        if (instr.OperandCount != 2) {
                            throw std::runtime_error("Store instruction must have exactly two operands");
                        }
                        if (instr.Operands[0].Type  == TOperand::EType::Slot) {
                            break;
                        }
                        int localIdx = instr.Operands[0].Local.Idx;
                        if (localIdx >= Function.ArgLocals.size() &&
                            (localIdx < (int)LocalPromotable.size() && LocalPromotable[localIdx])) {
                            auto valueTmp = Resolve(instr.Operands[1]);
                            if (IsStructLocal(localIdx) && !IsStructValueOperand(valueTmp)) {
                                // Pointer-backed struct stores stay in memory.
                                break;
                            }
                            instr.Clear();
                            WriteVariable(localIdx, blockLabel, valueTmp);
                        }
                        break;
                    }
                    case "load"_op: {
                        if (instr.OperandCount != 1) {
                            throw std::runtime_error("Load instruction must have exactly one operand");
                        }
                        if (instr.Operands[0].Type  == TOperand::EType::Slot) {
                            break;
                        }
                        if (instr.Operands[0].Type != TOperand::EType::Local) {
                            throw std::runtime_error("Load instruction operand must be a local");
                        }
                        int localIdx = instr.Operands[0].Local.Idx;
                        if (localIdx >= Function.ArgLocals.size() &&
                            (localIdx < (int)LocalPromotable.size() && LocalPromotable[localIdx])) {
                            auto valueTmp = ReadVariable(localIdx, blockLabel);
                            auto oldDest = instr.Dest;
                            instr.Clear();
                            Replace(oldDest, valueTmp);
                            CurrentDef[localIdx][blockLabel] = valueTmp;
                        }
                        break;
                    }
                    default: {
                        break;
                    }
                }
            }
            for (const auto& succ : block.Succ) {
                int s = succ.Idx;
                if (openPredCount[s] > 0) {
                    --openPredCount[s];
                    if (openPredCount[s] == 0) {
                        SealBlock(succ);
                    }
                }
            }
        }

        // Predecessors unreachable from entry never decrement openPredCount,
        // so some blocks may still be unsealed here. Force-seal them;
        // ReadVariable resolves contributions from such preds as `undef`.
        for (auto& block : Function.Blocks) {
            SealBlock(block.Label);
        }

        ResolveAllOperands();
    }

    // local -> (block -> tmp)
    std::unordered_map<int, std::map<TLabel, TOperand>> CurrentDef;
    // block -> incomplete phis
    std::map<TLabel, std::vector<PhiInfo>> IncompletePhis;
    // block indices
    std::set<TLabel> SealedBlocks;
    // Blocks reachable from entry
    std::set<TLabel> ReachableBlocks;
};

} // anonymous namespace

// Simple and Efficient Construction of Static Single Assignment Form
// Matthias Braun1, Sebastian Buchwald1, Sebastian Hack2, Roland Leissa2, Christoph Mallon2, and Andreas Zwinkau
void PromoteLocalsToSSA(TFunction& function, TModule& module, ESsaConstruction construction)
{
    if (construction == ESsaConstruction::Cytron) {
        NDetail::PromoteLocalsToSSACytron(function, module);
        return;
    }
    TSSABuilder(module, function).Run();
}

void PromoteLocalsToSSA(TModule& module, ESsaConstruction construction) {
    for (auto& function : module.Functions) {
        PromoteLocalsToSSA(function, module, construction);
    }
}

} // namespace NPasses
} // namespace NIR
} // namespace NQumir

#pragma once

#include <qumir/ir/builder.h>

#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQumir {
namespace NIR {
namespace NPasses {
namespace NDetail {

using namespace NLiterals;

// What the Braun and the Cytron builders share: which locals to promote, phi
// materialization, and the removal of trivial phis.
struct TSSABuilderBase {
    struct PhiInfo {
        int Local;
        TTmp DstTmp;
        std::vector<std::pair<TOperand, TLabel>> Incoming;
    };

    // A phi by block and position, not a TPhi*: appending a phi moves the others of its block,
    // but the pass never erases phis, so the indices stay valid.
    struct TPhiRef {
        int Block;
        int Index;
    };

    TSSABuilderBase(TModule& module, TFunction& function)
        : Module(module)
        , Function(function)
    {}

    void ComputeLocalPromotable() {
        LocalPromotable.assign(Function.LocalTypes.size(), true);
        for (auto& block : Function.Blocks) {
            for (auto& instr : block.Instrs) {
                // If a local's address is taken (lea local), don't promote that local to SSA.
                // Rationale: once the address escapes, the variable can be modified indirectly
                // via that pointer (pass-by-reference arguments, stores through the pointer,
                // or mutations in callees). Without alias/escape analysis we can't prove it is
                // safe to keep the value purely in SSA registers; otherwise we risk reading a
                // stale cached value after a call instead of the memory updated through the pointer.
                if (instr.Op == "lea"_op) {
                    if (instr.OperandCount >= 1 && instr.Operands[0].Type == TOperand::EType::Local) {
                        int localIdx = instr.Operands[0].Local.Idx;
                        if (localIdx >= 0 && localIdx < (int)LocalPromotable.size()) {
                            LocalPromotable[localIdx] = false;
                        }
                    }
                }
                if (instr.Op == "stre"_op
                    && instr.OperandCount == 2
                    && instr.Operands[0].Type == TOperand::EType::Local
                    && IsStructLocal(instr.Operands[0].Local.Idx)
                    && !IsStructValueOperand(instr.Operands[1]))
                {
                    int localIdx = instr.Operands[0].Local.Idx;
                    if (localIdx >= 0 && localIdx < (int)LocalPromotable.size()) {
                        LocalPromotable[localIdx] = false;
                    }
                }
            }
        }
    }

    bool IsStructLocal(int localIdx) const {
        if (localIdx < 0 || localIdx >= (int)Function.LocalTypes.size()) {
            return false;
        }
        const int typeId = Function.LocalTypes[localIdx];
        return typeId >= 0 && Module.Types.GetKind(typeId) == EKind::Struct;
    }

    bool IsStructValueOperand(const TOperand& op) const {
        const int typeId = OperandType(Function, Module, op);
        return typeId >= 0 && Module.Types.GetKind(typeId) == EKind::Struct;
    }

    TPhi* MaterializePhiInstr(TLabel blockLabel, const PhiInfo& ph) {
        const int blockIdx = Function.GetBlockIdx(blockLabel);
        auto& block = Function.Blocks[blockIdx];
        TPhi instr = {"phi"_op};
        instr.Dest = ph.DstTmp;
        // Args: [ (arg0, pred0), (arg1, pred1), ... ]
        instr.Operands.reserve(ph.Incoming.size() * 2);
        bool hasUndef = false;
        int typeId = -1;
        for (const auto& [value, label] : ph.Incoming) {
            if (value.Type == TOperand::EType::Imm) {
                auto& imm = value.Imm;
                if (Module.Types.GetKind(imm.TypeId) == EKind::Undef) {
                    hasUndef = true;
                } else {
                    typeId = imm.TypeId;
                }
            } else if (value.Type == TOperand::EType::Tmp) {
                typeId = Function.GetTmpType(value.Tmp.Idx);
            }
            instr.Operands.push_back(value);
            instr.Operands.push_back(label);
        }
        if (hasUndef && typeId >= 0) {
            // Replace undefs
            for (auto& op : instr.Operands) {
                if (op.Type == TOperand::EType::Imm) {
                    auto& imm = op.Imm;
                    if (Module.Types.GetKind(imm.TypeId) == EKind::Undef) {
                        imm.TypeId = typeId;
                    }
                }
            }
        }
        auto& phi = block.Phis.emplace_back(instr);
        AddPhiUsers(blockIdx, (int)block.Phis.size() - 1);
        return &phi;
    }

    void AddPhiUsers(int blockIdx, int phiIdx) {
        for (const auto& op : Function.Blocks[blockIdx].Phis[phiIdx].Operands) {
            // The operand may already be replaced: register under its current value, or the
            // phi would never be rechecked when that value is replaced in turn.
            auto resolved = Resolve(op);
            if (resolved.Type == TOperand::EType::Tmp) {
                PhiUsers[resolved.Tmp.Idx].push_back({blockIdx, phiIdx});
            }
        }
    }

    // Follows removed trivial phis and promoted loads to the value that replaced them.
    // Path compression keeps repeated lookups cheap.
    TOperand Resolve(TOperand value) {
        auto root = value;
        while (root.Type == TOperand::EType::Tmp) {
            auto it = Replaced.find(root.Tmp.Idx);
            if (it == Replaced.end()) {
                break;
            }
            root = it->second;
        }
        while (!(value == root)) {
            value = std::exchange(Replaced.find(value.Tmp.Idx)->second, root);
        }
        return root;
    }

    // Braun et al. 2013 (doi:10.1007/978-3-642-37051-9_6) reroute all uses at once through def-use
    // chains. Without them, Resolve() follows the replacement, phi users move to `to` for rechecks,
    // and Run() rewrites all operands at the end.
    std::vector<TPhiRef> Replace(TTmp from, TOperand to) {
        Replaced[from.Idx] = to;
        auto users = PhiUsers.extract(from.Idx);
        if (users.empty()) {
            return {};
        }
        if (to.Type == TOperand::EType::Tmp) {
            auto& toUsers = PhiUsers[to.Tmp.Idx];
            toUsers.insert(toUsers.end(), users.mapped().begin(), users.mapped().end());
        }
        return std::move(users.mapped());
    }

    TOperand tryRemoveTrivialPhi(TPhi& phi) {
        std::optional<TOperand> same;
        for (int i = 0; i < (int)phi.Operands.size(); ++i) {
            auto op = Resolve(phi.Operands[i]);
            if (op.Type == TOperand::EType::Label) {
                continue;
            }
            if (op == TOperand{phi.Dest}) {
                continue;
            }
            if (same.has_value()) {
                if (op == *same) {
                    continue;
                } else {
                    // not trivial
                    return TOperand{phi.Dest};
                }
            } else {
                same = op;
            }
        }
        if (!same) {
            // undef: TODO
            same = TOperand{TImm{0, Module.Types.I(EKind::Undef)}};
        }

        // Removed before its users: a user that becomes trivial can lead back
        // here, and `same` itself can be removed on the way.
        auto phiUsers = Replace(phi.Dest, *same);
        phi.Clear();

        // Try to recursively remove all phi users, which might have become trivial
        for (auto [blockIdx, phiIdx] : phiUsers) {
            auto& use = Function.Blocks[blockIdx].Phis[phiIdx];
            if (use.Op == "phi"_op) {
                tryRemoveTrivialPhi(use);
            }
        }
        return Resolve(*same);
    }

    void AddPreexistingPhiUsers() {
        // Phis that exist before the pass (if-expressions, short-circuit operators) are users too.
        for (int b = 0; b < (int)Function.Blocks.size(); ++b) {
            for (int i = 0; i < (int)Function.Blocks[b].Phis.size(); ++i) {
                AddPhiUsers(b, i);
            }
        }
    }

    void ResolveAllOperands() {
        // One linear rewrite of all operands instead of a function scan per replacement.
        for (auto& block : Function.Blocks) {
            for (auto& phi : block.Phis) {
                for (auto& op : phi.Operands) {
                    op = Resolve(op);
                }
            }
            for (auto& instr : block.Instrs) {
                for (int i = 0; i < instr.OperandCount; ++i) {
                    instr.Operands[i] = Resolve(instr.Operands[i]);
                }
            }
        }
    }

    TModule& Module;
    TFunction& Function;

    // Locals that are safe to promote (no address taken)
    std::vector<char> LocalPromotable;
    // Removed trivial phi or promoted load -> the operand that replaced it
    std::unordered_map<int, TOperand> Replaced;
    // Tmp -> phis that use it, rechecked when the tmp is replaced
    std::unordered_map<int, std::vector<TPhiRef>> PhiUsers;
};

void PromoteLocalsToSSACytron(TFunction& function, TModule& module);

} // namespace NDetail
} // namespace NPasses
} // namespace NIR
} // namespace NQumir

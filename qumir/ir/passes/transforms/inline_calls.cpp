#include "inline_calls.h"

#include <algorithm>
#include <cassert>
#include <vector>

namespace NQumir {
namespace NIR {
namespace NPasses {

using namespace NLiterals;

namespace {

// Nested inline functions multiply their size; a larger body stays a call.
constexpr size_t MaxInlineInstructions = 1000;

// A call frame starts zeroed, so an inlined entry zeroes the locals that the body may read
// before it stores them. Safe without it: a local stored earlier in the same block or in
// the entry block, and the result, which every jump to the exit block has stored.
std::vector<bool> LocalsToZero(const TFunction& function) {
    // The block of the last store seen; 0, the entry, dominates the rest.
    std::vector<int> storedIn(function.LocalTypes.size(), -1);
    for (auto arg : function.ArgLocals) {
        storedIn[arg.Idx] = 0;
    }
    std::vector<bool> result(function.LocalTypes.size(), false);
    for (int block = 0; block + 1 < (int)function.Blocks.size(); ++block) {
        for (const auto& instr : function.Blocks[block].Instrs) {
            for (int i = 0; i < instr.OperandCount; ++i) {
                if (instr.Operands[i].Type != TOperand::EType::Local) {
                    continue;
                }
                auto& stored = storedIn[instr.Operands[i].Local.Idx];
                if (i == 0 && instr.Op == "stre"_op) {
                    stored = stored == 0 ? 0 : block;
                } else if (stored != 0 && stored != block) {
                    result[instr.Operands[i].Local.Idx] = true;
                }
            }
        }
    }
    return result;
}

// Relies on the shape the frontend lowers a function to (LowerFunDecl): the entry block is
// label 0, has no phis and is no jump target; the last block is the exit with the only `ret`.
class TInliner {
public:
    explicit TInliner(TModule& module)
        : Module_(module)
        , State_(module.Functions.size(), EState::New)
        , ToZero_(module.Functions.size())
    {}

    void Run() {
        for (size_t index = 0; index < Module_.Functions.size(); ++index) {
            if (State_[index] == EState::New) {
                Visit(index);
            }
        }
    }

private:
    // Open and Recursive functions are on the walk's stack.
    enum class EState : uint8_t { New, Open, Recursive, Closed, Inlinable };

    // Depth-first over the call graph: a callee is final before it is copied. A function
    // called while on the stack closes a cycle and stays a call.
    void Visit(size_t index) {
        auto& function = Module_.Functions[index];
        State_[index] = EState::Open;
        if (function.Inline) {
            // Before the copies come: each of them zeroes its own locals.
            ToZero_[index] = LocalsToZero(function);
        }
        if (!function.IsCoroutine) {
            InlineInto(function);
        }
        State_[index] = State_[index] == EState::Open && IsInlinable(function) ? EState::Inlinable : EState::Closed;
    }

    bool IsInlinable(const TFunction& function) const {
        if (!function.Inline || function.IsCoroutine) {
            return false;
        }
        assert(function.Blocks.size() >= 2 && function.Blocks[0].Label.Idx == 0 && function.Blocks[0].Phis.empty());
        size_t size = 0;
        for (const auto& block : function.Blocks) {
            size += block.Instrs.size();
            for (const auto& instr : block.Instrs) {
                if (instr.Op == "await"_op) {
                    return false;
                }
            }
        }
        return size <= MaxInlineInstructions;
    }

    void InlineInto(TFunction& caller) {
        const int labelCount = caller.Blocks.size();
        assert(caller.NextLabelIdx == labelCount);
        // The label of the block that took over the terminator of a split block.
        std::vector<int> movedTo(labelCount, -1);
        std::vector<TBlock> blocks = std::move(caller.Blocks);
        caller.Blocks.clear();
        for (auto& source : blocks) {
            const int label = source.Label.Idx;
            const std::vector<TInstr> instrs = std::move(source.Instrs);
            source.Instrs.clear();
            caller.Blocks.push_back(std::move(source));
            // The copied body is final: the rest of the block goes on after it.
            for (const auto& instr : instrs) {
                caller.Blocks.back().Instrs.push_back(instr);
                if (instr.Op != "call"_op || instr.Operands[0].Type != TOperand::EType::Imm) {
                    continue;
                }
                auto it = Module_.SymIdToFuncIdx.find(instr.Operands[0].Imm.Value);
                if (it == Module_.SymIdToFuncIdx.end()) {
                    continue;
                }
                auto& state = State_[it->second];
                if (state == EState::New) {
                    Visit(it->second);
                } else if (state == EState::Open) {
                    state = EState::Recursive;
                }
                if (state == EState::Inlinable) {
                    InlineCall(caller, it->second);
                    movedTo[label] = caller.Blocks.back().Label.Idx;
                }
            }
        }
        if (caller.NextLabelIdx == labelCount) {
            return;
        }
        caller.CfgBuilt = false;
        // Only phis of the caller's own blocks name split blocks as predecessors.
        for (auto& block : caller.Blocks) {
            if (block.Label.Idx >= labelCount) {
                continue;
            }
            for (auto& phi : block.Phis) {
                for (auto& operand : phi.Operands) {
                    if (operand.Type == TOperand::EType::Label && movedTo[operand.Label.Idx] >= 0) {
                        operand.Label.Idx = movedTo[operand.Label.Idx];
                    }
                }
            }
        }
    }

    // Replaces the call that ends the last block of the caller: the `arg`s become stores to
    // the parameters, the entry block follows them, and the copied exit block is the new
    // last block, where the caller goes on.
    void InlineCall(TFunction& caller, int calleeIndex) {
        const auto& callee = Module_.Functions[calleeIndex];
        // Debug info is collected at -O0 only, and the hosts run this pass above it.
        assert(!Module_.DebugOptions.CollectMetadata());
        const int head = caller.Blocks.size() - 1;
        const int headLabel = caller.Blocks[head].Label.Idx;
        const TInstr call = caller.Blocks[head].Instrs.back();
        caller.Blocks[head].Instrs.pop_back();
        const int argCount = callee.ArgLocals.size();
        const int localBase = caller.LocalTypes.size();
        const int tmpBase = caller.NextTmpIdx;
        assert((int)caller.TmpTypes.size() <= tmpBase && (int)callee.TmpTypes.size() <= callee.NextTmpIdx);
        // The entry block joins the head, so the other labels shift down by one.
        const int labelBase = caller.NextLabelIdx - 1;
        const auto& exit = callee.Blocks.back();
        const auto& ret = exit.Instrs.back();
        assert(ret.Op == "ret"_op && (ret.OperandCount == 0 || ret.Operands[0].Type == TOperand::EType::Tmp));
        // The returned tmp becomes the call's tmp; a struct comes back as its address.
        const int returned = ret.OperandCount > 0 && call.Dest.Idx >= 0 ? ret.Operands[0].Tmp.Idx : -1;
        assert(call.Dest.Idx < 0 || (returned >= 0 && caller.GetType(call.Dest) == callee.ReturnTypeId));

        caller.LocalTypes.insert(caller.LocalTypes.end(), callee.LocalTypes.begin(), callee.LocalTypes.end());
        caller.TmpTypes.resize(tmpBase + callee.NextTmpIdx, -1);
        std::copy(callee.TmpTypes.begin(), callee.TmpTypes.end(), caller.TmpTypes.begin() + tmpBase);
        caller.NextTmpIdx = tmpBase + callee.NextTmpIdx;
        caller.NextLabelIdx += callee.Blocks.size() - 1;
        if (returned >= 0) {
            caller.SetType(call.Dest, callee.GetTmpType(returned));
        }

        auto& instrs = caller.Blocks[head].Instrs;
        assert((int)instrs.size() >= argCount);
        for (int i = 0; i < argCount; ++i) {
            // The frontend emits the arguments right before the call, with the parameter
            // types; a struct passed by value is its address.
            auto& arg = instrs[instrs.size() - argCount + i];
            assert(arg.Op == "arg"_op && callee.ArgLocals[i].Idx == i);
            [[maybe_unused]] const int argType = OperandType(caller, Module_, arg.Operands[0]);
            assert(argType == callee.LocalTypes[i]
                || (Module_.Types.GetKind(callee.LocalTypes[i]) == EKind::Struct && Module_.Types.IsPointer(argType)));
            arg = MakeInstr("stre"_op, {TLocal{localBase + i}, arg.Operands[0]});
        }
        for (int i = 0; i < (int)ToZero_[calleeIndex].size(); ++i) {
            if (ToZero_[calleeIndex][i]) {
                EmitZero(caller, caller.Blocks[head], TLocal{localBase + i}, callee.LocalTypes[i]);
            }
        }

        auto tmp = [&](int idx) {
            return idx < 0 ? idx : idx == returned ? call.Dest.Idx : idx + tmpBase;
        };
        auto remap = [&](TOperand& operand) {
            if (operand.Type == TOperand::EType::Tmp) {
                operand.Tmp.Idx = tmp(operand.Tmp.Idx);
            } else if (operand.Type == TOperand::EType::Local) {
                operand.Local.Idx += localBase;
            } else if (operand.Type == TOperand::EType::Label) {
                operand.Label.Idx = operand.Label.Idx == 0 ? headLabel : operand.Label.Idx + labelBase;
            }
        };
        for (const auto& source : callee.Blocks) {
            if (&source != &callee.Blocks[0]) {
                caller.Blocks.push_back({.Label = TLabel{source.Label.Idx + labelBase}});
            }
            auto& copy = caller.Blocks.back();
            for (auto phi : source.Phis) {
                phi.Dest.Idx = tmp(phi.Dest.Idx);
                for (auto& operand : phi.Operands) {
                    remap(operand);
                }
                copy.Phis.push_back(std::move(phi));
            }
            for (auto instr : source.Instrs) {
                if (instr.Op == "ret"_op) {
                    assert(&source == &exit);
                    break;
                }
                instr.Dest.Idx = tmp(instr.Dest.Idx);
                for (int i = 0; i < instr.OperandCount; ++i) {
                    assert(instr.Operands[i].Type != TOperand::EType::Label || instr.Operands[i].Label.Idx != 0);
                    remap(instr.Operands[i]);
                }
                copy.Instrs.push_back(instr);
            }
        }
    }

    // Zero values in the form the frontend emits them: an immediate, a pointer
    // moved from an integer, a struct copied from a zeroed stack slot.
    void EmitZero(TFunction& caller, TBlock& block, TLocal local, int typeId) {
        auto& types = Module_.Types;
        const int i64 = types.I(EKind::I64);
        if (types.GetKind(typeId) == EKind::Struct) {
            const TTmp zero{caller.NextTmpIdx++};
            caller.SetType(zero, types.Ptr(typeId));
            block.Instrs.push_back(MakeInstr("salloc"_op, {TImm{types.SizeInBytes(typeId), i64}}, zero));
            block.Instrs.push_back(MakeInstr("stre"_op, {local, zero}));
        } else if (types.IsPointer(typeId)) {
            const TTmp zero{caller.NextTmpIdx++};
            caller.SetType(zero, typeId);
            block.Instrs.push_back(MakeInstr("mov"_op, {TImm{0, i64}}, zero));
            block.Instrs.push_back(MakeInstr("stre"_op, {local, zero}));
        } else {
            block.Instrs.push_back(MakeInstr("stre"_op, {local, TImm{0, typeId}}));
        }
    }

    TModule& Module_;
    std::vector<EState> State_;
    std::vector<std::vector<bool>> ToZero_;
};

} // namespace

void InlineCalls(TModule& module) {
    TInliner(module).Run();
}

} // namespace NPasses
} // namespace NIR
} // namespace NQumir

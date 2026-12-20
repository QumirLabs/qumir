#include "locals2ssa_common.h"

#include <qumir/ir/passes/analysis/cfg.h>

#include <stdexcept>
#include <utility>
#include <vector>

namespace NQumir {
namespace NIR {
namespace NPasses {
namespace NDetail {

namespace {

// An incoming slot of a successor's phis: pair `Position` of the phis of block `Block`.
struct TPhiSlot {
    int Block;
    int Position;
};

// Cytron et al. 1991 (doi:10.1145/115372.115320): phis at the iterated dominance frontiers of the
// stores, then one renaming walk over the dominator tree, so a load costs O(1).
struct TCytronSSABuilder : TSSABuilderBase {
    TCytronSSABuilder(TModule& module, TFunction& function)
        : TSSABuilderBase(module, function)
    {}

    bool IsPromoted(int localIdx) const {
        return localIdx >= (int)Function.ArgLocals.size()
            && localIdx < (int)LocalPromotable.size()
            && LocalPromotable[localIdx];
    }

    // Cooper, Harvey, Kennedy, "A Simple, Fast Dominance Algorithm", 2001: immediate dominators
    // by iteration in reverse postorder, then dominance frontiers from the join blocks.
    void ComputeDominators(const std::vector<TLabel>& rpo) {
        const int blockCount = Function.Blocks.size();
        RpoIndex.assign(blockCount, -1);
        RpoBlocks.clear();
        for (auto label : rpo) {
            const int block = Function.GetBlockIdx(label);
            RpoIndex[block] = RpoBlocks.size();
            RpoBlocks.push_back(block);
        }
        std::vector<std::vector<int>> preds(blockCount);
        for (int block : RpoBlocks) {
            for (auto label : Function.Blocks[block].Pred) {
                const int pred = Function.GetBlockIdx(label);
                if (RpoIndex[pred] >= 0) {
                    preds[block].push_back(pred);
                }
            }
        }
        const int entry = RpoBlocks.front();
        if (!preds[entry].empty()) {
            // The entry has no incoming slot for the values a function starts with.
            throw std::runtime_error("the entry block of " + Function.Name + " has predecessors");
        }

        Idom.assign(blockCount, -1);
        Idom[entry] = entry;
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t i = 1; i < RpoBlocks.size(); ++i) {
                const int block = RpoBlocks[i];
                int idom = -1;
                for (int pred : preds[block]) {
                    if (Idom[pred] < 0) {
                        continue;
                    }
                    idom = (idom < 0)
                        ? pred
                        : Intersect(pred, idom);
                }
                if (Idom[block] != idom) {
                    Idom[block] = idom;
                    changed = true;
                }
            }
        }

        DomChildren.assign(blockCount, {});
        for (size_t i = 1; i < RpoBlocks.size(); ++i) {
            DomChildren[Idom[RpoBlocks[i]]].push_back(RpoBlocks[i]);
        }

        Frontier.assign(blockCount, {});
        for (int block : RpoBlocks) {
            if (preds[block].size() < 2) {
                continue;
            }
            for (int pred : preds[block]) {
                for (int runner = pred; runner != Idom[block]; runner = Idom[runner]) {
                    auto& frontier = Frontier[runner];
                    if (!frontier.empty() && frontier.back() == block) {
                        // An earlier predecessor walked on from here to the dominator already.
                        break;
                    }
                    frontier.push_back(block);
                }
            }
        }
    }

    int Intersect(int left, int right) const {
        while (left != right) {
            while (RpoIndex[left] > RpoIndex[right]) {
                left = Idom[left];
            }
            while (RpoIndex[right] > RpoIndex[left]) {
                right = Idom[right];
            }
        }
        return left;
    }

    // Semi-pruned (Briggs et al. 1998): only a local that some block loads before storing it
    // can need a phi.
    void PlacePhis() {
        const int localCount = Function.LocalTypes.size();
        const int blockCount = Function.Blocks.size();
        std::vector<std::vector<int>> defBlocks(localCount);
        std::vector<char> crossesBlocks(localCount, false);
        std::vector<int> storedIn(localCount, -1);
        for (int block : RpoBlocks) {
            for (const auto& instr : Function.Blocks[block].Instrs) {
                if (instr.OperandCount < 1 || instr.Operands[0].Type != TOperand::EType::Local) {
                    continue;
                }
                const int local = instr.Operands[0].Local.Idx;
                if (!IsPromoted(local)) {
                    continue;
                }
                if (instr.Op == "stre"_op && storedIn[local] != block) {
                    storedIn[local] = block;
                    defBlocks[local].push_back(block);
                } else if (instr.Op == "load"_op && storedIn[local] != block) {
                    crossesBlocks[local] = true;
                }
            }
        }

        Placed.assign(blockCount, {});
        std::vector<int> hasPhi(blockCount, -1);
        std::vector<int> queued(blockCount, -1);
        std::vector<int> worklist;
        for (int local = 0; local < localCount; ++local) {
            if (!crossesBlocks[local]) {
                continue;
            }
            worklist = defBlocks[local];
            for (int block : worklist) {
                queued[block] = local;
            }
            while (!worklist.empty()) {
                const int block = worklist.back();
                worklist.pop_back();
                for (int join : Frontier[block]) {
                    if (hasPhi[join] == local) {
                        continue;
                    }
                    hasPhi[join] = local;
                    AddPhi(join, local);
                    if (queued[join] != local) {
                        queued[join] = local;
                        worklist.push_back(join);
                    }
                }
            }
        }

        // Each block fills the slots it has in the phis of its successors.
        PhiSlots.assign(blockCount, {});
        for (int block = 0; block < blockCount; ++block) {
            if (Placed[block].empty()) {
                continue;
            }
            int position = 0;
            for (auto label : Function.Blocks[block].Pred) {
                PhiSlots[Function.GetBlockIdx(label)].push_back({block, position++});
            }
        }
    }

    void AddPhi(int blockIdx, int local) {
        PhiInfo phi {
            .Local = local,
            .DstTmp = TTmp{Function.NextTmpIdx++},
        };
        Function.SetType(phi.DstTmp, Function.LocalTypes[local]);
        // An unreachable predecessor stays undef.
        for (auto pred : Function.Blocks[blockIdx].Pred) {
            phi.Incoming.push_back({TOperand{TImm{0, Module.Types.I(EKind::Undef)}}, pred});
        }
        Placed[blockIdx].push_back(std::move(phi));
    }

    // Walks the dominator tree in preorder with the current value of every local; a block's
    // changes are undone when the walk leaves its subtree.
    void Rename() {
        Current.assign(Function.LocalTypes.size(), TOperand{TImm{0, Module.Types.I(EKind::Undef)}});
        struct TFrame {
            int Block;
            size_t Child;
            size_t UndoSize;
        };
        std::vector<TFrame> stack{{RpoBlocks.front(), 0, 0}};
        RenameBlock(RpoBlocks.front());
        while (!stack.empty()) {
            auto& frame = stack.back();
            const auto& children = DomChildren[frame.Block];
            if (frame.Child < children.size()) {
                const int child = children[frame.Child++];
                stack.push_back({child, 0, Undo.size()});
                RenameBlock(child);
                continue;
            }
            while (Undo.size() > frame.UndoSize) {
                Current[Undo.back().first] = Undo.back().second;
                Undo.pop_back();
            }
            stack.pop_back();
        }
    }

    void SetCurrent(int local, TOperand value) {
        Undo.emplace_back(local, Current[local]);
        Current[local] = value;
    }

    void RenameBlock(int blockIdx) {
        for (const auto& phi : Placed[blockIdx]) {
            SetCurrent(phi.Local, phi.DstTmp);
        }
        for (auto& instr : Function.Blocks[blockIdx].Instrs) {
            switch (instr.Op) {
                case "stre"_op: {
                    if (instr.OperandCount != 2) {
                        throw std::runtime_error("Store instruction must have exactly two operands");
                    }
                    if (instr.Operands[0].Type == TOperand::EType::Slot) {
                        break;
                    }
                    int localIdx = instr.Operands[0].Local.Idx;
                    if (IsPromoted(localIdx)) {
                        auto value = Resolve(instr.Operands[1]);
                        if (IsStructLocal(localIdx) && !IsStructValueOperand(value)) {
                            // Pointer-backed struct stores stay in memory.
                            break;
                        }
                        instr.Clear();
                        SetCurrent(localIdx, value);
                    }
                    break;
                }
                case "load"_op: {
                    if (instr.OperandCount != 1) {
                        throw std::runtime_error("Load instruction must have exactly one operand");
                    }
                    if (instr.Operands[0].Type == TOperand::EType::Slot) {
                        break;
                    }
                    if (instr.Operands[0].Type != TOperand::EType::Local) {
                        throw std::runtime_error("Load instruction operand must be a local");
                    }
                    int localIdx = instr.Operands[0].Local.Idx;
                    if (IsPromoted(localIdx)) {
                        auto dest = instr.Dest;
                        instr.Clear();
                        Replace(dest, Current[localIdx]);
                    }
                    break;
                }
                default: {
                    break;
                }
            }
        }
        for (auto [succ, position] : PhiSlots[blockIdx]) {
            for (auto& phi : Placed[succ]) {
                phi.Incoming[position].first = Current[phi.Local];
            }
        }
    }

    // Semi-pruned placement also puts phis where a local is dead (a loop header for a temporary
    // of the body); keep only the placed phis that a non-phi use or a kept phi reads.
    void RemoveDeadPhis() {
        std::vector<int> placedOf(Function.NextTmpIdx, -1);
        std::vector<TPhiRef> placed;
        std::vector<int> firstPlaced(Function.Blocks.size(), 0);
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            const auto& phis = Function.Blocks[block].Phis;
            firstPlaced[block] = phis.size() - PlacedIndex[block].size();
            for (int index : PlacedIndex[block]) {
                if (phis[index].Op == "phi"_op) {
                    placedOf[phis[index].Dest.Idx] = placed.size();
                    placed.push_back({block, index});
                }
            }
        }
        std::vector<char> live(placed.size(), false);
        std::vector<int> worklist;
        auto use = [&](const TOperand& op) {
            auto value = Resolve(op);
            if (value.Type != TOperand::EType::Tmp || value.Tmp.Idx >= (int)placedOf.size()) {
                return;
            }
            const int id = placedOf[value.Tmp.Idx];
            if (id >= 0 && !live[id]) {
                live[id] = true;
                worklist.push_back(id);
            }
        };
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            const auto& phis = Function.Blocks[block].Phis;
            for (int i = 0; i < firstPlaced[block]; ++i) {
                for (const auto& op : phis[i].Operands) {
                    use(op);
                }
            }
            for (const auto& instr : Function.Blocks[block].Instrs) {
                for (int i = 0; i < instr.OperandCount; ++i) {
                    use(instr.Operands[i]);
                }
            }
        }
        while (!worklist.empty()) {
            const auto ref = placed[worklist.back()];
            worklist.pop_back();
            for (const auto& op : Function.Blocks[ref.Block].Phis[ref.Index].Operands) {
                use(op);
            }
        }
        for (size_t id = 0; id < placed.size(); ++id) {
            if (!live[id]) {
                Function.Blocks[placed[id].Block].Phis[placed[id].Index].Clear();
            }
        }
    }

    void Run() {
        BuildCfg(Function);
        const auto rpo = ComputeRPO(Function);
        AddPreexistingPhiUsers();
        ComputeLocalPromotable();
        ComputeDominators(rpo);
        PlacePhis();
        Rename();

        PlacedIndex.assign(Function.Blocks.size(), {});
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            for (const auto& phi : Placed[block]) {
                MaterializePhiInstr(Function.Blocks[block].Label, phi);
                PlacedIndex[block].push_back(Function.Blocks[block].Phis.size() - 1);
            }
        }
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            for (int index : PlacedIndex[block]) {
                auto& phi = Function.Blocks[block].Phis[index];
                if (phi.Op == "phi"_op) {
                    tryRemoveTrivialPhi(phi);
                }
            }
        }
        RemoveDeadPhis();
        ResolveAllOperands();
    }

    // Reachable blocks in reverse postorder, and the position of a block there (-1: unreachable)
    std::vector<int> RpoBlocks;
    std::vector<int> RpoIndex;
    std::vector<int> Idom;
    std::vector<std::vector<int>> DomChildren;
    std::vector<std::vector<int>> Frontier;
    // block -> the phis placed there, and their positions in the block once materialized
    std::vector<std::vector<PhiInfo>> Placed;
    std::vector<std::vector<int>> PlacedIndex;
    // block -> its incoming slots in the placed phis of its successors
    std::vector<std::vector<TPhiSlot>> PhiSlots;
    // local -> its value at the current point of the renaming walk
    std::vector<TOperand> Current;
    std::vector<std::pair<int, TOperand>> Undo;
};

} // anonymous namespace

void PromoteLocalsToSSACytron(TFunction& function, TModule& module) {
    TCytronSSABuilder(module, function).Run();
}

} // namespace NDetail
} // namespace NPasses
} // namespace NIR
} // namespace NQumir

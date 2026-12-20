#include "locals2ssa.h"
#include "qumir/ir/builder.h"

#include <qumir/ir/passes/analysis/cfg.h>

#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQumir {
namespace NIR {

using namespace NLiterals;

namespace NPasses {

namespace {

// A phi by block and position, not a TPhi*: appending a phi moves the others of its block,
// but the pass never erases phis, so the indices stay valid.
struct TPhiRef {
    int Block;
    int Index;
};

// A phi the pass placed for a local, by its position in the block.
struct TPlacedPhi {
    int Local;
    int Index;
};

// An incoming slot of a successor's phis: operand pair `Position` of block `Block`.
struct TPhiSlot {
    int Block;
    int Position;
};

// Places phis at the iterated dominance frontiers of the stores and renames the loads in one walk
// over the dominator tree: Cytron et al., "Efficiently Computing Static Single Assignment Form and
// the Control Dependence Graph", TOPLAS 1991, doi:10.1145/115372.115320. A load costs O(1); the
// on-demand look-ups of Braun et al. (CC 2013) visit every block between a load and its store, so a
// loop over many locals cost locals x blocks.
struct TSSABuilder {
    TSSABuilder(TModule& module, TFunction& function)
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

    bool IsPromoted(int localIdx) const {
        return localIdx >= (int)Function.ArgLocals.size()
            && localIdx < (int)LocalPromotable.size()
            && LocalPromotable[localIdx];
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

    TOperand Undef() const {
        return TOperand{TImm{0, Module.Types.I(EKind::Undef)}};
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
                    idom = idom < 0 ? pred : Intersect(pred, idom);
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

    // Semi-pruned placement (Briggs et al., "Practical Improvements to the Construction and
    // Destruction of Static Single Assignment Form", SP&E 1998,
    // doi:10.1002/(SICI)1097-024X(19980710)28:8<859::AID-SPE188>3.0.CO;2-8): only a local that some
    // block loads before storing it can need a phi.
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

        PlacedPhis.assign(blockCount, {});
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
            if (PlacedPhis[block].empty()) {
                continue;
            }
            int position = 0;
            for (auto label : Function.Blocks[block].Pred) {
                PhiSlots[Function.GetBlockIdx(label)].push_back({block, position++});
            }
        }
    }

    void AddPhi(int blockIdx, int local) {
        auto& block = Function.Blocks[blockIdx];
        TPhi phi = {"phi"_op};
        phi.Dest = TTmp{Function.NextTmpIdx++};
        Function.SetType(phi.Dest, Function.LocalTypes[local]);
        // Args: [ (arg0, pred0), (arg1, pred1), ... ]; an unreachable predecessor stays undef.
        phi.Operands.reserve(block.Pred.size() * 2);
        for (auto pred : block.Pred) {
            phi.Operands.push_back(Undef());
            phi.Operands.push_back(pred);
        }
        PlacedPhis[blockIdx].push_back({local, (int)block.Phis.size()});
        block.Phis.push_back(std::move(phi));
    }

    // Walks the dominator tree in preorder with the current value of every local; a block's
    // changes are undone when the walk leaves its subtree.
    void Rename() {
        Current.assign(Function.LocalTypes.size(), Undef());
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
        auto& block = Function.Blocks[blockIdx];
        for (auto [local, index] : PlacedPhis[blockIdx]) {
            SetCurrent(local, TOperand{block.Phis[index].Dest});
        }
        for (auto& instr : block.Instrs) {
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
                        Replaced[dest.Idx] = Current[localIdx];
                    }
                    break;
                }
                default: {
                    break;
                }
            }
        }
        for (auto [succ, position] : PhiSlots[blockIdx]) {
            auto& phis = Function.Blocks[succ].Phis;
            for (auto [local, index] : PlacedPhis[succ]) {
                phis[index].Operands[2 * position] = Current[local];
            }
        }
    }

    // An undef incoming value takes the phi's type, as the VM and the backends expect.
    void TypeUndefOperands(TPhi& phi) {
        bool hasUndef = false;
        int typeId = -1;
        for (const auto& value : phi.Operands) {
            if (value.Type == TOperand::EType::Imm) {
                if (Module.Types.GetKind(value.Imm.TypeId) == EKind::Undef) {
                    hasUndef = true;
                } else {
                    typeId = value.Imm.TypeId;
                }
            } else if (value.Type == TOperand::EType::Tmp) {
                typeId = Function.GetTmpType(value.Tmp.Idx);
            }
        }
        if (!hasUndef || typeId < 0) {
            return;
        }
        for (auto& op : phi.Operands) {
            if (op.Type == TOperand::EType::Imm && Module.Types.GetKind(op.Imm.TypeId) == EKind::Undef) {
                op.Imm.TypeId = typeId;
            }
        }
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

    // Minimal placement also puts phis where a local is dead (a loop header for a temporary
    // of the body); keep only the placed phis that a non-phi use or a kept phi reads.
    void RemoveDeadPhis() {
        std::vector<int> placedOf(Function.NextTmpIdx, -1);
        std::vector<TPhiRef> placed;
        std::vector<int> firstPlaced(Function.Blocks.size(), 0);
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            const auto& phis = Function.Blocks[block].Phis;
            firstPlaced[block] = phis.size() - PlacedPhis[block].size();
            for (auto [local, index] : PlacedPhis[block]) {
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
        ComputeLocalPromotable();
        ComputeDominators(rpo);
        PlacePhis();
        Rename();

        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            for (auto [local, index] : PlacedPhis[block]) {
                TypeUndefOperands(Function.Blocks[block].Phis[index]);
            }
        }
        // Phis that exist before the pass (if-expressions, short-circuit operators) are users too.
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            for (int i = 0; i < (int)Function.Blocks[block].Phis.size(); ++i) {
                AddPhiUsers(block, i);
            }
        }
        for (int block = 0; block < (int)Function.Blocks.size(); ++block) {
            for (auto [local, index] : PlacedPhis[block]) {
                auto& phi = Function.Blocks[block].Phis[index];
                if (phi.Op == "phi"_op) {
                    tryRemoveTrivialPhi(phi);
                }
            }
        }
        RemoveDeadPhis();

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
    // Reachable blocks in reverse postorder, and the position of a block there (-1: unreachable)
    std::vector<int> RpoBlocks;
    std::vector<int> RpoIndex;
    std::vector<int> Idom;
    std::vector<std::vector<int>> DomChildren;
    std::vector<std::vector<int>> Frontier;
    // block -> the phis placed there
    std::vector<std::vector<TPlacedPhi>> PlacedPhis;
    // block -> its incoming slots in the placed phis of its successors
    std::vector<std::vector<TPhiSlot>> PhiSlots;
    // local -> its value at the current point of the renaming walk
    std::vector<TOperand> Current;
    std::vector<std::pair<int, TOperand>> Undo;
    // Removed trivial phi or promoted load -> the operand that replaced it
    std::unordered_map<int, TOperand> Replaced;
    // Tmp -> phis that use it, rechecked when the tmp is replaced
    std::unordered_map<int, std::vector<TPhiRef>> PhiUsers;
};

} // anonymous namespace

void PromoteLocalsToSSA(TFunction& function, TModule& module)
{
    TSSABuilder(module, function).Run();
}

void PromoteLocalsToSSA(TModule& module) {
    for (auto& function : module.Functions) {
        PromoteLocalsToSSA(function, module);
    }
}

} // namespace NPasses
} // namespace NIR
} // namespace NQumir

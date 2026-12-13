#include "const_fold.h"

#include <qumir/ir/wrap_arith.h>

#include <bit>
#include <type_traits>
#include <unordered_map>

namespace NQumir {
namespace NIR {
namespace NPasses {

using namespace NLiterals;

void ConstFold(TFunction& function, TModule& module) {
    std::unordered_map<int, std::vector<TInstr*>> users; // tmp idx -> instr
    std::unordered_map<int, std::vector<TPhi*>> phiUsers; // tmp idx -> phi

    auto calcUsers = [&]() {
        for (auto& block : function.Blocks) {
            for (auto& instr : block.Instrs) {
                for (int i = 0; i < instr.Size(); ++i) {
                    const auto& op = instr.Operands[i];
                    if (op.Type == TOperand::EType::Tmp) {
                        users[op.Tmp.Idx].push_back(&instr);
                    }
                }
            }
            for (auto& phi : block.Phis) {
                for (int i = 0; i < phi.Size(); ++i) {
                    const auto& op = phi.Operands[i];
                    if (op.Type == TOperand::EType::Tmp) {
                        phiUsers[op.Tmp.Idx].push_back(&phi);
                    }
                }
            }
        }
    };

    calcUsers();

    auto replaceTmpWithOp = [&](TTmp tmp, TOperand imm) {
        // Replace all uses of tmp with imm
        if (users.count(tmp.Idx)) {
            for (auto instr : users[tmp.Idx]) {
                for (int i = 0; i < instr->Size(); ++i) {
                    auto& op = instr->Operands[i];
                    if (op == tmp) {
                        op = imm;
                    }
                }
            }
            users.erase(tmp.Idx);
        }
        if (phiUsers.count(tmp.Idx)) {
            for (auto phi : phiUsers[tmp.Idx]) {
                for (int i = 0; i < phi->Size(); ++i) {
                    auto& op = phi->Operands[i];
                    if (op == tmp) {
                        op = imm;
                    }
                }
            }
            phiUsers.erase(tmp.Idx);
        }
    };

    auto canReplaceWithOp = [&](TTmp tmp, const TOperand& op) {
        return function.GetType(tmp) == OperandType(function, module, op);
    };

    // Integer operands hold values of their declared width (see ExtendToWord); shift
    // counts are masked with that width - 1, as in every backend.
    auto applyBinOp = [&](TOp op, auto v1, auto v2, uint64_t shiftMask) -> std::optional<decltype(v1)> {
        using T = decltype(v1);
        // Integers wrap like the VM and LLVM backends; signed overflow is UB.
        if (op == "+"_op) {
            if constexpr (std::is_integral_v<T>) return TWrapPlus<T>{}(v1, v2);
            else return v1 + v2;
        }
        if (op == "-"_op) {
            if constexpr (std::is_integral_v<T>) return TWrapMinus<T>{}(v1, v2);
            else return v1 - v2;
        }
        if (op == "*"_op) {
            if constexpr (std::is_integral_v<T>) return TWrapMultiplies<T>{}(v1, v2);
            else return v1 * v2;
        }
        if (op == "/"_op) {
            if constexpr (std::is_integral_v<T>) {
                // Same defined results as the VM and the JIT: x / 0 == 0, MIN / -1 == MIN.
                if (v2 == 0) return T{0};
                if constexpr (std::is_signed_v<T>) {
                    if (v2 == -1) return WrapNeg<T>(v1);
                }
                return v1 / v2;
            } else {
                if (v2 == 0) return std::nullopt;
                return v1 / v2;
            }
        }
        if constexpr (std::is_integral_v<decltype(v1)>) {
            if (op == "&"_op) return v1 & v2;
            if (op == "|"_op) return v1 | v2;
            if (op == "^"_op) return v1 ^ v2;
            if (op == "<<"_op) {
                auto lhs = static_cast<uint64_t>(v1);
                auto shift = static_cast<uint64_t>(v2) & shiftMask;
                return static_cast<decltype(v1)>(lhs << shift);
            }
            if (op == ">>"_op) {
                auto shift = static_cast<uint64_t>(v2) & shiftMask;
                return static_cast<decltype(v1)>(v1 >> shift);
            }
        }
        return std::nullopt;
    };

    auto processInstr = [&](TInstr& instr) -> bool {
        auto& op = instr.Op;
        if (!(op == "+"_op || op == "-"_op ||
            op == "*"_op || op == "/"_op ||
            op == "&"_op || op == "|"_op || op == "^"_op ||
            op == "<<"_op || op == ">>"_op || op == "~"_op))
        {
            return false;
        }

        auto destTypeId = function.GetType(instr.Dest);

        // Scalar immediates cannot represent complete vectors or 128-bit values.
        auto needsWideValue = [&](int typeId) {
            if (typeId < 0) {
                return false;
            }
            auto kind = module.Types.GetKind(typeId);
            return kind == EKind::I128 || kind == EKind::U128 || kind == EKind::Vec;
        };
        if (needsWideValue(destTypeId)) {
            return false;
        }
        for (size_t i = 0; i < instr.OperandCount; ++i) {
            if (needsWideValue(OperandType(function, module, instr.Operands[i]))) {
                return false;
            }
        }

        if (op == "~"_op) {
            if (instr.OperandCount != 1 || instr.Operands[0].Type != TOperand::EType::Imm) {
                return false;
            }
            if (!module.Types.IsInteger(instr.Operands[0].Imm.TypeId)) {
                return false;
            }
            auto v = std::bit_cast<int64_t>(~static_cast<uint64_t>(instr.Operands[0].Imm.Value));
            replaceTmpWithOp(instr.Dest, TImm{ExtendToWord(module.Types.GetKind(destTypeId), v), destTypeId});
            instr.Clear();
            return true;
        }

        if (instr.Operands[0].Type == TOperand::EType::Imm &&
            instr.Operands[1].Type == TOperand::EType::Imm)
        {
            if ((module.Types.IsInteger(instr.Operands[0].Imm.TypeId) || module.Types.IsPointer(instr.Operands[0].Imm.TypeId)) &&
                (module.Types.IsInteger(instr.Operands[1].Imm.TypeId) || module.Types.IsPointer(instr.Operands[1].Imm.TypeId)))
            {
                const auto destKind = module.Types.GetKind(destTypeId);
                // As the backends read an operand: in its own width, then converted to the result type.
                auto valueOf = [&](const TImm& imm) {
                    return ExtendToWord(destKind, ExtendToWord(module.Types.GetKind(imm.TypeId), imm.Value));
                };
                auto v1 = valueOf(instr.Operands[0].Imm);
                auto v2 = valueOf(instr.Operands[1].Imm);
                const uint64_t shiftMask = module.Types.IsPointer(destTypeId)
                    ? 63
                    : module.Types.SizeInBytes(destTypeId) * 8 - 1;
                int64_t v;
                if (module.Types.IsUnsigned(destTypeId)) {
                    // Division and right shift differ by signedness, so an
                    // unsigned destination must fold in unsigned arithmetic.
                    auto result = applyBinOp(op, static_cast<uint64_t>(v1), static_cast<uint64_t>(v2), shiftMask);
                    if (!result) {
                        return false;
                    }
                    v = std::bit_cast<int64_t>(*result);
                } else if (auto result = applyBinOp(op, v1, v2, shiftMask)) {
                    v = *result;
                } else {
                    return false;
                }
                replaceTmpWithOp(instr.Dest, TImm{ExtendToWord(destKind, v), destTypeId});
                instr.Clear();
                return true;
            }
            if (module.Types.IsFloat(instr.Operands[0].Imm.TypeId) &&
                module.Types.IsFloat(instr.Operands[1].Imm.TypeId))
            {
                int64_t v;
                if (module.Types.GetKind(destTypeId) == EKind::F32) {
                    auto v1 = std::bit_cast<float>(static_cast<uint32_t>(instr.Operands[0].Imm.Value));
                    auto v2 = std::bit_cast<float>(static_cast<uint32_t>(instr.Operands[1].Imm.Value));
                    auto result = applyBinOp(op, v1, v2, 0);
                    if (!result) {
                        return false;
                    }
                    v = static_cast<int64_t>(std::bit_cast<uint32_t>(*result));
                } else {
                    double v1 = std::bit_cast<double>(instr.Operands[0].Imm.Value);
                    double v2 = std::bit_cast<double>(instr.Operands[1].Imm.Value);
                    auto result = applyBinOp(op, v1, v2, 0);
                    if (!result) {
                        return false;
                    }
                    v = std::bit_cast<int64_t>(*result);
                }
                replaceTmpWithOp(instr.Dest, TImm{v, destTypeId});
                instr.Clear();
                return true;
            }
        }
        if (instr.Operands[0].Type == TOperand::EType::Tmp &&
            instr.Operands[1].Type == TOperand::EType::Imm)
        {
            if (instr.Operands[1].Imm.Value == 0) {
                // x + 0 = x, x - 0 = x, x * 0 = 0, x / 0 is not folded here (defined as 0)
                if ((op == "+"_op || op == "-"_op) && canReplaceWithOp(instr.Dest, instr.Operands[0])) {
                    replaceTmpWithOp(instr.Dest, instr.Operands[0]);
                    instr.Clear();
                    return true;
                }
                if (op == "*"_op) {
                    replaceTmpWithOp(instr.Dest, TImm{0, destTypeId});
                    instr.Clear();
                    return true;
                }
            }
            if ((module.Types.IsInteger(instr.Operands[1].Imm.Value) || module.Types.IsPointer(instr.Operands[1].Imm.Value)) && instr.Operands[1].Imm.Value == 1) {
                // x * 1 = x, x / 1 = x
                if ((op == "*"_op || op == "/"_op) && canReplaceWithOp(instr.Dest, instr.Operands[0])) {
                    replaceTmpWithOp(instr.Dest, instr.Operands[0]);
                    instr.Clear();
                    return true;
                }
            }
        }
        if (instr.Operands[0].Type == TOperand::EType::Imm &&
            instr.Operands[1].Type == TOperand::EType::Tmp)
        {
            if (instr.Operands[0].Imm.Value == 0) {
                // 0 + x = x, 0 - x = -x, 0 * x = 0, 0 / x = 0
                if (op == "+"_op && canReplaceWithOp(instr.Dest, instr.Operands[1])) {
                    replaceTmpWithOp(instr.Dest, instr.Operands[1]);
                    instr.Clear();
                    return true;
                }
                if (op == "*"_op) {
                    replaceTmpWithOp(instr.Dest, TImm{0, destTypeId});
                    instr.Clear();
                    return true;
                }
                if (op == "/"_op) {
                    replaceTmpWithOp(instr.Dest, TImm{0, destTypeId});
                    instr.Clear();
                    return true;
                }
            }
            if ((module.Types.IsInteger(instr.Operands[0].Imm.Value) || module.Types.IsPointer(instr.Operands[0].Imm.Value)) && instr.Operands[0].Imm.Value == 1) {
                // 1 * x = x
                if (op == "*"_op && canReplaceWithOp(instr.Dest, instr.Operands[1])) {
                    replaceTmpWithOp(instr.Dest, instr.Operands[1]);
                    instr.Clear();
                    return true;
                }
            }
        }

        return false;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& block : function.Blocks) {
            for (auto& instr : block.Instrs) {
                if (instr.Op == "nop"_op) continue;
                if (instr.OperandCount == 0) continue;
                changed |= processInstr(instr);
            }
        }
    }
}

void ConstFold(TModule& module) {
    for (auto& function : module.Functions) {
        ConstFold(function, module);
    }
}

} // namespace NPasses
} // namespace NIR
} // namespace NQumir

#include "eval.h"
#include "wrap_arith.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <cassert>
#include <sstream>
#include <cstring>
#include <type_traits>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <qumir/runtime/string.h> // for str_release
#include <qumir/runtime/drawer.h>
#include <qumir/runtime/painter.h>
#include <qumir/runtime/robot.h>
#include <qumir/runtime/turtle.h>
#include <qumir/runtime/io.h>
#include <qumir/runtime/future.h>
#include <qumir/future.h>

namespace NQumir {
namespace NIR {

using namespace NLiterals;

namespace {

// The register windows share this limit, so their reservation is the same size.
constexpr size_t MaxStackSize = TRegisterFile::ReservedBytes;

// Float to signed integer through the native truncating conversion, matching the LLVM
// backend. An out-of-range or NaN result is platform-defined: x86-64 cvttsd2si gives
// INT64_MIN, AArch64 fcvtzs saturates and maps NaN to 0. Other targets saturate.
template<typename TInt, typename TFloat>
inline TInt NativeFloatToInt(TFloat value) {
    if constexpr (sizeof(TInt) == 8) {
#if defined(__x86_64__) || defined(_M_X64)
        if constexpr (std::is_same_v<TFloat, double>) {
            return _mm_cvttsd_si64(_mm_set_sd(value));
        } else {
            return _mm_cvttss_si64(_mm_set_ss(value));
        }
#elif defined(__aarch64__)
        // float to double is exact, so the result is that of fcvtzs on the float
        return vcvtd_s64_f64(static_cast<double>(value));
#endif
    }
    // numeric_limits is not specialized for __int128 in strict -std modes
    constexpr TInt minValue = ~TInt{0} << (sizeof(TInt) * 8 - 1);
    constexpr TInt maxValue = ~minValue;
    if (value != value) {
        return 0;
    }
    if (value >= static_cast<TFloat>(maxValue)) {
        return maxValue;
    }
    if (value <= static_cast<TFloat>(minValue)) {
        return minValue;
    }
    return static_cast<TInt>(value);
}

// Float to unsigned integer: exact in range, as fptoui. Out of range is not defined;
// the VM saturates there and so never converts out of range in C++.
template<typename TUInt, typename TFloat>
inline TUInt FloatToUnsigned(TFloat value) {
    if (!(value > 0)) {
        return 0;
    }
    if (value >= std::ldexp(TFloat{1}, static_cast<int>(sizeof(TUInt) * 8))) {
        return ~TUInt{0};
    }
    return static_cast<TUInt>(value);
}

// The result of IExt and of the narrow twins: `value` extended from Format's width, as LLVM
// extends a narrow integer; see extendFormat in vmcompiler.cpp.
inline int64_t ExtendNarrow(const TVMInstr& instr, int64_t value) {
    return ExtendFromBytes(value, instr.ElementSizeInBytes(), instr.Format & TVMInstr::SignedElement);
}

// Load, ECall and F2I extend their result only when Format is a narrow scalar (one lane).
inline int64_t NarrowResult(const TVMInstr& instr, int64_t value) {
    return (instr.Format & 0x3f) < 3 ? ExtendNarrow(instr, value) : value;
}

template<typename Dest=int64_t>
inline Dest ReadOperand(TRegisterView regs, const TVMOperand& op) {
    switch (op.Type) {
        case TVMOperand::EType::Tmp: {
            const auto& t = op.Tmp;
            if constexpr (sizeof(Dest) == sizeof(int64_t)) {
                return std::bit_cast<Dest>(regs.Get<int64_t>(t.Idx));
            } else {
                return regs.Get<Dest>(t.Idx);
            }
        }
        case TVMOperand::EType::Imm: {
            const auto& i = op.Imm;
            if constexpr (sizeof(Dest) == sizeof(int64_t)) {
                return std::bit_cast<Dest>(i.Value);
            } else if constexpr (std::is_same_v<Dest, float>) {
                return std::bit_cast<float>(static_cast<uint32_t>(i.Value));
            } else {
                return static_cast<Dest>(i.Value);
            }
        }
        default: {
            assert(false && "Slot operand not supported in ALU operations");
            return 0;
        }
    }
}

// numeric_limits is not specialized for __int128 in strict -std modes
template<typename T>
constexpr T MinOf() {
    return static_cast<T>(-1) < 0 ? static_cast<T>(~T{0} << (sizeof(T) * 8 - 1)) : T{0};
}

// Integer division and remainder have defined results: x / 0 == 0, x % 0 == 0,
// MIN / -1 == MIN, MIN % -1 == 0. The divisor is replaced by 1 where the divide
// would trap; MIN / -1 then gives MIN and every remainder gives 0 by itself.
template<typename T>
struct TDefinedDivides {
    T operator()(T a, T b) const {
        constexpr bool isSigned = static_cast<T>(-1) < 0;
        T divisor = (b == 0 || (isSigned && a == MinOf<T>() && b == static_cast<T>(-1))) ? T{1} : b;
        T quotient = a / divisor;
        return b == 0 ? T{0} : quotient;
    }
};

template<typename T>
struct TDefinedModulus {
    T operator()(T a, T b) const {
        constexpr bool isSigned = static_cast<T>(-1) < 0;
        T divisor = (b == 0 || (isSigned && a == MinOf<T>() && b == static_cast<T>(-1))) ? T{1} : b;
        return a % divisor;
    }
};

inline int64_t FloatBits(float value) {
    return static_cast<int64_t>(std::bit_cast<uint32_t>(value));
}

template<typename Dest, typename T>
inline int64_t EvalAlu(TRegisterView regs, const TVMInstr& instr, T lambda) {
    Dest lhs = ReadOperand<Dest>(regs, instr.Operands[1]);
    Dest rhs = ReadOperand<Dest>(regs, instr.Operands[2]);
    auto res = lambda(lhs, rhs);
    if constexpr (sizeof(res) == sizeof(int64_t)) {
        return std::bit_cast<int64_t>(res);
    } else if constexpr (std::is_same_v<decltype(res), float>) {
        return FloatBits(res);
    } else {
        return static_cast<int64_t>(res);
    }
}

template<typename T>
inline auto Alu128(TRegisterView regs, const TVMInstr& instr, T lambda) {
    return lambda(ReadOperand<__int128_t>(regs, instr.Operands[1]),
                  ReadOperand<__int128_t>(regs, instr.Operands[2]));
}

template<typename T>
inline auto AluU128(TRegisterView regs, const TVMInstr& instr, T lambda) {
    return lambda(std::bit_cast<__uint128_t>(ReadOperand<__int128_t>(regs, instr.Operands[1])),
                  std::bit_cast<__uint128_t>(ReadOperand<__int128_t>(regs, instr.Operands[2])));
}

void CopyOperand(void* destination, size_t size, const TVMOperand& source, TRegisterView regs) {
    size_t effectiveSize = size;
    const void* value;
    if (source.Type == TVMOperand::EType::Tmp) {
        assert(source.Tmp.Idx >= 0 && static_cast<size_t>(source.Tmp.Idx) + size <= regs.Size());
        value = regs.Data() + source.Tmp.Idx;
    } else {
        assert(source.Type == TVMOperand::EType::Imm);
        effectiveSize = std::min(size, sizeof(source.Imm.Value));
        value = &source.Imm.Value;
    }
    std::memcpy(destination, value, effectiveSize);
    if (effectiveSize < size) {
        // A wide immediate extends its sign; vector immediates are only zero.
        std::memset(static_cast<char*>(destination) + effectiveSize,
            source.Imm.Value < 0 ? 0xff : 0, size - effectiveSize);
    }
}

template<typename T>
T ReadVectorOperand(TRegisterView regs, const TVMOperand& operand, int offset) {
    if (operand.Type == TVMOperand::EType::Tmp) {
        return regs.Get<T>(operand.Tmp.Idx + offset);
    }
    assert(operand.Type == TVMOperand::EType::Imm);
    if constexpr (std::is_same_v<T, float>) {
        return std::bit_cast<float>(static_cast<uint32_t>(operand.Imm.Value));
    } else {
        return ReadOperand<T>(regs, operand);
    }
}

template<typename T, bool Boolean, bool Unary, typename TOp>
void EvalVectorLanes(TRegisterView regs, const TVMInstr& instr, TOp op) {
    // Unsigned arithmetic gives modular integer lanes without signed overflow
    // or the overflowing int promotions of small integer multiplication.
    using TCalc = std::conditional_t<std::is_floating_point_v<T>, T, uint64_t>;
    using TResult = std::conditional_t<Boolean, uint8_t, T>;
    const int leftStride = (!Unary && (instr.Format & TVMInstr::BroadcastLeft))
        ? 0
        : sizeof(T);
    const int rightStride = (instr.Format & TVMInstr::BroadcastRight)
        ? 0
        : sizeof(T);
    for (size_t i = 0; i < instr.LaneCount(); ++i) {
        const auto left = ReadVectorOperand<T>(regs, instr.Operands[1], static_cast<int>(i) * leftStride);
        T right = 0;
        if constexpr (!Unary) {
            right = ReadVectorOperand<T>(regs, instr.Operands[2], static_cast<int>(i) * rightStride);
        }
        regs.Get<TResult>(instr.Operands[0].Tmp.Idx + static_cast<int>(i * sizeof(TResult))) =
            static_cast<TResult>(op(static_cast<TCalc>(left), static_cast<TCalc>(right)));
    }
}

template<bool Floating, bool Signed = false, typename TVisitor>
void VisitVectorElement(size_t size, TVisitor visitor) {
    if constexpr (Floating) {
        switch (size) {
            case 4: visitor.template operator()<float>(); return;
            case 8: visitor.template operator()<double>(); return;
        }
    } else {
        switch (size) {
            case 1: visitor.template operator()<std::conditional_t<Signed, int8_t, uint8_t>>(); return;
            case 2: visitor.template operator()<std::conditional_t<Signed, int16_t, uint16_t>>(); return;
            case 4: visitor.template operator()<std::conditional_t<Signed, int32_t, uint32_t>>(); return;
            case 8: visitor.template operator()<std::conditional_t<Signed, int64_t, uint64_t>>(); return;
        }
    }
    throw std::runtime_error("Unsupported vector element width");
}

template<bool Floating, bool Boolean = false, bool Unary = false, typename TOp>
void EvalVectorAlu(TRegisterView regs, const TVMInstr& instr, TOp op) {
    VisitVectorElement<Floating>(instr.ElementSizeInBytes(), [&]<typename T>() {
        EvalVectorLanes<T, Boolean, Unary>(regs, instr, op);
    });
}

int64_t SignedVectorLane(uint64_t value, size_t size) {
    const int shift = static_cast<int>(64 - size * 8);
    return std::bit_cast<int64_t>(value << shift) >> shift;
}

template<typename TOp>
void EvalSignedVectorComparison(TRegisterView regs, const TVMInstr& instr, TOp op) {
    EvalVectorAlu<false, true>(regs, instr, [&](uint64_t a, uint64_t b) {
        return op(SignedVectorLane(a, instr.ElementSizeInBytes()), SignedVectorLane(b, instr.ElementSizeInBytes()));
    });
}

template<typename TVisitor>
void VisitVectorCastElement(size_t size, bool floating, bool signedInteger, TVisitor visitor) {
    if (floating) {
        VisitVectorElement<true>(size, visitor);
    } else if (signedInteger) {
        VisitVectorElement<false, true>(size, visitor);
    } else {
        VisitVectorElement<false>(size, visitor);
    }
}

void EvalVectorCast(TRegisterView regs, const TVMInstr& instr) {
    const bool sourceFloat = instr.Op == EVMOp::VF2I || instr.Op == EVMOp::VFCast;
    const bool resultFloat = instr.Op == EVMOp::VI2F || instr.Op == EVMOp::VFCast;
    VisitVectorCastElement(instr.ElementSizeInBytes(), sourceFloat, instr.Format & TVMInstr::SignedElement,
        [&]<typename TSource>() {
            VisitVectorCastElement(instr.Operands[2].Imm.Value, resultFloat, instr.Format & TVMInstr::SignedResult,
                [&]<typename TResult>() {
                    for (size_t i = 0; i < instr.LaneCount(); ++i) {
                        const auto value = ReadVectorOperand<TSource>(regs, instr.Operands[1], static_cast<int>(i * sizeof(TSource)));
                        regs.Get<TResult>(instr.Operands[0].Tmp.Idx + static_cast<int>(i * sizeof(TResult))) = static_cast<TResult>(value);
                    }
                });
        });
}

uint64_t EvalVectorIndex(TRegisterView regs, const TVMInstr& instr) {
    const int64_t index = ReadOperand(regs, instr.Operands[2]);
    if (index < 0 || static_cast<uint64_t>(index) >= instr.LaneCount()) {
        throw std::runtime_error("Vector index out of bounds");
    }
    const size_t size = instr.ElementSizeInBytes();
    const int offset = static_cast<int>(index * size);
    uint64_t value;
    VisitVectorElement<false>(size, [&]<typename T>() {
        value = ReadVectorOperand<T>(regs, instr.Operands[1], offset);
    });
    if ((instr.Format & TVMInstr::SignedElement) && size < 8) {
        value = std::bit_cast<uint64_t>(SignedVectorLane(value, size));
    }
    return value;
}

ITypeErasedFuture* MakeCompletedVoidFuture() {
    auto promise = std::make_shared<TPromise<void>>();
    promise->return_void();
    return new TWrappedFuture<void>(MakeExternalFuture<void>(promise));
}

ITypeErasedFuture* MakeCompletedValueFuture(uint64_t value) {
    auto promise = std::make_shared<TPromise<uint64_t>>();
    promise->return_value(value);
    return new TWrappedFuture<uint64_t>(MakeExternalFuture<uint64_t>(promise));
}

// Out of line so that the dispatch loop keeps its hot state in registers.
[[gnu::noinline]] void ExecVectorOp(TRegisterView regs, const TVMInstr& instr) {
    switch (instr.Op) {
    case EVMOp::VIndex:
        regs.Get<uint64_t>(instr.Operands[0].Tmp.Idx) = EvalVectorIndex(regs, instr);
        break;
    case EVMOp::VMovemask: {
        uint32_t result = 0;
        for (size_t i = 0; i < instr.LaneCount(); ++i) {
            if (ReadVectorOperand<uint8_t>(regs, instr.Operands[1], static_cast<int>(i)) != 0) {
                result |= uint32_t{1} << i;
            }
        }
        regs.Get<uint64_t>(instr.Operands[0].Tmp.Idx) = result;
        break;
    }
    case EVMOp::VSelect:
        VisitVectorElement<false>(instr.ElementSizeInBytes(), [&]<typename T>() {
            for (size_t i = 0; i < instr.LaneCount(); ++i) {
                const bool select = instr.Mask.Idx >= 0
                    && regs.Get<uint8_t>(instr.Mask.Idx + static_cast<int>(i)) != 0;
                const auto& source = instr.Operands[select ? 1 : 2];
                const int offset = static_cast<int>(i * sizeof(T));
                regs.Get<T>(instr.Operands[0].Tmp.Idx + offset) =
                    ReadVectorOperand<T>(regs, source, offset);
            }
        });
        break;
    case EVMOp::VGather: {
        std::array<uint8_t, 256> result;
        const auto base = ReadOperand<uint64_t>(regs, instr.Operands[1]);
        const auto size = instr.ElementSizeInBytes();
        for (size_t i = 0; i < instr.LaneCount(); ++i) {
            const auto index = ReadVectorOperand<uint64_t>(regs, instr.Operands[2], static_cast<int>(i * 8));
            const auto* source = reinterpret_cast<const void*>(base + index * size);
            std::memcpy(result.data() + i * size, source, size);
        }
        std::memcpy(regs.Data() + instr.Operands[0].Tmp.Idx, result.data(), instr.SizeInBytes());
        break;
    }
    case EVMOp::VAll:
    case EVMOp::VAny: {
        const bool all = instr.Op == EVMOp::VAll;
        bool result = all;
        for (size_t i = 0; i < instr.LaneCount(); ++i) {
            const bool lane = ReadVectorOperand<uint8_t>(regs, instr.Operands[1], static_cast<int>(i)) != 0;
            if (lane != all) {
                result = lane;
                break;
            }
        }
        regs.Get<uint64_t>(instr.Operands[0].Tmp.Idx) = result;
        break;
    }
    case EVMOp::VShuffle:
    case EVMOp::VShuffleDynamic: {
        std::array<uint8_t, 256> result;
        const auto size = instr.ElementSizeInBytes();
        auto shuffle = [&](auto indexAt) {
            for (size_t i = 0; i < instr.LaneCount(); ++i) {
                const uint64_t index = indexAt(i);
                if (index >= instr.LaneCount()) {
                    throw std::runtime_error("Vector index out of bounds");
                }
                if (instr.Operands[1].Type == TVMOperand::EType::Imm) {
                    assert(instr.Operands[1].Imm.Value == 0);
                    std::memset(result.data() + i * size, 0, size);
                } else {
                    const auto* source = regs.Data() + instr.Operands[1].Tmp.Idx;
                    std::memcpy(result.data() + i * size, source + index * size, size);
                }
            }
        };
        if (instr.Op == EVMOp::VShuffle) {
            const auto* mask = reinterpret_cast<const int*>(instr.Operands[2].Imm.Value);
            shuffle([&](size_t i) { return mask[i]; });
        } else {
            VisitVectorElement<false>(instr.IndexElementSizeInBytes(), [&]<typename T>() {
                shuffle([&](size_t i) {
                    return ReadVectorOperand<T>(regs, instr.Operands[2], static_cast<int>(i * sizeof(T)));
                });
            });
        }
        std::memcpy(regs.Data() + instr.Operands[0].Tmp.Idx, result.data(), instr.SizeInBytes());
        break;
    }
    case EVMOp::VICast:
    case EVMOp::VI2F:
    case EVMOp::VF2I:
    case EVMOp::VFCast:
        EvalVectorCast(regs, instr);
        break;
    case EVMOp::VIAdd:
        EvalVectorAlu<false>(regs, instr, std::plus<>{});
        break;
    case EVMOp::VISub:
        EvalVectorAlu<false>(regs, instr, std::minus<>{});
        break;
    case EVMOp::VIMul:
        EvalVectorAlu<false>(regs, instr, std::multiplies<>{});
        break;
    case EVMOp::VFAdd:
        EvalVectorAlu<true>(regs, instr, std::plus<>{});
        break;
    case EVMOp::VFSub:
        EvalVectorAlu<true>(regs, instr, std::minus<>{});
        break;
    case EVMOp::VFMul:
        EvalVectorAlu<true>(regs, instr, std::multiplies<>{});
        break;

    case EVMOp::VIAnd:
        EvalVectorAlu<false>(regs, instr, std::bit_and<>{});
        break;
    case EVMOp::VIOr:
        EvalVectorAlu<false>(regs, instr, std::bit_or<>{});
        break;
    case EVMOp::VIXor:
        EvalVectorAlu<false>(regs, instr, std::bit_xor<>{});
        break;
    case EVMOp::VIShl:
        EvalVectorAlu<false>(regs, instr, [&](uint64_t a, uint64_t b) {
            return a << (b & (instr.ElementSizeInBytes() * 8 - 1));
        });
        break;
    case EVMOp::VIShrU:
        EvalVectorAlu<false>(regs, instr, [&](uint64_t a, uint64_t b) {
            return a >> (b & (instr.ElementSizeInBytes() * 8 - 1));
        });
        break;
    case EVMOp::VIShrS:
        EvalVectorAlu<false>(regs, instr, [&](uint64_t a, uint64_t b) {
            return SignedVectorLane(a, instr.ElementSizeInBytes()) >> (b & (instr.ElementSizeInBytes() * 8 - 1));
        });
        break;
    case EVMOp::VIBitNot:
        EvalVectorAlu<false, false, true>(regs, instr, [](uint64_t a, uint64_t) { return ~a; });
        break;
    case EVMOp::VINot:
    case EVMOp::VI2B:
        EvalVectorAlu<false, true, true>(regs, instr, [&](uint64_t a, uint64_t) {
            return (a != 0) != (instr.Op == EVMOp::VINot);
        });
        break;
    case EVMOp::VFNot:
    case EVMOp::VF2B:
        EvalVectorAlu<true, true, true>(regs, instr, [&](auto a, auto) {
            return (a != 0) != (instr.Op == EVMOp::VFNot);
        });
        break;
    case EVMOp::VICmpLTU:
        EvalVectorAlu<false, true>(regs, instr, std::less<>{});
        break;
    case EVMOp::VICmpLTS:
        EvalSignedVectorComparison(regs, instr, std::less<>{});
        break;
    case EVMOp::VICmpGTU:
        EvalVectorAlu<false, true>(regs, instr, std::greater<>{});
        break;
    case EVMOp::VICmpGTS:
        EvalSignedVectorComparison(regs, instr, std::greater<>{});
        break;
    case EVMOp::VICmpLEU:
        EvalVectorAlu<false, true>(regs, instr, std::less_equal<>{});
        break;
    case EVMOp::VICmpLES:
        EvalSignedVectorComparison(regs, instr, std::less_equal<>{});
        break;
    case EVMOp::VICmpGEU:
        EvalVectorAlu<false, true>(regs, instr, std::greater_equal<>{});
        break;
    case EVMOp::VICmpGES:
        EvalSignedVectorComparison(regs, instr, std::greater_equal<>{});
        break;
    case EVMOp::VICmpEQ:
        EvalVectorAlu<false, true>(regs, instr, std::equal_to<>{});
        break;
    case EVMOp::VICmpNE:
        EvalVectorAlu<false, true>(regs, instr, std::not_equal_to<>{});
        break;
    case EVMOp::VFCmpLT:
        EvalVectorAlu<true, true>(regs, instr, std::less<>{});
        break;
    case EVMOp::VFCmpGT:
        EvalVectorAlu<true, true>(regs, instr, std::greater<>{});
        break;
    case EVMOp::VFCmpLE:
        EvalVectorAlu<true, true>(regs, instr, std::less_equal<>{});
        break;
    case EVMOp::VFCmpGE:
        EvalVectorAlu<true, true>(regs, instr, std::greater_equal<>{});
        break;
    case EVMOp::VFCmpEQ:
        EvalVectorAlu<true, true>(regs, instr, std::equal_to<>{});
        break;
    case EVMOp::VFCmpNE:
        EvalVectorAlu<true, true>(regs, instr, std::not_equal_to<>{});
        break;

    default:
        throw std::runtime_error("Not a vector instruction");
    }
}

// Out of line so that the dispatch loop keeps its hot state in registers.
[[gnu::noinline]] void ExecInt128Op(TRegisterView regs, const TVMInstr& instr) {
    switch (instr.Op) {
    case EVMOp::INeg128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = WrapNeg(ReadOperand<__int128_t>(regs, instr.Operands[1]));
        break;
    case EVMOp::IBitNot128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = ~ReadOperand<__int128_t>(regs, instr.Operands[1]);
        break;
    case EVMOp::INot128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = !ReadOperand<__int128_t>(regs, instr.Operands[1]);
        break;
    case EVMOp::I2B128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ReadOperand<__int128_t>(regs, instr.Operands[1]) != 0;
        break;
    case EVMOp::IAdd128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, TWrapPlus<__int128_t>{});
        break;
    case EVMOp::ISub128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, TWrapMinus<__int128_t>{});
        break;
    case EVMOp::IMul128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, TWrapMultiplies<__int128_t>{});
        break;
    case EVMOp::IDivS128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, TDefinedDivides<__int128_t>{});
        break;
    case EVMOp::IDivU128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(
            AluU128(regs, instr, TDefinedDivides<__uint128_t>{}));
        break;
    case EVMOp::IRemS128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, TDefinedModulus<__int128_t>{});
        break;
    case EVMOp::IRemU128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(
            AluU128(regs, instr, TDefinedModulus<__uint128_t>{}));
        break;
    case EVMOp::IAnd128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::bit_and<__int128_t>{});
        break;
    case EVMOp::IOr128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::bit_or<__int128_t>{});
        break;
    case EVMOp::IXor128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::bit_xor<__int128_t>{});
        break;
    case EVMOp::IShl128: {
        auto lhs = std::bit_cast<__uint128_t>(ReadOperand<__int128_t>(regs, instr.Operands[1]));
        auto rhs = static_cast<unsigned>(ReadOperand<__int128_t>(regs, instr.Operands[2])) & 127u;
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(lhs << rhs);
        break;
    }
    case EVMOp::IShrS128: {
        auto lhs = ReadOperand<__int128_t>(regs, instr.Operands[1]);
        auto rhs = static_cast<unsigned>(ReadOperand<__int128_t>(regs, instr.Operands[2])) & 127u;
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = lhs >> rhs;
        break;
    }
    case EVMOp::IShrU128: {
        auto lhs = std::bit_cast<__uint128_t>(ReadOperand<__int128_t>(regs, instr.Operands[1]));
        auto rhs = static_cast<unsigned>(ReadOperand<__int128_t>(regs, instr.Operands[2])) & 127u;
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(lhs >> rhs);
        break;
    }
    case EVMOp::ICmpLTS128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::less<__int128_t>{});
        break;
    case EVMOp::ICmpLTU128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = AluU128(regs, instr, std::less<__uint128_t>{});
        break;
    case EVMOp::ICmpGTS128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::greater<__int128_t>{});
        break;
    case EVMOp::ICmpGTU128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = AluU128(regs, instr, std::greater<__uint128_t>{});
        break;
    case EVMOp::ICmpLES128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::less_equal<__int128_t>{});
        break;
    case EVMOp::ICmpLEU128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = AluU128(regs, instr, std::less_equal<__uint128_t>{});
        break;
    case EVMOp::ICmpGES128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::greater_equal<__int128_t>{});
        break;
    case EVMOp::ICmpGEU128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = AluU128(regs, instr, std::greater_equal<__uint128_t>{});
        break;
    case EVMOp::ICmpEQ128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::equal_to<__int128_t>{});
        break;
    case EVMOp::ICmpNE128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = Alu128(regs, instr, std::not_equal_to<__int128_t>{});
        break;

    case EVMOp::CmovS128:
    case EVMOp::SExt128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) =
            static_cast<__int128_t>(ReadOperand<int64_t>(regs, instr.Operands[1]));
        break;
    case EVMOp::B2I128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) =
            ReadOperand<int64_t>(regs, instr.Operands[1])
                ? -1
                : 0;
        break;
    case EVMOp::CmovU128:
    case EVMOp::ZExt128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(
            static_cast<__uint128_t>(ReadOperand<uint64_t>(regs, instr.Operands[1])));
        break;
    case EVMOp::Trunc128:
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) =
            static_cast<int64_t>(ReadOperand<__int128_t>(regs, instr.Operands[1]));
        break;
    case EVMOp::I2F128S: {
        double fval = static_cast<double>(ReadOperand<__int128_t>(regs, instr.Operands[1]));
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(fval);
        break;
    }
    case EVMOp::I2F128U: {
        double fval = static_cast<double>(
            std::bit_cast<__uint128_t>(ReadOperand<__int128_t>(regs, instr.Operands[1])));
        regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(fval);
        break;
    }
    case EVMOp::F2I128: {
        double fval = ReadOperand<double>(regs, instr.Operands[1]);
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = NativeFloatToInt<__int128_t>(fval);
        break;
    }
    case EVMOp::F2U128:
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<__int128_t>(
            FloatToUnsigned<__uint128_t>(ReadOperand<double>(regs, instr.Operands[1])));
        break;
    case EVMOp::Lde128: {
        void* addr = reinterpret_cast<void*>(ReadOperand<int64_t>(regs, instr.Operands[1]));
        __int128_t value = 0;
        std::memcpy(&value, addr, 16);
        regs.Get<__int128_t>(instr.Operands[0].Tmp.Idx) = value;
        break;
    }
    case EVMOp::Ste128: {
        void* addr = reinterpret_cast<void*>(ReadOperand<int64_t>(regs, instr.Operands[0]));
        __int128_t value = ReadOperand<__int128_t>(regs, instr.Operands[1]);
        std::memcpy(addr, &value, 16);
        break;
    }
    default:
        throw std::runtime_error("Not a 128-bit instruction");
    }
}

} // namespace

TInterpreter::TInterpreter(
    TModule& module,
    TVMCompiler& compiler,
    std::ostream& out,
    std::istream& in,
    IDebugger* debugger)
    : Out(out)
    , In(in)
    , Module(module)
    , Compiler(compiler)
    , Debugger(debugger)
{ }

std::optional<std::string> TInterpreter::Eval(TFunction& function, std::vector<int64_t> args, TInterpreter::TOptions options)
{
    if (Module.ModuleConstructorFunctionId != -1) {
        DoEvalRaw(Module.Functions[Module.ModuleConstructorFunctionId], {}, options);
    }
    auto raw = DoEvalRaw(function, std::move(args), options);
    if (!raw) {
        if (Module.ModuleDestructorFunctionId != -1) {
            DoEvalRaw(Module.Functions[Module.ModuleDestructorFunctionId], {}, options);
        }
        return std::nullopt;
    }
    std::ostringstream out;
    const int resultTypeId = function.IsCoroutine && function.CoroutineResultTypeId >= 0
        ? function.CoroutineResultTypeId
        : function.ReturnTypeId;
    if (function.ReturnTypeIsString) {
        // TODO: remove me, clutch: support string returnType
        char* strPtr = reinterpret_cast<char*>(std::bit_cast<uint64_t>(*raw));
        out << strPtr;
        NRuntime::str_release(strPtr);
    } else if (resultTypeId >= 0) {
        // Structured results live in Runtime, not in the completed coroutine frame;
        // format them before the module destructor can invalidate that storage.
        Module.Types.Format(out, std::bit_cast<uint64_t>(*raw), resultTypeId);
    } else {
        out << *raw;
    }
    if (Module.ModuleDestructorFunctionId != -1) {
        DoEvalRaw(Module.Functions[Module.ModuleDestructorFunctionId], {}, options);
    }
    return out.str();
}

std::optional<int64_t> TInterpreter::EvalRaw(TFunction& function, std::vector<int64_t> args, TInterpreter::TOptions options)
{
    if (Module.ModuleConstructorFunctionId != -1) {
        DoEvalRaw(Module.Functions[Module.ModuleConstructorFunctionId], {}, options);
    }
    auto ans = DoEvalRaw(function, std::move(args), options);
    if (Module.ModuleDestructorFunctionId != -1) {
        DoEvalRaw(Module.Functions[Module.ModuleDestructorFunctionId], {}, options);
    }
    return ans;
}

std::expected<int64_t, TError> TInterpreter::Invoke(TFunction& function, std::vector<int64_t> args)
{
    if (!Initialized) {
        return std::unexpected(TError("Invoke before Initialize"));
    }
    return InvokePrepared(function, std::move(args));
}

std::expected<int64_t, TError> TInterpreter::InvokePrepared(TFunction& function, std::vector<int64_t> args)
{
    const std::string name(function.Name);
    if (!function.Exec || !Compiler.IsPrepared(function.Exec)) {
        return std::unexpected(TError("function `" + name + "' is not prepared"));
    }
    if (args.size() != function.ArgLocals.size()) {
        return std::unexpected(TError("function `" + name + "' expects "
            + std::to_string(function.ArgLocals.size()) + " arguments, got " + std::to_string(args.size())));
    }
    // Entry arguments and results are single words; vectors only work between VM functions.
    if (Module.Types.IsVector(function.ReturnTypeId)) {
        return std::unexpected(TError("function `" + name + "' returns a vector; vector results are not supported by Invoke"));
    }
    for (const int typeId : function.Exec->Params.TypeIds) {
        if (Module.Types.IsVector(typeId)) {
            return std::unexpected(TError("function `" + name + "' has a vector argument; vector arguments are not supported by Invoke"));
        }
    }
    // Argument words have no high half.
    for (const int typeId : function.Exec->Params.TypeIds) {
        if (typeId >= 0 && Module.Types.GetKind(typeId) != EKind::Struct && Module.Types.SizeInBytes(typeId) > 8) {
            return std::unexpected(TError("function `" + name + "' has an argument wider than 64 bits"));
        }
    }
    // A previous throw may have left partial extern call arguments.
    Runtime.Args.clear();
    try {
        auto future = DoEvalRawAsync<false>(function, std::move(args), {});
        if (!future.done()) {
            return std::unexpected(TError("function `" + name + "' suspended on await"));
        }
        return future.await_resume().value_or(0);
    } catch (const std::exception& e) {
        return std::unexpected(TError("function `" + name + "' failed: " + e.what()));
    }
}

std::expected<void, TError> TInterpreter::Initialize()
{
    if (Initialized) {
        return {};
    }
    if (Module.ModuleConstructorFunctionId != -1) {
        auto res = InvokePrepared(Module.Functions[Module.ModuleConstructorFunctionId], {});
        if (!res) {
            return std::unexpected(res.error());
        }
    }
    Initialized = true;
    return {};
}

std::expected<void, TError> TInterpreter::Finalize()
{
    if (!Initialized) {
        return {};
    }
    Initialized = false;
    if (Module.ModuleDestructorFunctionId == -1) {
        return {};
    }
    auto res = InvokePrepared(Module.Functions[Module.ModuleDestructorFunctionId], {});
    if (!res) {
        return std::unexpected(res.error());
    }
    return {};
}

size_t TInterpreter::ProcessAsyncRuntimeEvents() {
    size_t processed = 0;
    processed += NRuntime::robot_process_events();
    processed += NRuntime::turtle_process_events();
    processed += NRuntime::drawer_process_events();
    processed += NRuntime::painter_process_events();
    processed += NRuntime::io_process_events();
    return processed;
}

std::optional<int64_t> TInterpreter::DoEvalRaw(TFunction& function, std::vector<int64_t> args, TOptions options) {
    if (!function.Exec) {
        function.Exec = &Compiler.Compile(function, options.PrintByteCode);
    }
    TFuture<std::optional<int64_t>> future = [&]() -> TFuture<std::optional<int64_t>> {
        if (Debugger) {
            Debugger->SetRuntime(Runtime);
            return DoEvalRawAsync<true>(function, std::move(args), options);
        } else {
            return DoEvalRawAsync<false>(function, std::move(args), options);
        }
    }();
    while (!future.done()) {
        bool hasEvents = ProcessAsyncRuntimeEvents() > 0;
        assert(hasEvents && "coroutine suspended with no pending async events");
    }
    ProcessAsyncRuntimeEvents();
    return future.await_resume();
}

template<bool EnableDebug>
TFuture<std::optional<int64_t>> TInterpreter::DoEvalRawAsync(TFunction& function, std::vector<int64_t> args, TInterpreter::TOptions options) {
    if (!function.Exec) {
        function.Exec = &Compiler.Compile(function, options.PrintByteCode);
    }
    Runtime.CallStack.clear();
    auto& callStack = Runtime.CallStack;
    callStack.reserve(16);
    auto* execFunc = function.Exec;
    callStack.push_back(TFrame {
        .Exec = execFunc,
        .StackBase = 0,
        .PC = &execFunc->VMCode[0],
        .Name = function.Name,
    });

    Runtime.Regs.Reset(execFunc->RegisterFileSize, execFunc->RegisterFileAlignment);
    Runtime.Stack.reserve(MaxStackSize);
    Runtime.Stack.resize(execFunc->NumLocals, 0); // NumLocals is frame size in bytes
    if (args.size() != function.ArgLocals.size()) {
        std::cerr << "Function " << function.Name << " expects " << function.ArgLocals.size() << " arguments, got " << args.size() << "\n";
        co_return std::nullopt;
    }

    // Parameters are the first registers of the entry window.
    for (size_t i = 0; i < args.size(); ++i) {
        if (execFunc->Params.Kinds[i] == EArgKind::Vector) {
            throw std::runtime_error("VM vector argument is not passed by a call instruction");
        }
        std::memcpy(Runtime.Regs.Data() + execFunc->Params.Offsets[i], &args[i], sizeof(int64_t));
    }

    // The loop never suspends itself: it stops after an await and the coroutine waits here.
    std::optional<int64_t> retVal;
    while (!RunLoop<EnableDebug>(retVal)) {
        const auto& instr = *(callStack.back().PC - 1);
        const auto regs = Runtime.Regs.View();
        if (instr.Op == EVMOp::Await) {
            ITypeErasedFuture* future = reinterpret_cast<ITypeErasedFuture*>(ReadOperand(regs, instr.Operands[1]));
            auto value = co_await AwaitTypeErasedFuture<uint64_t>(future);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = static_cast<int64_t>(value);
        } else {
            assert(instr.Op == EVMOp::AwaitVoid);
            ITypeErasedFuture* future = reinterpret_cast<ITypeErasedFuture*>(ReadOperand(regs, instr.Operands[0]));
            co_await AwaitTypeErasedFuture<void>(future);
        }
    }

    co_return retVal;
}

// Returns true when the entry function returned, false after an await instruction.
// pc, the register window and the locals base live in locals; the frame is synced on call, await and debug hooks.
template<bool EnableDebug>
bool TInterpreter::RunLoop(std::optional<int64_t>& retVal) {
    auto& callStack = Runtime.CallStack;
    TFrame* frame = &callStack.back();
    TVMInstr* pc = frame->PC;
    TRegisterView regs = Runtime.Regs.View();
    char* locals = Runtime.Stack.data() + frame->StackBase;
    bool retIs128 = false;
    size_t retVecSize = 0;
    auto materializeStructTmp = [this](const TFrame& targetFrame, int32_t registerOffset, const void* src) -> std::optional<int64_t> {
        const TExecFunc* exec = targetFrame.Exec;
        auto it = exec->StructRegisters.find(registerOffset);
        if (it == exec->StructRegisters.end()) {
            return std::nullopt;
        }
        const size_t size = static_cast<size_t>(it->second.Size);
        const size_t byteOffset = targetFrame.StackBase + it->second.FrameOffset;
        assert(byteOffset + size <= Runtime.Stack.size());
        char* temp = Runtime.Stack.data() + byteOffset;
        if (src) {
            std::memcpy(temp, src, size);
        } else {
            std::memset(temp, 0, size);
        }
        return reinterpret_cast<int64_t>(temp);
    };

    for (;;) {
        assert(pc <= &frame->Exec->VMCode[frame->Exec->VMCode.size()-1]);
        assert(pc >= &frame->Exec->VMCode[0]);

        if constexpr (EnableDebug) {
            frame->PC = pc;
            Debugger->OnInstruction(*frame);
        }

        const auto& instr = *pc++;

        switch (instr.Op) {
        case EVMOp::StructStore: { // dst=Local (byte offset in frame), src=Tmp (pointer), size=Imm
            const size_t byteOffset = frame->StackBase + instr.Operands[0].Local.Idx;
            void* dst = Runtime.Stack.data() + byteOffset;
            void* src = reinterpret_cast<void*>(ReadOperand<int64_t>(regs, instr.Operands[1]));
            int64_t size = instr.Operands[2].Imm.Value;
            std::memcpy(dst, src, static_cast<size_t>(size));
            break;
        }
        case EVMOp::Copy: { // dst/src are Tmp (pointers), size is Imm
            void* dst = reinterpret_cast<void*>(ReadOperand<int64_t>(regs, instr.Operands[0]));
            void* src = reinterpret_cast<void*>(ReadOperand<int64_t>(regs, instr.Operands[1]));
            int64_t size = instr.Operands[2].Imm.Value;
            std::memcpy(dst, src, static_cast<size_t>(size));
            break;
        }
        case EVMOp::SAlloc: {
            const size_t offset = static_cast<size_t>(instr.Operands[1].Imm.Value);
            const size_t size = static_cast<size_t>(instr.Operands[2].Imm.Value);
            const size_t byteOffset = frame->StackBase + offset;
            assert(byteOffset + size <= Runtime.Stack.size());
            char* addrPtr = Runtime.Stack.data() + byteOffset;
            std::memset(addrPtr, 0, size);
            int64_t addr = reinterpret_cast<int64_t>(addrPtr);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = addr;
            break;
        }
        case EVMOp::Ste: {
            int64_t intAddr = ReadOperand<int64_t>(regs, instr.Operands[0]);
            void* addr = reinterpret_cast<void*>(intAddr);
            int64_t value = ReadOperand<int64_t>(regs, instr.Operands[1]);
            size_t size = static_cast<size_t>(instr.Operands[2].Imm.Value);
            if (size == 0 || size > sizeof(int64_t)) {
                size = sizeof(int64_t);
            }
            //std::cerr << "ste addr " << std::hex << addr << std::dec << " = " << value << "\n";
            std::memcpy(addr, &value, size);
            break;
        }
        case EVMOp::Lde:
        case EVMOp::LdeS: {
            int64_t intAddr = ReadOperand<int64_t>(regs, instr.Operands[1]);
            void* addr = reinterpret_cast<void*>(intAddr);
            int64_t value = 0;
            size_t size = static_cast<size_t>(instr.Operands[2].Imm.Value);
            if (size == 0 || size > sizeof(int64_t)) {
                size = sizeof(int64_t);
            }
            std::memcpy(&value, addr, size);
            if (instr.Op == EVMOp::LdeS) {
                value = ExtendFromBytes(value, size, true);
            }
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = value;
            break;
        }
        case EVMOp::Lea: {
            // load addr of local or slot operand
            assert(instr.Operands[0].Tmp.Idx >= 0);
            if (instr.Operands[1].Type == TVMOperand::EType::Slot) {
                const auto& s = instr.Operands[1].Slot;
                const size_t byteOffset = s.Idx * 8;
                assert(s.Idx >= 0 && byteOffset < Runtime.Globals.size());
                int64_t addr = reinterpret_cast<int64_t>(Runtime.Globals.data() + byteOffset);
                regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = addr;
            } else if (instr.Operands[1].Type == TVMOperand::EType::Local) {
                const auto& l = instr.Operands[1].Local;
                assert(l.Idx >= 0 && frame->StackBase + l.Idx < Runtime.Stack.size());
                int64_t addr = reinterpret_cast<int64_t>(locals + l.Idx); // l.Idx is byte offset from vmcompiler
                regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = addr;
            } else {
                assert(false && "Invalid operand for lea");
            }
            break;
        }
        case EVMOp::Load: {
            const size_t size = instr.SizeInBytes();
            const auto& dest = instr.Operands[0];
            assert(dest.Type == TVMOperand::EType::Tmp && dest.Tmp.Idx >= 0);
            assert(static_cast<size_t>(dest.Tmp.Idx) + size <= regs.Size());
            auto* value = regs.Data() + dest.Tmp.Idx;
            if (instr.Operands[1].Type == TVMOperand::EType::Slot) {
                const auto& s = instr.Operands[1].Slot;
                const size_t byteOffset = static_cast<size_t>(s.Idx) * 8;
                assert(s.Idx >= 0 && byteOffset + size <= Runtime.Globals.size());
                std::memcpy(value, Runtime.Globals.data() + byteOffset, size);
            } else if (instr.Operands[1].Type == TVMOperand::EType::Local) {
                const auto& l = instr.Operands[1].Local;
                assert(l.Idx >= 0 && frame->StackBase + l.Idx + size <= Runtime.Stack.size());
                std::memcpy(value, locals + l.Idx, size); // l.Idx is byte offset
            } else if (instr.Operands[1].Type == TVMOperand::EType::Tmp) {
                const auto* address = reinterpret_cast<const void*>(ReadOperand(regs, instr.Operands[1]));
                std::memcpy(value, address, size);
            } else {
                assert(false && "Invalid operand for load");
            }
            if (size < sizeof(int64_t)) {
                regs.Get<int64_t>(dest.Tmp.Idx) = NarrowResult(instr, regs.Get<int64_t>(dest.Tmp.Idx));
            }
            break;
        }
        case EVMOp::Store: {
            const size_t size = instr.SizeInBytes();
            const auto& source = instr.Operands[1];
            char* destination;
            if (instr.Operands[0].Type == TVMOperand::EType::Slot) {
                const auto& s = instr.Operands[0].Slot;
                assert(s.Idx >= 0);
                const size_t byteOffset = static_cast<size_t>(s.Idx) * 8;
                if (byteOffset + size > Runtime.Globals.size()) {
                    Runtime.Globals.resize(byteOffset + size, 0);
                }
                destination = Runtime.Globals.data() + byteOffset;
            } else if (instr.Operands[0].Type == TVMOperand::EType::Local) {
                const auto& l = instr.Operands[0].Local;
                assert(l.Idx >= 0 && frame->StackBase + l.Idx + size <= Runtime.Stack.size());
                destination = locals + l.Idx; // l.Idx is byte offset
            } else if (instr.Operands[0].Type == TVMOperand::EType::Tmp) {
                destination = reinterpret_cast<char*>(ReadOperand(regs, instr.Operands[0]));
            } else {
                assert(false && "Invalid operand for store");
                break;
            }
            CopyOperand(destination, size, source, regs);
            break;
        }

        case EVMOp::VIndex:
        case EVMOp::VMovemask:
        case EVMOp::VSelect:
        case EVMOp::VGather:
        case EVMOp::VAll:
        case EVMOp::VAny:
        case EVMOp::VShuffle:
        case EVMOp::VShuffleDynamic:
        case EVMOp::VICast:
        case EVMOp::VI2F:
        case EVMOp::VF2I:
        case EVMOp::VFCast:
        case EVMOp::VIAdd:
        case EVMOp::VISub:
        case EVMOp::VIMul:
        case EVMOp::VFAdd:
        case EVMOp::VFSub:
        case EVMOp::VFMul:
        case EVMOp::VIAnd:
        case EVMOp::VIOr:
        case EVMOp::VIXor:
        case EVMOp::VIShl:
        case EVMOp::VIShrU:
        case EVMOp::VIShrS:
        case EVMOp::VIBitNot:
        case EVMOp::VINot:
        case EVMOp::VI2B:
        case EVMOp::VFNot:
        case EVMOp::VF2B:
        case EVMOp::VICmpLTU:
        case EVMOp::VICmpLTS:
        case EVMOp::VICmpGTU:
        case EVMOp::VICmpGTS:
        case EVMOp::VICmpLEU:
        case EVMOp::VICmpLES:
        case EVMOp::VICmpGEU:
        case EVMOp::VICmpGES:
        case EVMOp::VICmpEQ:
        case EVMOp::VICmpNE:
        case EVMOp::VFCmpLT:
        case EVMOp::VFCmpGT:
        case EVMOp::VFCmpLE:
        case EVMOp::VFCmpGE:
        case EVMOp::VFCmpEQ:
        case EVMOp::VFCmpNE:
            ExecVectorOp(regs, instr);
            break;
        case EVMOp::INeg:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = WrapNeg<int64_t>(ReadOperand(regs, instr.Operands[1]));
            break;
        case EVMOp::FNeg: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            double tmp = ReadOperand<double>(regs, instr.Operands[1]);
            tmp = -tmp;
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(tmp);
            break;
        }
        case EVMOp::INot:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = !ReadOperand(regs, instr.Operands[1]);
            break;
        case EVMOp::IBitNot: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            auto value = ReadOperand<uint64_t>(regs, instr.Operands[1]);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(~value);
            break;
        }

        case EVMOp::IAdd:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, TWrapPlus<int64_t>{});
            break;
        case EVMOp::FAdd:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::plus<double>{});
            break;

        case EVMOp::ISub:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, TWrapMinus<int64_t>{});
            break;
        case EVMOp::FSub:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::minus<double>{});
            break;

        case EVMOp::IMulS:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, TWrapMultiplies<int64_t>{});
            break;
        case EVMOp::FMul:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::multiplies<double>{});
            break;

        case EVMOp::IDivS:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, TDefinedDivides<int64_t>{});
            break;
        case EVMOp::IDivU:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, TDefinedDivides<uint64_t>{});
            break;
        case EVMOp::IRemS:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, TDefinedModulus<int64_t>{});
            break;
        case EVMOp::IRemU:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, TDefinedModulus<uint64_t>{});
            break;
        case EVMOp::FDiv:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::divides<double>{});
            break;

        case EVMOp::IAnd:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::bit_and<int64_t>{});
            break;
        case EVMOp::IOr:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::bit_or<int64_t>{});
            break;
        case EVMOp::IXor:
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::bit_xor<int64_t>{});
            break;
        case EVMOp::IShl: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            auto lhs = ReadOperand<uint64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & 63;
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(lhs << rhs);
            break;
        }
        case EVMOp::IShrS: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            auto lhs = ReadOperand<int64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & 63;
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = lhs >> rhs;
            break;
        }
        case EVMOp::IShrU: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            auto lhs = ReadOperand<uint64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & 63;
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(lhs >> rhs);
            break;
        }
        case EVMOp::IExt:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr, ReadOperand(regs, instr.Operands[1]));
            break;
        // Narrow twins: separate ops, so that the 64-bit ones do not test Format.
        // A narrow operand is extended already, so a right shift keeps that form.
        case EVMOp::INegN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr,
                WrapNeg<int64_t>(ReadOperand(regs, instr.Operands[1])));
            break;
        case EVMOp::IBitNotN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr, ~ReadOperand(regs, instr.Operands[1]));
            break;
        case EVMOp::IAddN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr,
                EvalAlu<int64_t>(regs, instr, TWrapPlus<int64_t>{}));
            break;
        case EVMOp::ISubN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr,
                EvalAlu<int64_t>(regs, instr, TWrapMinus<int64_t>{}));
            break;
        case EVMOp::IMulSN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr,
                EvalAlu<int64_t>(regs, instr, TWrapMultiplies<int64_t>{}));
            break;
        case EVMOp::IDivSN:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr,
                EvalAlu<int64_t>(regs, instr, TDefinedDivides<int64_t>{}));
            break;
        // A narrow shift count is masked with the narrow width - 1.
        case EVMOp::IShlN: {
            auto lhs = ReadOperand<uint64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & (instr.ElementSizeInBytes() * 8 - 1);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ExtendNarrow(instr, std::bit_cast<int64_t>(lhs << rhs));
            break;
        }
        case EVMOp::IShrSN: {
            auto lhs = ReadOperand<int64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & (instr.ElementSizeInBytes() * 8 - 1);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = lhs >> rhs;
            break;
        }
        case EVMOp::IShrUN: {
            auto lhs = ReadOperand<uint64_t>(regs, instr.Operands[1]);
            auto rhs = ReadOperand<uint64_t>(regs, instr.Operands[2]) & (instr.ElementSizeInBytes() * 8 - 1);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(lhs >> rhs);
            break;
        }

        case EVMOp::ICmpLTS: // <
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::less<int64_t>{});
            break;
        case EVMOp::ICmpLTU: // <
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, std::less<uint64_t>{});
            break;
        case EVMOp::FCmpLT: // <
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::less<double>{});
            break;

        case EVMOp::ICmpGTS: // >
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::greater<int64_t>{});
            break;
        case EVMOp::ICmpGTU: // >
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, std::greater<uint64_t>{});
            break;
        case EVMOp::FCmpGT: // >
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::greater<double>{});
            break;

        case EVMOp::ICmpLES: // <=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::less_equal<int64_t>{});
            break;
        case EVMOp::ICmpLEU: // <=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, std::less_equal<uint64_t>{});
            break;
        case EVMOp::FCmpLE: // <=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::less_equal<double>{});
            break;

        case EVMOp::ICmpGES: // >=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::greater_equal<int64_t>{});
            break;
        case EVMOp::ICmpGEU: // >=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<uint64_t>(regs, instr, std::greater_equal<uint64_t>{});
            break;
        case EVMOp::FCmpGE: // >=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::greater_equal<double>{});
            break;

        case EVMOp::ICmpEQ: // ==
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::equal_to<int64_t>{});
            break;
        case EVMOp::FCmpEQ: // ==
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::equal_to<double>{});
            break;

        case EVMOp::ICmpNE: // !=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<int64_t>(regs, instr, std::not_equal_to<int64_t>{});
            break;
        case EVMOp::FCmpNE: // !=
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<double>(regs, instr, std::not_equal_to<double>{});
            break;

        case EVMOp::Cmov:
            // TODO: dont use ReadOperand
        case EVMOp::Mov: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            if (instr.Format != 3) {
                const size_t size = instr.SizeInBytes();
                assert(static_cast<size_t>(instr.Operands[0].Tmp.Idx) + size <= regs.Size());
                CopyOperand(regs.Data() + instr.Operands[0].Tmp.Idx, size, instr.Operands[1], regs);
                break;
            }
            int64_t val = ReadOperand(regs, instr.Operands[1]);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = val;
            break;
        }
        case EVMOp::Bitcast: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ReadOperand(
                regs,
                instr.Operands[1]);
            break;
        }

        case EVMOp::FNeg32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = FloatBits(-ReadOperand<float>(regs, instr.Operands[1]));
            break;
        case EVMOp::FAdd32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::plus<float>{});
            break;
        case EVMOp::FSub32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::minus<float>{});
            break;
        case EVMOp::FMul32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::multiplies<float>{});
            break;
        case EVMOp::FDiv32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::divides<float>{});
            break;
        case EVMOp::FCmpLT32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::less<float>{});
            break;
        case EVMOp::FCmpGT32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::greater<float>{});
            break;
        case EVMOp::FCmpLE32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::less_equal<float>{});
            break;
        case EVMOp::FCmpGE32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::greater_equal<float>{});
            break;
        case EVMOp::FCmpEQ32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::equal_to<float>{});
            break;
        case EVMOp::FCmpNE32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = EvalAlu<float>(regs, instr, std::not_equal_to<float>{});
            break;
        case EVMOp::I2F32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = FloatBits(
                static_cast<float>(ReadOperand<int64_t>(regs, instr.Operands[1])));
            break;
        case EVMOp::B2F32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = FloatBits(
                ReadOperand<int64_t>(regs, instr.Operands[1]) ? -1.0f : 0.0f);
            break;
        case EVMOp::F2I32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = NarrowResult(instr, NativeFloatToInt<int64_t>(
                ReadOperand<float>(regs, instr.Operands[1])));
            break;
        case EVMOp::U2F32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = FloatBits(
                static_cast<float>(ReadOperand<uint64_t>(regs, instr.Operands[1])));
            break;
        case EVMOp::F2U32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(
                FloatToUnsigned<uint64_t>(ReadOperand<float>(regs, instr.Operands[1])));
            break;
        case EVMOp::FExt32:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(
                static_cast<double>(ReadOperand<float>(regs, instr.Operands[1])));
            break;
        case EVMOp::FTrunc64:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = FloatBits(
                static_cast<float>(ReadOperand<double>(regs, instr.Operands[1])));
            break;
        case EVMOp::I2F: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            int64_t ival = ReadOperand<int64_t>(regs, instr.Operands[1]);
            double fval = static_cast<double>(ival);
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(fval);
            break;
        }
        case EVMOp::B2F:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(
                ReadOperand<int64_t>(regs, instr.Operands[1]) ? -1.0 : 0.0);
            break;
        case EVMOp::F2I: {
            assert(instr.Operands[0].Tmp.Idx >= 0);
            double fval = ReadOperand<double>(regs, instr.Operands[1]);
            int64_t ival = NarrowResult(instr, NativeFloatToInt<int64_t>(fval));
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = ival;
            break;
        }
        case EVMOp::U2F:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(
                static_cast<double>(ReadOperand<uint64_t>(regs, instr.Operands[1])));
            break;
        case EVMOp::F2U:
            regs.Get<int64_t>(instr.Operands[0].Tmp.Idx) = std::bit_cast<int64_t>(
                FloatToUnsigned<uint64_t>(ReadOperand<double>(regs, instr.Operands[1])));
            break;

        case EVMOp::INeg128:
        case EVMOp::IBitNot128:
        case EVMOp::INot128:
        case EVMOp::I2B128:
        case EVMOp::IAdd128:
        case EVMOp::ISub128:
        case EVMOp::IMul128:
        case EVMOp::IDivS128:
        case EVMOp::IDivU128:
        case EVMOp::IRemS128:
        case EVMOp::IRemU128:
        case EVMOp::IAnd128:
        case EVMOp::IOr128:
        case EVMOp::IXor128:
        case EVMOp::IShl128:
        case EVMOp::IShrS128:
        case EVMOp::IShrU128:
        case EVMOp::ICmpLTS128:
        case EVMOp::ICmpLTU128:
        case EVMOp::ICmpGTS128:
        case EVMOp::ICmpGTU128:
        case EVMOp::ICmpLES128:
        case EVMOp::ICmpLEU128:
        case EVMOp::ICmpGES128:
        case EVMOp::ICmpGEU128:
        case EVMOp::ICmpEQ128:
        case EVMOp::ICmpNE128:
        case EVMOp::CmovS128:
        case EVMOp::SExt128:
        case EVMOp::B2I128:
        case EVMOp::CmovU128:
        case EVMOp::ZExt128:
        case EVMOp::Trunc128:
        case EVMOp::I2F128S:
        case EVMOp::I2F128U:
        case EVMOp::F2I128:
        case EVMOp::F2U128:
        case EVMOp::Lde128:
        case EVMOp::Ste128:
            ExecInt128Op(regs, instr);
            break;
        case EVMOp::ArgTmp128: {
            Runtime.Args.push_back(0);
            break;
        }

        case EVMOp::Jmp: {
            assert(instr.Operands[0].Type == TVMOperand::EType::Imm);
            pc = reinterpret_cast<TVMInstr*>(instr.Operands[0].Imm.Value);
            break;
        }
        case EVMOp::Cmp: {
            int64_t cmp = ReadOperand(regs, instr.Operands[0]);
            assert(instr.Operands[1].Type == TVMOperand::EType::Imm);
            assert(instr.Operands[2].Type == TVMOperand::EType::Imm);
            int64_t trueLabel = instr.Operands[1].Imm.Value;
            int64_t falseLabel = instr.Operands[2].Imm.Value;
            if (cmp) {
                pc = reinterpret_cast<TVMInstr*>(trueLabel);
            } else {
                pc = reinterpret_cast<TVMInstr*>(falseLabel);
            }
            break;
        }
        case EVMOp::ArgTmp:
        case EVMOp::ArgConst: {
            Runtime.Args.push_back(ReadOperand(regs, instr.Operands[0]));
            break;
        }
        case EVMOp::ECall: {// external call
            auto* func = reinterpret_cast<NFFI::IFunction*>(instr.Operands[1].Imm.Value);
            const int32_t dstTmp = instr.Operands[0].Tmp.Idx;
            auto structDst = materializeStructTmp(*frame, dstTmp, nullptr);
            if (structDst) {
                Runtime.Args.insert(Runtime.Args.begin(), *structDst);
            }

            if (dstTmp >= 0) {
                auto ret = (*func)(reinterpret_cast<const uint64_t*>(Runtime.Args.data()), Runtime.Args.size());
                regs.Get<int64_t>(dstTmp) = structDst.value_or(NarrowResult(instr, static_cast<int64_t>(ret)));
            } else {
                (*func)(reinterpret_cast<const uint64_t*>(Runtime.Args.data()), Runtime.Args.size());
            }
            Runtime.Args.clear();

            break;
        }
        case EVMOp::Call: {
            // An indirect call reads a fnptr, the function index + 1 (0 is null), from a register.
            const int64_t calleeId = instr.Operands[1].Type == TVMOperand::EType::Imm
                ? instr.Operands[1].Imm.Value
                : ReadOperand(regs, instr.Operands[1]) - 1;
            if (calleeId < 0 || calleeId >= static_cast<int64_t>(Module.Functions.size())) {
                // The text of the __ensure that LLVM code fails with.
                throw std::runtime_error("Runtime assertion failed: call through a null fnptr");
            }
            TFunction* calleeFn = Module.Functions.data() + calleeId;

            if (!calleeFn->Exec) {
                calleeFn->Exec = &Compiler.Compile(*calleeFn);
            }
            auto* calleeExec = calleeFn->Exec;

            frame->PC = pc; // return address
            const auto base = Runtime.Stack.size();
            const auto frameEnd = base + calleeExec->NumLocals; // NumLocals is bytes
            // Register windows of active calls count toward the same limit as their locals.
            const size_t windowOffset = instr.Operands[2].Imm.Value;
            const auto registersEnd = Runtime.Regs.WindowEnd(windowOffset, calleeExec->RegisterFileSize);
            if (frameEnd > MaxStackSize || registersEnd > MaxStackSize - frameEnd) {
                throw std::runtime_error("Stack overflow in interpreter");
            }
            // The caller has written the arguments to the start of the callee's window.
            const size_t registerBase = Runtime.Regs.Push(
                windowOffset,
                calleeExec->RegisterFileSize,
                calleeExec->RegisterFileAlignment,
                calleeExec->Params.Bytes);
            Runtime.Stack.resize(frameEnd, 0);

            auto link = TReturnLink {
                .CallerDst = instr.Operands[0].Tmp.Idx,
                .CalleeIsCoroutine = calleeFn->IsCoroutine,
                .CalleeReturnsVoid = calleeFn->CoroutineResultTypeId >= 0
                    && Module.Types.IsVoid(calleeFn->CoroutineResultTypeId),
            };

            callStack.emplace_back(TFrame {
                .Exec = calleeExec,
                .StackBase = base,
                .PC = &calleeExec->VMCode[0],
                .Name = calleeFn->Name,
                .ReturnLink = link,
                .RegisterBase = registerBase,
            });
            frame = &callStack.back();
            pc = frame->PC;
            regs = Runtime.Regs.View();
            locals = Runtime.Stack.data() + base;
            break;
        }
        case EVMOp::Await:
        case EVMOp::AwaitVoid: {
            frame->PC = pc;
            return false;
        }
        case EVMOp::Ret128:
            Runtime.Ret128Value = ReadOperand<__int128_t>(regs, instr.Operands[0]);
            retVal = static_cast<int64_t>(Runtime.Ret128Value);
            retIs128 = true;
            [[fallthrough]];
        case EVMOp::Ret:
        case EVMOp::RetVec:
            if (instr.Op == EVMOp::RetVec) {
                retVecSize = instr.SizeInBytes();
                Runtime.RetBytes.assign(regs.Data() + instr.Operands[0].Tmp.Idx,
                                        regs.Data() + instr.Operands[0].Tmp.Idx + retVecSize);
                retVal = 0;
            } else if (!retIs128) {
                retVal = ReadOperand(regs, instr.Operands[0]);
            }
        case EVMOp::RetVoid: {
            auto base = frame->StackBase;
            auto returnLink = frame->ReturnLink;
            callStack.pop_back();
            if (callStack.empty()) {
                return true;
            } else {
                auto& callerFrame = callStack.back();
                assert(returnLink);
                auto link = *returnLink;

                std::optional<int64_t> materializedRet;
                if (retVal.has_value()) {
                    materializedRet = materializeStructTmp(
                        callerFrame, link.CallerDst, reinterpret_cast<const void*>(*retVal));
                }

                Runtime.Stack.resize(base);
                Runtime.Regs.Pop(callerFrame.RegisterBase, callerFrame.Exec->RegisterFileSize);
                frame = &callerFrame;
                pc = callerFrame.PC;
                regs = Runtime.Regs.View();
                locals = Runtime.Stack.data() + callerFrame.StackBase;
                if (link.CallerDst >= 0 && link.CalleeIsCoroutine) {
                    ITypeErasedFuture* completed = nullptr;
                    if (link.CalleeReturnsVoid) {
                        completed = MakeCompletedVoidFuture();
                    } else {
                        completed = MakeCompletedValueFuture(static_cast<uint64_t>(retVal.value_or(0)));
                    }
                    regs.Get<int64_t>(link.CallerDst) = reinterpret_cast<int64_t>(completed);
                } else if (retVecSize != 0 && link.CallerDst >= 0) {
                    std::memcpy(regs.Data() + link.CallerDst, Runtime.RetBytes.data(), retVecSize);
                } else if (retIs128 && link.CallerDst >= 0) {
                    regs.Get<__int128_t>(link.CallerDst) = Runtime.Ret128Value;
                } else if (retVal.has_value() && link.CallerDst >= 0) {
                    regs.Get<int64_t>(link.CallerDst) = materializedRet.value_or(*retVal);
                }
                retVal = std::nullopt;
                retIs128 = false;
                retVecSize = 0;
            }
            break;
        }
        default:
            std::cerr << "Unknown instruction: '" << (int)instr.Op << "'\n";
            throw std::runtime_error("Unknown instruction");
            break;
        }
    }
}

} // namespace NIR
} // namespace NQumir

#pragma once

#include <qumir/ir/type.h>

#include <cstdint>
#include <type_traits>

namespace NQumir {
namespace NIR {

// A narrow integer is held in 64 bits sign- or zero-extended from its width, as LLVM
// extends it; this gives that form to a 64-bit result of an operation of type `kind`.
inline int64_t ExtendToWord(EKind kind, int64_t value) {
    switch (kind) {
        case EKind::I8: return static_cast<int8_t>(value);
        case EKind::I16: return static_cast<int16_t>(value);
        case EKind::I32: return static_cast<int32_t>(value);
        case EKind::U8: return static_cast<uint8_t>(value);
        case EKind::U16: return static_cast<uint16_t>(value);
        case EKind::U32: return static_cast<uint32_t>(value);
        default: return value;
    }
}

// Integer add/sub/mul/neg wrap around like LLVM's non-nsw ops; signed C++
// arithmetic would be undefined behaviour on overflow.
template<typename T>
using TWrapUnsigned = std::conditional_t<sizeof(T) == 16, __uint128_t, uint64_t>;

template<typename T>
struct TWrapPlus {
    T operator()(T a, T b) const { return static_cast<T>(static_cast<TWrapUnsigned<T>>(a) + static_cast<TWrapUnsigned<T>>(b)); }
};

template<typename T>
struct TWrapMinus {
    T operator()(T a, T b) const { return static_cast<T>(static_cast<TWrapUnsigned<T>>(a) - static_cast<TWrapUnsigned<T>>(b)); }
};

template<typename T>
struct TWrapMultiplies {
    T operator()(T a, T b) const { return static_cast<T>(static_cast<TWrapUnsigned<T>>(a) * static_cast<TWrapUnsigned<T>>(b)); }
};

template<typename T>
T WrapNeg(T a) {
    return static_cast<T>(TWrapUnsigned<T>{0} - static_cast<TWrapUnsigned<T>>(a));
}

} // namespace NIR
} // namespace NQumir

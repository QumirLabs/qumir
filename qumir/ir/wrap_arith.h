#pragma once

#include <qumir/ir/type.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace NQumir {
namespace NIR {

// Size of a narrow integer kind (i8..i32, u8..u32); 0 for every other kind.
inline size_t NarrowIntegerBytes(EKind kind) {
    switch (kind) {
        case EKind::I8: case EKind::U8: return 1;
        case EKind::I16: case EKind::U16: return 2;
        case EKind::I32: case EKind::U32: return 4;
        default: return 0;
    }
}

inline bool IsSignedNarrowInteger(EKind kind) {
    return kind == EKind::I8 || kind == EKind::I16 || kind == EKind::I32;
}

// The low `bytes` (1..8) bytes of `value`, sign- or zero-extended to 64 bits.
inline int64_t ExtendFromBytes(uint64_t value, size_t bytes, bool isSigned) {
    const int shift = 64 - 8 * static_cast<int>(bytes);
    const uint64_t high = value << shift;
    return isSigned ? std::bit_cast<int64_t>(high) >> shift : std::bit_cast<int64_t>(high >> shift);
}

// A narrow integer is held in 64 bits sign- or zero-extended from its width, as LLVM
// extends it; this gives that form to a 64-bit result of an operation of type `kind`.
inline int64_t ExtendToWord(EKind kind, int64_t value) {
    const size_t bytes = NarrowIntegerBytes(kind);
    return bytes == 0 ? value : ExtendFromBytes(value, bytes, IsSignedNarrowInteger(kind));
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

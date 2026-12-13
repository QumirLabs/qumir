# oz-lang semantics

This page defines what an oz-lang program computes. The
[oz-lang guide](core-lang.md) teaches the language; where the two differ, this
page is the rule.

Every backend implements the same semantics: the interpreter (VM), LLVM for
native code and WebAssembly, and TPDE, at every optimization level. A program
whose behaviour is defined here gives the same result on all of them; any
difference is a compiler bug.

Two words have a fixed meaning below:

- **Undefined**: the program has no meaning. Backends and optimization levels
  may give different results, crash, or appear to work. The compiler does not
  diagnose it; a correct program never does it.
- **Fault**: the program stops with an error, the same on every backend. See
  [faults](#faults).

## Integers

`iN` is an `N`-bit two's-complement integer and `uN` an `N`-bit unsigned
integer, for `N` of 8, 16, 32, 64, and 128. A value of a type is always in
the range of that type; no operation computes a narrow type in a wider one.

### Arithmetic

`+`, `-`, `*`, and unary `-` wrap: the result is the exact mathematical
result reduced modulo 2^N into the range of the type. Overflow is neither
undefined nor a fault. For example, `(+ (: 255 u8) (: 1 u8))` is 0,
`(- (: -128 i8))` is -128, and `(- (: 0 u32) (: 1 u32))` is 4294967295.

`//` truncates toward zero and `%` takes the sign of the dividend, so
`(// -7 2)` is -3 and `(% -7 2)` is -1. Division never faults:

| Case | `//` | `%` |
|---|---|---|
| `x` and 0 | 0 | 0 |
| signed `MIN` and -1 | `MIN` | 0 |

`/` divides in floating point; integer operands are converted to `f64`
first, so `(/ 7 2)` is 3.5.

The operands of an arithmetic operator or a comparison get one common type:
the type of the operand to which the other converts implicitly (see
[integer widths](core-lang.md#integer-widths)). An unannotated literal takes
the type of the other operand. With an integer and a float operand the
operation is done in floating point. Operands with no common type, such as
`i32` and `u32` variables, are a compile error.

### Bit operations and shifts

`&`, `|`, `^`, and `~` act on the bits of the two's-complement or binary
representation. `<<` shifts left. `>>` shifts right arithmetically for a
signed type and logically for an unsigned type.

A shift count is reduced modulo the width N: only its low log2(N) bits are
used. `(<< (: 1 u32) 33)` is 2, and `(<< 1 64)` is 1.

### Comparisons

Signed types compare as signed numbers and unsigned types as unsigned
numbers. A comparison sees the wrapped result: `(< (+ x y) 0)` on `i32`
values is true when the `i32` sum overflowed to a negative number.

## Booleans

`bool` has two values, `#f` and `#t`. In comparisons `#f` is less than `#t`,
for scalars and for every vector lane. Scalar `&&` and `||` evaluate their
second operand only when needed; see [evaluation order](#evaluation-order).
Booleans take no part in arithmetic or bit operations; convert them first.

## Conversions

`cast` converts a value. Implicit conversions are the subset of these that
preserve every value.

| From | To | Result |
|---|---|---|
| integer | integer | The value reduced modulo 2^N into the target's range: `(cast (: 300 i64) u8)` is 44, `(cast (: -1 i8) u16)` is 65535, `(cast (: 200 u8) i8)` is -56 |
| integer | float | The nearest value of the float type; ties go to the even one |
| float | integer | Truncated toward zero; NaN and values outside the target's range are not defined yet |
| `f32` | `f64` | Exact |
| `f64` | `f32` | The nearest `f32` value, ties to even; too large values become infinities |
| `bool` | number | As the integer -1 for `#t` and 0 for `#f`: `#t` is 255 as `u8` and -1.0 as `f64` |
| number | `bool` | `#t` when the value is nonzero |

Vector `cast` converts each lane by the same rule. A `bool` lane converts to
-1 too; the VM and LLVM backends still give 1 for a lane, a known bug.

`bitcast` keeps the bytes, in the target's byte order, and gives them another
type of equal size. A `bool` vector as a `bitcast` source has one byte per
lane, 0 or 1; that is its storage, not a numeric conversion.

An unannotated integer literal is `i64` and a floating-point literal is
`f64`. An integer literal annotated with a type that cannot hold it, such as
`(: 300 u8)`, has no defined value yet.

## Floating point

`f32` and `f64` are IEEE 754 binary32 and binary64. `+`, `-`, `*`, and `/`
round the exact result to the nearest value of the operand type, ties to
even. Every operation rounds once in its own type: there is no contraction
into fused multiply-add, no reassociation, and no wider intermediate.
Division by zero gives an infinity or NaN; floating point never faults.

Comparisons with a NaN operand are false, except `!=`, which is true.

Not defined yet: a float to integer conversion of NaN or of a value outside
the target's range, and the sign and payload bits of a NaN result.

## Evaluation order

- The operands of an operator, the arguments of `call` and `output`, and the
  field values of `struct` are evaluated left to right, each completely
  before the next.
- An assignment to an element, `(= a [i] v)`, evaluates the index before
  the value. The components of a multidimensional index `[i j]` are evaluated
  in an unspecified order.
- Scalar `&&` and `||` evaluate the second operand only when the first does
  not decide the result. Vector `&&`, `||`, and `builtin::select` evaluate
  all operands.
- `if` evaluates its condition, then exactly one branch.
- `for` evaluates its first, last, and step expressions once, before the
  first iteration, in an unspecified order. `times` evaluates its count
  once.

## Parameters and aliasing

Numbers, booleans, vectors, structures, and fnptrs are passed by value: the
function gets its own copy. Pointer, reference, and array parameters give the
function access to memory it shares with the caller.

**Exclusive parameters.** During a call, memory modified through a pointer,
reference, or array parameter must be accessed only through that parameter
and pointers derived from it. Memory read through such a parameter must not
be modified by any other path during the call. The other paths include other
parameters, globals, and pointers the function obtains elsewhere; the rule
holds in the functions it calls as well. Several parameters may read the same
memory, and disjoint parts of one buffer may be passed as separate parameters.

Breaking this rule is undefined. The compiler does not check it. The LLVM
backend marks every pointer parameter of a function `noalias` and optimizes on
the assumption, so a violation can change results with the optimization
level. Here `-O0` returns 2 and `-O3` returns 1:

```text
(fun clobber ((var a <ptr u64>) (var b <ptr u64>)) -> u64
  (block
    (= a [0] (: 1 u64))
    (= b [0] (: 2 u64))
    (return (index a 0))))

(call clobber p p)   ; undefined: both parameters write one element
```

## Memory access and alignment

Arrays, strings, and pointers are not bounds-checked. Reading or writing an
element outside the storage, through a null pointer, or through a pointer to
storage whose lifetime has ended is undefined.

An access through `<ptr T>` needs an address aligned for `T`:

| `T` | Alignment in bytes |
|---|---|
| Number, `bool`, pointer, fnptr | Its size |
| Vector | Its element's size |
| Structure | The largest alignment of its fields |

A misaligned access is undefined. `builtin::gather`, `builtin::memcpy`,
`builtin::memmove`, `builtin::memcmp`, and the byte-matching builtins accept
any alignment.

## Faults

A fault stops the program with an error message. No later code of the
program runs, and scope cleanup does not run. The faults are:

- `assert` with a false condition.
- A call through a null fnptr.
- A vector lane index outside `0` to `N - 1`, in a lane read or in a
  `builtin::shuffle` index vector.

Integer overflow and division by zero are defined above and are not faults.
Running out of stack is undefined.

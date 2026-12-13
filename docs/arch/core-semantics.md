# oz-lang semantics

This page defines what an oz-lang program computes. The
[oz-lang guide](core-lang.md) teaches the language; where the two differ, this
page is the rule.

Every backend implements the same semantics: the interpreter (VM), LLVM for
native code and WebAssembly, and TPDE, at every optimization level. A program
whose behaviour is defined here gives the same result on all of them; any
difference is a compiler bug. The ones known today are listed under
[known gaps](#known-gaps).

Two words have a fixed meaning below:

- **Undefined**: the program has no meaning. Backends and optimization levels
  may give different results, crash, or appear to work. The compiler does not
  diagnose it; a correct program never does it.
- **Fault**: the program stops with an error. See [faults](#faults).

## Integers

`iN` is an `N`-bit two's-complement integer and `uN` an `N`-bit unsigned
integer, for `N` of 8, 16, 32, 64, and 128. A value of a type is always in
the range of that type; no operation computes a narrow type in a wider one.

### Arithmetic

`+`, `-`, `*`, and unary `-` wrap: the result is the exact mathematical
result reduced modulo 2^N into the range of the type. For example,
`(+ (: 255 u8) (: 1 u8))` is 0, `(- (: -128 i8))` is -128, and
`(- (: 0 u32) (: 1 u32))` is 4294967295. This is planned to change: overflow
of these plain operators is to become a fault in checked builds, and code
that means to wrap will use `+%`, `-%`, and `*%`. Do not rely on the plain
operators wrapping.

`//` truncates toward zero and `%` takes the sign of the dividend. Division
never faults:

| Case | `//` | `%` |
|---|---|---|
| `x` and 0 | 0 | 0 |
| signed `MIN` and -1 | `MIN` | 0 |

`/` divides in floating point. It converts two integer operands to `f64`.

### Operand types

The operands of an arithmetic operator or a comparison get one common type:

- Two integers take the type to which the other converts implicitly (see
  [integer widths](core-lang.md#integer-widths)). Without one, as for `i32`
  and `u32` variables, the program is rejected.
- An integer and a float take the float's type: with `x` an `f32`,
  `(+ (: 16777217 i64) x)` is computed in `f32`.
- Two floats take the wider type.

### Literals

An unannotated integer literal is `i64`, and a floating-point literal is
`f64`. As an operand, an integer literal takes the type of the other operand
when its value fits that type and otherwise stays `i64`: for a `u8` variable
`a`, `(+ a 100)` is a `u8` and `(+ a 300)` is the `i64` 500. A floating-point
literal takes the type of a float operand. As a call argument, an integer
literal takes the parameter's integer type, and a value that does not fit it is
rejected; a floating-point literal converts as any float does (see
[conversions](#conversions)).

An integer literal annotated with a type that cannot hold it, such as
`(: 300 u8)`, is undefined
([#339](https://github.com/QumirLabs/qumir/issues/339)).

### Bit operations and shifts

`&`, `|`, `^`, and `~` act on the bits of the two's-complement or binary
representation; `xor` is the same operation as `^`. `<<` shifts left. `>>`
shifts right arithmetically for a signed type and logically for an unsigned
type.

A shift count is reduced modulo the width N: only its low log2(N) bits are
used. `(<< (: 1 u32) 33)` is 2, and `(<< 1 64)` is 1.

### Comparisons

Signed types compare as signed numbers and unsigned types as unsigned
numbers. A comparison sees the wrapped result: `(< (+ x y) 0)` on `i32`
values is true when the `i32` sum overflowed to a negative number.

## Booleans

`bool` has two values, `#f` and `#t`. In comparisons `#f` is less than `#t`,
for scalars and for every vector lane. A scalar `bool` takes no part in
arithmetic or bit operations. On `<vec bool N>`, `&`, `|`, and `^` act
lane by lane as and, or, and exclusive or. For `&&` and `||` see
[evaluation order](#evaluation-order).

## Conversions

`cast` converts a value. An implicit conversion, in an assignment, a call
argument, or a returned value, gives the same result as the `cast`. Implicit integer conversions
keep every value (see [integer widths](core-lang.md#integer-widths)). Three
other implicit conversions can lose information:

- integer to float rounds: an `i32` 16777217 assigned to an `f32` is 16777216;
- float to integer truncates: an `f64` 0.5 assigned to an `i64`, or passed
  to an `i64` parameter, is 0, and a `-> i64` function returning 2.75
  returns 2;
- number to `bool` is `(!= x 0)`: `(= b 2)` makes `b` `#t`, and so does
  returning 2 from a `-> bool` function.

Whether the last two stay implicit is an open question
([#352](https://github.com/QumirLabs/qumir/issues/352)).
A conversion between builtin types cannot be overridden by an
[`(operator "cast")` function](core-lang.md#operators-conversions-and-printers).

| From | To | Result |
|---|---|---|
| integer | integer | The value reduced modulo 2^N into the target's range: `(cast (: 300 i64) u8)` is 44, `(cast (: -1 i8) u16)` is 65535, `(cast (: 200 u8) i8)` is -56 |
| integer | float | The nearest value of the float type; ties go to the even one |
| float | integer | Truncated toward zero; NaN and values out of range are below |
| `f32` | `f64` | Exact |
| `f64` | `f32` | The nearest `f32` value, ties to even; too large values become infinities |
| `bool` | number | As the integer -1 for `#t` and 0 for `#f`: `#t` is 255 as `u8` and -1.0 as `f64` |
| number | `bool` | `(!= x 0)`: NaN gives `#t` and -0.0 gives `#f` |

A float that is NaN or out of the target's range converts:

- to `i64` and `i128`: to the nearest of `MIN` and `MAX`; NaN gives 0;
- to any other integer type: undefined
  ([#288](https://github.com/QumirLabs/qumir/issues/288)).

A vector `cast` converts each lane by the same rules.

`bitcast` keeps the bytes, in the target's byte order, and gives them another
type of equal size. A `bool` vector as a `bitcast` source has one byte per
lane, 0 or 1; that is its storage, not a numeric conversion.

## Floating point

`f32` and `f64` are IEEE 754 binary32 and binary64. `+`, `-`, `*`, and `/`
round the exact result to the nearest value of the operand type, ties to
even. Every operation rounds once in its own type: there is no contraction
into fused multiply-add, no reassociation, and no wider intermediate.
Division by zero gives an infinity or NaN; floating point never faults.
A NaN result may have any sign and payload bits; only `bitcast` shows them.

Comparisons with a NaN operand are false, except `!=`, which is true.

## Evaluation order

- The operands of an operator, the arguments of `call`, the field values of
  `struct`, and the components of a multidimensional index `[i j]` (not yet:
  [#344](https://github.com/QumirLabs/qumir/issues/344)) are evaluated left to right, each completely
  before the next.
- `output` evaluates and writes its arguments one at a time: each argument
  is written before the next is evaluated.
- An assignment to an element, `(= a [i] v)`, evaluates the index before
  the value.
- Scalar `&&` and `||` evaluate the second operand only when the first does
  not decide the result. Vector `&&`, `||`, and `builtin::select` evaluate
  all operands, so a selection cannot protect an invalid load or division in
  an unselected lane.
- `if` evaluates its condition, then exactly one branch.
- `for` evaluates its first, step, and last expressions once, in that
  order, before the first iteration. `times` evaluates its count once.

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

Breaking this rule is undefined. It is not checked yet, and a check of the
arguments at a call could find only overlapping arguments: the other paths
stay the programmer's responsibility. The LLVM backend marks every pointer
parameter of a function `noalias` and optimizes on the assumption, so a
violation can change results with the optimization level. Here `-O0` returns
2 and `-O3` returns 1:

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

A fault stops the program with an error. No later code of the program runs,
and scope cleanup does not run. The text of the error is not part of the
semantics. The faults are:

- `assert` with a false condition.
- A call through a null fnptr.
- A vector lane index outside `0` to `N - 1`, in a lane read or in a
  `builtin::shuffle` index vector.

Division by zero is not a fault, and integer overflow is not one yet (see
[arithmetic](#arithmetic)). Running out of stack is undefined.

## Known gaps

The compiler differs from this page in these cases:

- A `bool` vector lane converts to 1, not -1, on the VM and LLVM
  ([#269](https://github.com/QumirLabs/qumir/issues/269)).
- The components of a multidimensional index are evaluated last to first
  ([#344](https://github.com/QumirLabs/qumir/issues/344)).
- Vector integer `//` and `%` compile but fail at run time
  ([#348](https://github.com/QumirLabs/qumir/issues/348)).
- On x86-64 a float to `i64` conversion of NaN or of a value out of range
  gives `MIN` on the VM, LLVM, and TPDE
  ([#354](https://github.com/QumirLabs/qumir/issues/354)).
- Optimized LLVM code does not saturate vector lanes converted from float to
  `i64` ([#353](https://github.com/QumirLabs/qumir/issues/353)).
- LLVM code assumes more alignment than the table gives: a structure read
  through `<ptr S>` assumes 8 bytes
  ([#349](https://github.com/QumirLabs/qumir/issues/349)), a vector field is
  aligned to its size ([#170](https://github.com/QumirLabs/qumir/issues/170)),
  and `i128` elements to 16 bytes while array storage is aligned to 8
  ([#345](https://github.com/QumirLabs/qumir/issues/345)).

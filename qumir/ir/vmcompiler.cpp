#include "vmcompiler.h"
#include <qumir/align.h>
#include <qumir/ir/type.h>
#include <qumir/ir/vminstr.h>
#include <qumir/ir/wrap_arith.h>
#include <qumir/ir/passes/transforms/pipeline.h>

#include <cassert>
#include <algorithm>
#include <bit>
#include <iostream>
#include <iomanip>
#include <dlfcn.h>
#include <limits>
#include <unordered_set>

namespace NQumir {
namespace NIR {

using namespace NLiterals;

namespace {

struct TPackedFunction : public NFFI::IFunction {
    using TPacked = uint64_t(*)(const uint64_t* args, size_t argCount);

    explicit TPackedFunction(TPacked packed)
        : Packed(packed)
    { }

    uint64_t operator() (const uint64_t* args, size_t argCount) override {
        return Packed(args, argCount);
    }

    TPacked Packed;
};

// SysV register class of a struct (interpreted per target ABI inside the FFI):
// >16 bytes is Memory; otherwise each eightbyte is SSE only when every field
// overlapping it is floating point.
NFFI::EStructKind ClassifyStruct(int typeId, const TTypeTable& tt, size_t size) {
    if (size == 0 || size > 16) {
        return NFFI::EStructKind::Memory;
    }
    bool sse[2] = {true, true};
    size_t offset = 0;
    for (int fieldType : tt.GetStructFields(typeId)) {
        size_t fieldSize = static_cast<size_t>(tt.SizeInBytes(fieldType));
        if (fieldSize == 0) {
            continue;
        }
        offset = (offset + fieldSize - 1) / fieldSize * fieldSize; // natural alignment
        bool isFloat = tt.IsFloat(fieldType);
        for (size_t eb = offset / 8; eb <= (offset + fieldSize - 1) / 8 && eb < 2; ++eb) {
            if (!isFloat) {
                sse[eb] = false;
            }
        }
        offset += fieldSize;
    }
    if (size <= 8) {
        return sse[0] ? NFFI::EStructKind::Sse : NFFI::EStructKind::Int;
    }
    if (sse[0] && sse[1]) {
        return NFFI::EStructKind::SseSse;
    }
    if (sse[0]) {
        return NFFI::EStructKind::SseInt;
    }
    if (sse[1]) {
        return NFFI::EStructKind::IntSse;
    }
    return NFFI::EStructKind::IntInt;
}

bool Is128BitInteger(const TTypeTable& tt, int typeId) {
    if (typeId < 0) {
        return false;
    }
    auto kind = tt.GetKind(typeId);
    return kind == EKind::I128 || kind == EKind::U128;
}

uint8_t VectorFormat(const TTypeTable& types, int vectorType) {
    const int elementType = types.UnderlyingType(vectorType);
    const auto elementSize = static_cast<unsigned>(types.SizeInBytes(elementType));
    const auto count = static_cast<unsigned>(types.VectorSize(vectorType));
    if ((!types.IsInteger(elementType) && !types.IsFloat(elementType))
        || !std::has_single_bit(elementSize) || elementSize > 8
        || !std::has_single_bit(count) || count > 32)
    {
        throw std::runtime_error("Unsupported VM vector shape");
    }
    return TVMInstr::MakeFormat(std::countr_zero(elementSize), std::countr_zero(count));
}

// Register windows start at multiples of this, so a callee's window can start in its caller's.
constexpr int MaxRegisterAlignment = 16;

int RegisterAlignment(const TTypeTable& types, int typeId) {
    return Is128BitInteger(types, typeId)
        ? MaxRegisterAlignment
        : 8;
}

EArgKind ArgKind(const TTypeTable& types, int typeId, int size) {
    if (typeId < 0) {
        return EArgKind::Word;
    }
    if (types.GetKind(typeId) == EKind::Struct) {
        return EArgKind::Struct;
    }
    if (types.IsVector(typeId)) {
        return EArgKind::Vector;
    }
    if (size == 16) {
        return EArgKind::Int128;
    }
    return EArgKind::Word;
}

TParamLayout LayoutParams(const TTypeTable& types, const std::vector<int>& typeIds) {
    TParamLayout layout;
    for (const int typeId : typeIds) {
        const int size = (typeId >= 0)
            ? types.SizeInBytes(typeId)
            : 8;
        const EArgKind kind = ArgKind(types, typeId, size);
        const int alignment = RegisterAlignment(types, typeId);
        const int offset = AlignUp(layout.Bytes, alignment);
        layout.TypeIds.push_back(typeId);
        layout.Sizes.push_back(size);
        layout.Kinds.push_back(kind);
        layout.Offsets.push_back(offset);
        // The register of a struct parameter holds the address of the caller's struct.
        int registerBytes = std::max(8, size);
        if (kind == EArgKind::Struct) {
            registerBytes = 8;
        }
        layout.Bytes = offset + registerBytes;
        layout.Alignment = std::max(layout.Alignment, alignment);
    }
    return layout;
}

TParamLayout LayoutParams(const TTypeTable& types, const TFunction& function) {
    std::vector<int> typeIds;
    for (const auto& argLocal : function.ArgLocals) {
        typeIds.push_back(function.LocalTypes.at(argLocal.Idx));
    }
    return LayoutParams(types, typeIds);
}

// Copy format of a parameter register.
uint8_t ParamFormat(const TTypeTable& types, int typeId) {
    if (Is128BitInteger(types, typeId)) {
        return TVMInstr::MakeFormat(4);
    }
    return types.IsVector(typeId)
        ? VectorFormat(types, typeId)
        : TVMInstr::MakeFormat(3);
}

// The op that computes `op` in a narrow Format's width and extends its result: Load, ECall
// and F2I read Format themselves; a copy becomes IExt; the ALU ops have narrow twins.
EVMOp NarrowOp(EVMOp op) {
    switch (op) {
        case EVMOp::Mov:
        case EVMOp::Bitcast:
        case EVMOp::Trunc128: return EVMOp::IExt;
        case EVMOp::INeg: return EVMOp::INegN;
        case EVMOp::IBitNot: return EVMOp::IBitNotN;
        case EVMOp::IAdd: return EVMOp::IAddN;
        case EVMOp::ISub: return EVMOp::ISubN;
        case EVMOp::IMulS: return EVMOp::IMulSN;
        case EVMOp::IDivS: return EVMOp::IDivSN;
        case EVMOp::IShl: return EVMOp::IShlN;
        case EVMOp::IShrS: return EVMOp::IShrSN;
        case EVMOp::IShrU: return EVMOp::IShrUN;
        case EVMOp::Load:
        case EVMOp::ECall:
        case EVMOp::F2I:
        case EVMOp::F2I32: return op;
        default: throw std::runtime_error("VM: no op extends a narrow result of this op");
    }
}

// Format of a NarrowOp for i8..i32 and u8..u32, none for other types.
std::optional<uint8_t> NarrowFormat(const TTypeTable& types, int typeId) {
    if (typeId < 0) {
        return std::nullopt;
    }
    const auto kind = types.GetKind(typeId);
    const size_t bytes = NarrowIntegerBytes(kind);
    if (bytes == 0) {
        return std::nullopt;
    }
    return TVMInstr::MakeFormat(std::countr_zero(bytes)) | (IsSignedNarrowInteger(kind) ? TVMInstr::SignedElement : 0);
}

EKind ClassifyKind(int typeId, const TTypeTable& tt, NFFI::EStructKind& structKind) {
    EKind kind = tt.GetKind(typeId);
    structKind = (kind == EKind::Struct)
        ? ClassifyStruct(typeId, tt, static_cast<size_t>(tt.SizeInBytes(typeId)))
        : NFFI::EStructKind::None;
    return kind;
}

} // namespace

bool TVMCompiler::CompileVectorInstruction(const TFunction& function, const TInstr& instr, TVMInstr& out) {
    const auto& types = Module.Types;
    int vectorType = function.GetTmpType(instr.Dest.Idx);
    if (!types.IsVector(vectorType)) {
        vectorType = -1;
    }
    for (size_t i = 0; i < instr.OperandCount; ++i) {
        const auto& operand = instr.Operands[i];
        const int typeId = OperandType(function, Module, operand);
        if (types.IsVector(typeId)) {
            vectorType = typeId;
            if (operand.Type == TOperand::EType::Slot) {
                throw std::runtime_error("VM vector globals are not supported yet");
            }
        }
    }
    if (instr.Op == "ste"_op && types.IsPointer(OperandType(function, Module, instr.Operands[0]))) {
        const int pointee = types.UnderlyingType(OperandType(function, Module, instr.Operands[0]));
        if (types.IsVector(pointee)) {
            vectorType = pointee;
        }
    }
    // A vector call result is stored by the generic call path.
    if (vectorType < 0 || instr.Op == "call"_op) {
        return false;
    }
    out.Format = VectorFormat(types, vectorType);
    switch (instr.Op) {
        case "all"_op:
        case "any"_op:
        case "movemask"_op: {
            const bool packed = instr.Op == "movemask"_op;
            if (types.GetKind(types.UnderlyingType(vectorType)) != EKind::I1
                || types.GetKind(function.GetTmpType(instr.Dest.Idx)) != (packed ? EKind::U32 : EKind::I1))
            {
                throw std::runtime_error("Invalid VM vector reduction types");
            }
            out.Op = packed
                ? EVMOp::VMovemask
                : (instr.Op == "all"_op ? EVMOp::VAll : EVMOp::VAny);
            return true;
        }
        case "select"_op: {
            const int maskType = OperandType(function, Module, instr.Operands[0]);
            const int resultType = function.GetTmpType(instr.Dest.Idx);
            if (instr.OperandCount != 3 || resultType != vectorType
                || OperandType(function, Module, instr.Operands[1]) != resultType
                || !types.IsVector(maskType) || types.VectorSize(maskType) != types.VectorSize(resultType)
                || types.GetKind(types.UnderlyingType(maskType)) != EKind::I1
                || (instr.Operands[0].Type != TOperand::EType::Tmp
                    && (instr.Operands[0].Type != TOperand::EType::Imm || instr.Operands[0].Imm.Value != 0)))
            {
                throw std::runtime_error("Invalid VM vector select types");
            }
            out.Op = EVMOp::VSelect;
            if (instr.Operands[0].Type == TOperand::EType::Tmp) {
                out.Mask = instr.Operands[0].Tmp;
            }
            return true;
        }
        case "gather"_op: {
            const int resultType = function.GetTmpType(instr.Dest.Idx);
            const int pointerType = OperandType(function, Module, instr.Operands[0]);
            if (!types.IsPointer(pointerType) || types.UnderlyingType(pointerType) != types.UnderlyingType(resultType)
                || types.VectorSize(resultType) != types.VectorSize(vectorType)
                || types.GetKind(types.UnderlyingType(vectorType)) != EKind::I64)
            {
                throw std::runtime_error("Invalid VM vector gather types");
            }
            out.Op = EVMOp::VGather;
            out.Format = VectorFormat(types, resultType);
            return true;
        }
        case "shuffle"_op: {
            const int sourceType = OperandType(function, Module, instr.Operands[0]);
            if (function.GetTmpType(instr.Dest.Idx) != sourceType) {
                throw std::runtime_error("Invalid VM vector shuffle result");
            }
            out.Format = VectorFormat(types, sourceType);
            const int maskType = OperandType(function, Module, instr.Operands[1]);
            if (types.IsVector(maskType)) {
                const int elementType = types.UnderlyingType(maskType);
                if (!types.IsInteger(elementType) || types.GetKind(elementType) == EKind::I1
                    || types.VectorSize(sourceType) != types.VectorSize(maskType))
                {
                    throw std::runtime_error("Invalid VM dynamic shuffle mask");
                }
                out.Op = EVMOp::VShuffleDynamic;
                out.Format |= std::countr_zero(static_cast<unsigned>(types.SizeInBytes(elementType))) << 6;
                return true;
            }
            const auto& mask = Module.VectorShuffleMasks.at(instr.Operands[1].Imm.Value);
            if (mask.size() != static_cast<size_t>(types.VectorSize(sourceType))
                || std::any_of(mask.begin(), mask.end(), [&](int index) {
                    return index < 0 || index >= types.VectorSize(sourceType);
                }))
            {
                throw std::runtime_error("Invalid VM vector shuffle shape");
            }
            out.Op = EVMOp::VShuffle;
            out.Operands[2] = TUntypedImm{reinterpret_cast<int64_t>(mask.data())};
            return true;
        }
        case "index"_op: {
            const int elementType = types.UnderlyingType(vectorType);
            if (function.GetTmpType(instr.Dest.Idx) != elementType
                || OperandType(function, Module, instr.Operands[0]) != vectorType
                || types.GetKind(OperandType(function, Module, instr.Operands[1])) != EKind::I64)
            {
                throw std::runtime_error("Invalid VM vector index types");
            }
            out.Op = EVMOp::VIndex;
            if (types.IsSigned(elementType)) {
                out.Format |= TVMInstr::SignedElement;
            }
            return true;
        }
        case "arg"_op:
        case "ret"_op: {
            if (instr.Operands[0].Type != TOperand::EType::Tmp) {
                throw std::runtime_error("VM vector " + instr.Op.ToString() + " operand must be a temporary");
            }
            if (instr.Op == "arg"_op) {
                // Arguments of VM calls are handled in ins2vm.
                throw std::runtime_error("VM external calls with vectors are not supported");
            }
            if (function.IsCoroutine && instr.Op == "ret"_op) {
                // The future result is a single word.
                throw std::runtime_error("VM coroutines cannot return vectors");
            }
            out.Op = EVMOp::RetVec;
            return true;
        }
        case "lea"_op:
            out.Op = EVMOp::Lea;
            out.Format = 3;
            return true;
        case "load"_op:
        case "lde"_op:
            out.Op = EVMOp::Load;
            return true;
        case "stre"_op:
        case "ste"_op:
            out.Op = EVMOp::Store;
            return true;
        case "mov"_op:
        case "bitcast"_op: {
            const auto& source = instr.Operands[0];
            const int destType = function.GetTmpType(instr.Dest.Idx);
            const int sourceType = OperandType(function, Module, source);
            const bool isZero = source.Type == TOperand::EType::Imm && source.Imm.Value == 0;
            if (instr.Op == "mov"_op && types.IsVector(sourceType) && types.IsVector(destType)
                && destType != sourceType)
            {
                const int sourceElement = types.UnderlyingType(sourceType);
                const int destElement = types.UnderlyingType(destType);
                if (types.VectorSize(sourceType) != types.VectorSize(destType)
                    || types.IsFloat(sourceElement) != types.IsFloat(destElement))
                {
                    throw std::runtime_error("Invalid VM vector conversion types");
                }
                out.Op = types.IsFloat(sourceElement) ? EVMOp::VFCast : EVMOp::VICast;
                if (types.IsSigned(sourceElement)) {
                    out.Format |= TVMInstr::SignedElement;
                }
                if (types.IsSigned(destElement)) {
                    out.Format |= TVMInstr::SignedResult;
                }
                out.Operands[2] = TUntypedImm{types.SizeInBytes(destElement)};
                return true;
            }
            const bool isBitcast = instr.Op == "bitcast"_op;
            const bool compatible = isBitcast
                ? types.SizeInBytes(destType) == types.SizeInBytes(sourceType)
                : destType == sourceType;
            // A scalar immediate reinterpreted as a vector is just its bits.
            if ((!isZero && !isBitcast && source.Type != TOperand::EType::Tmp) || (!isZero && !compatible)) {
                throw std::runtime_error("Unsupported VM vector copy or cast");
            }
            const auto destSize = static_cast<unsigned>(types.SizeInBytes(destType));
            if (isBitcast && !types.IsVector(destType) && destSize < 8) {
                // Read as one lane: that writes the whole register, extended by
                // the result type, where a plain copy would leave its top stale.
                out.Op = EVMOp::VIndex;
                out.Format = TVMInstr::MakeFormat(std::countr_zero(destSize));
                if (types.IsSigned(destType)) {
                    out.Format |= TVMInstr::SignedElement;
                }
                out.Operands[2] = TUntypedImm{0};
                return true;
            }
            out.Op = EVMOp::Mov;
            return true;
        }
        case "+"_op:
        case "-"_op:
        case "*"_op:
        case "&"_op:
        case "|"_op:
        case "^"_op:
        case "<<"_op:
        case ">>"_op:
        case "&&"_op:
        case "||"_op:
        case "<"_op:
        case ">"_op:
        case "<="_op:
        case ">="_op:
        case "=="_op:
        case "!="_op: {
            const int elementType = types.UnderlyingType(vectorType);
            if (types.GetKind(elementType) == EKind::I1
                && (instr.Op == "+"_op || instr.Op == "-"_op || instr.Op == "*"_op))
            {
                throw std::runtime_error("VM vector arithmetic requires numeric lanes");
            }
            const bool comparison = instr.Op == "<"_op || instr.Op == ">"_op
                || instr.Op == "<="_op || instr.Op == ">="_op || instr.Op == "=="_op || instr.Op == "!="_op;
            const int resultType = function.GetTmpType(instr.Dest.Idx);
            const bool compatible = comparison
                ? types.IsVector(resultType) && types.VectorSize(resultType) == types.VectorSize(vectorType)
                    && types.GetKind(types.UnderlyingType(resultType)) == EKind::I1
                : resultType == vectorType;
            if (!compatible) {
                throw std::runtime_error("Invalid VM vector result type");
            }
            for (size_t i = 0; i < 2; ++i) {
                const int operandType = OperandType(function, Module, instr.Operands[i]);
                if (operandType == elementType) {
                    out.Format |= i == 0 ? TVMInstr::BroadcastLeft : TVMInstr::BroadcastRight;
                } else if (operandType != vectorType) {
                    throw std::runtime_error("VM vector arithmetic requires matching element types");
                }
            }
            const bool floating = types.IsFloat(elementType);
            const bool signedElement = types.IsSigned(elementType);
            switch (instr.Op) {
                case "+"_op: out.Op = floating ? EVMOp::VFAdd : EVMOp::VIAdd; break;
                case "-"_op: out.Op = floating ? EVMOp::VFSub : EVMOp::VISub; break;
                case "*"_op: out.Op = floating ? EVMOp::VFMul : EVMOp::VIMul; break;
                case "&"_op:
                case "&&"_op: out.Op = EVMOp::VIAnd; break;
                case "|"_op:
                case "||"_op: out.Op = EVMOp::VIOr; break;
                case "^"_op: out.Op = EVMOp::VIXor; break;
                case "<<"_op: out.Op = EVMOp::VIShl; break;
                case ">>"_op: out.Op = signedElement ? EVMOp::VIShrS : EVMOp::VIShrU; break;
                case "<"_op: out.Op = floating ? EVMOp::VFCmpLT : (signedElement ? EVMOp::VICmpLTS : EVMOp::VICmpLTU); break;
                case ">"_op: out.Op = floating ? EVMOp::VFCmpGT : (signedElement ? EVMOp::VICmpGTS : EVMOp::VICmpGTU); break;
                case "<="_op: out.Op = floating ? EVMOp::VFCmpLE : (signedElement ? EVMOp::VICmpLES : EVMOp::VICmpLEU); break;
                case ">="_op: out.Op = floating ? EVMOp::VFCmpGE : (signedElement ? EVMOp::VICmpGES : EVMOp::VICmpGEU); break;
                case "=="_op: out.Op = floating ? EVMOp::VFCmpEQ : EVMOp::VICmpEQ; break;
                case "!="_op: out.Op = floating ? EVMOp::VFCmpNE : EVMOp::VICmpNE; break;
            }
            return true;
        }
        case "!"_op:
        case "~"_op:
        case "i2b"_op:
        case "f2b"_op:
        case "i2f"_op:
        case "f2i"_op: {
            const int sourceElement = types.UnderlyingType(vectorType);
            const int destType = function.GetTmpType(instr.Dest.Idx);
            if (!types.IsVector(destType) || types.VectorSize(destType) != types.VectorSize(vectorType)) {
                throw std::runtime_error("Invalid VM vector unary result type");
            }
            switch (instr.Op) {
                case "!"_op: out.Op = types.IsFloat(sourceElement) ? EVMOp::VFNot : EVMOp::VINot; break;
                case "~"_op: out.Op = EVMOp::VIBitNot; break;
                case "i2b"_op: out.Op = EVMOp::VI2B; break;
                case "f2b"_op: out.Op = EVMOp::VF2B; break;
                case "i2f"_op: out.Op = EVMOp::VI2F; break;
                case "f2i"_op: out.Op = EVMOp::VF2I; break;
            }
            const int destElement = types.UnderlyingType(destType);
            if (instr.Op == "i2f"_op || instr.Op == "f2i"_op) {
                if (types.IsSigned(sourceElement)) {
                    out.Format |= TVMInstr::SignedElement;
                }
                if (types.IsSigned(destElement)) {
                    out.Format |= TVMInstr::SignedResult;
                }
                out.Operands[2] = TUntypedImm{types.SizeInBytes(destElement)};
            }
            return true;
        }
        default:
            throw std::runtime_error("Unsupported VM vector instruction: " + instr.Op.ToString());
    }
}

NFFI::IFunction* TVMCompiler::GetOrCreateExternalThunk(int externIdx) {
    if (auto it = ExternalThunkCache.find(externIdx); it != ExternalThunkCache.end()) {
        return it->second;
    }

    const TExternalFunction& ext = Module.ExternalFunctions[externIdx];
    std::unique_ptr<NFFI::IFunction> thunk;
    if (ext.Packed) {
        thunk = std::make_unique<TPackedFunction>(ext.Packed);
    } else {
        void* symbol = dlsym(RTLD_DEFAULT, ext.MangledName.c_str());
        if (!symbol) {
            return nullptr;
        }
        NFFI::EStructKind retStruct = NFFI::EStructKind::None;
        EKind retKind = ClassifyKind(ext.ReturnTypeId, Module.Types, retStruct);
        size_t retSize = static_cast<size_t>(Module.Types.SizeInBytes(ext.ReturnTypeId));
        std::vector<EKind> argKinds;
        std::vector<NFFI::EStructKind> argStructs;
        std::vector<size_t> argSizes;
        argKinds.reserve(ext.ArgTypes.size());
        argStructs.reserve(ext.ArgTypes.size());
        argSizes.reserve(ext.ArgTypes.size());
        for (int argType : ext.ArgTypes) {
            NFFI::EStructKind argStruct = NFFI::EStructKind::None;
            argKinds.push_back(ClassifyKind(argType, Module.Types, argStruct));
            argStructs.push_back(argStruct);
            argSizes.push_back(static_cast<size_t>(Module.Types.SizeInBytes(argType)));
        }
        thunk.reset(NFFI::BuildFFI(symbol, retKind, retStruct, retSize, argKinds, argStructs, argSizes));
        if (!thunk) {
            return nullptr;
        }
    }

    NFFI::IFunction* raw = thunk.get();
    ExternalThunks.push_back(std::move(thunk));
    ExternalThunkCache[externIdx] = raw;
    return raw;
}

TExecFunc& TVMCompiler::Compile(TFunction& function, bool printByteCode) {
    auto it = CodeCache.find(function.SymId);
    if (it != CodeCache.end() && it->second.UniqueId == function.UniqueId) {
        return it->second;
    }

    CodeCache[function.SymId] = TExecFunc {
        .UniqueId = function.UniqueId
    };

    auto& execFunc = CodeCache[function.SymId];
    NPasses::BeforeCompile(function, Module);
    CompileUltraLow(function, execFunc);
    if (printByteCode) {
        std::cerr << "Compiled function " << function.Name << " (symId=" << function.SymId << ", uniqueId=" << function.UniqueId << "):\n";
        std::cerr << "Start address: " << (uint64_t)execFunc.VMCode.data() << ", insrt size: " << sizeof(TVMInstr) << " bytes\n";
        char* p = reinterpret_cast<char*>(execFunc.VMCode.data());
        for (size_t i = 0; i < execFunc.VMCode.size(); ++i) {
            std::cerr << std::setw(4) << (uint64_t)(p + i * sizeof(TVMInstr)) << ": "<< execFunc.VMCode[i] << "\n";
        }
    }
    return execFunc;
}

std::expected<void, TError> TVMCompiler::Prepare(const std::vector<TFunction*>& roots) {
    std::vector<TFunction*> pending = roots;
    for (int id : {Module.ModuleConstructorFunctionId, Module.ModuleDestructorFunctionId}) {
        if (id != -1) {
            pending.push_back(&Module.Functions[id]);
        }
    }
    // Marked prepared only if the whole closure compiles.
    std::unordered_set<TFunction*> visited;
    std::vector<TFunction*> added;
    TFunction* current = nullptr;
    try {
        while (!pending.empty()) {
            current = pending.back();
            pending.pop_back();
            if ((current->Exec && Prepared.contains(current->Exec)) || !visited.insert(current).second) {
                continue;
            }
            const bool hadExec = current->Exec != nullptr;
            current->Exec = &Compile(*current);
            if (!hadExec) {
                added.push_back(current);
            }
            // Await is compiled to Call too; an indirect Call reaches only fnptr targets.
            for (const auto& instr : current->Exec->VMCode) {
                if (instr.Op == EVMOp::Call && instr.Operands[1].Type == TVMOperand::EType::Imm) {
                    pending.push_back(&Module.Functions[instr.Operands[1].Imm.Value]);
                }
            }
            for (const auto& block : current->Blocks) {
                for (const auto& instr : block.Instrs) {
                    if (instr.Op == "fnptr"_op) {
                        pending.push_back(&Module.Functions[Module.SymIdToFuncIdx.at(instr.Operands[0].Imm.Value)]);
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        // Roll back, including the half-built cache entry of the failed Compile.
        if (!current->Exec) {
            CodeCache.erase(current->SymId);
        }
        for (auto* function : added) {
            CodeCache.erase(function->SymId);
            function->Exec = nullptr;
        }
        return std::unexpected(TError("cannot prepare `" + std::string(current->Name) + "': " + e.what()));
    }
    for (auto* function : visited) {
        Prepared.insert(function->Exec);
    }
    return {};
}

void TVMCompiler::CompileUltraLow(const TFunction& function, TExecFunc& funcOut)
{
    int lowStringTypeId = Module.Types.Ptr(Module.Types.I(EKind::I8));
    std::unordered_map<int64_t, int64_t> labelToPC;
    std::unordered_map<int64_t, int64_t> labelToLastPC;

    funcOut.Params = LayoutParams(Module.Types, function);
    const auto& params = funcOut.Params;
    funcOut.RegisterFileAlignment = std::max(funcOut.RegisterFileAlignment, params.Alignment);

    // Parameter registers get tmp ids past every IR tmp and the await scratch tmp.
    const int paramTmpBase = function.NextTmpIdx + 1;
    for (size_t i = 0; i < params.Offsets.size(); ++i) {
        funcOut.TmpByteOffsets[paramTmpBase + i] = params.Offsets[i];
    }

    // A parameter stays in its register unless the function takes its address, is a struct
    // or has debug info (the debugger reads locals from the frame); those are copied at entry.
    std::unordered_map<int, size_t> paramOfLocal;
    std::vector<char> paramInFrame(params.Offsets.size());
    std::vector<char> paramStored(params.Offsets.size());
    std::unordered_set<int> addressTaken; // locals used other than by load and stre
    for (size_t i = 0; i < params.Offsets.size(); ++i) {
        paramOfLocal[function.ArgLocals[i].Idx] = i;
        paramInFrame[i] = params.Kinds[i] == EArgKind::Struct || !function.LocalDebugInfo.empty();
    }
    for (const auto& block : function.Blocks) {
        for (const auto& instr : block.Instrs) {
            for (int i = 0; i < instr.OperandCount; ++i) {
                if (instr.Operands[i].Type != TOperand::EType::Local) {
                    continue;
                }
                if (instr.Op != "load"_op && !(instr.Op == "stre"_op && i == 0)) {
                    addressTaken.insert(instr.Operands[i].Local.Idx);
                }
                auto it = paramOfLocal.find(instr.Operands[i].Local.Idx);
                if (it == paramOfLocal.end()) {
                    continue;
                }
                if (instr.Op == "stre"_op && i == 0) {
                    paramStored[it->second] = true;
                } else if (instr.Op != "load"_op) {
                    paramInFrame[it->second] = true;
                }
            }
        }
    }
    // The tmp of a load of a parameter that is never stored is the parameter register itself.
    auto aliasedParamLoad = [&](const TInstr& instr) -> bool {
        if (instr.Op != "load"_op || instr.Operands[0].Type != TOperand::EType::Local) {
            return false;
        }
        auto it = paramOfLocal.find(instr.Operands[0].Local.Idx);
        return it != paramOfLocal.end() && !paramInFrame[it->second] && !paramStored[it->second];
    };
    // A register holds a narrow integer sign- or zero-extended to 64 bits, as LLVM extends it.
    // These results can leave that form, and a shift masks its count by the width, so their op
    // gets this narrow Format and becomes NarrowOp of itself.
    auto narrowOpFormat = [&](const TInstr& instr) -> std::optional<uint8_t> {
        if (instr.Dest.Idx < 0) {
            return std::nullopt;
        }
        const int destType = function.GetTmpType(instr.Dest.Idx);
        const auto format = NarrowFormat(Module.Types, destType);
        if (!format) {
            return std::nullopt;
        }
        const auto& source = instr.Operands[0];
        switch (instr.Op) {
            case "/"_op:
                // An unsigned quotient is no larger than its dividend.
                return Module.Types.IsUnsigned(destType) ? std::nullopt : format;
            case "+"_op:
            case "-"_op:
            case "*"_op:
            case "neg"_op:
            case "~"_op:
            case "<<"_op:
            case ">>"_op:
            case "f2i"_op:
                return format;
            case "bitcast"_op:
                // A vector source is read as one lane, which extends it already.
                if (Module.Types.IsVector(OperandType(function, Module, source))) {
                    return std::nullopt;
                }
                return format;
            case "mov"_op: {
                // An immediate is extended at compile time; a bool becomes 0 or all ones of the type.
                const int sourceType = OperandType(function, Module, source);
                if (source.Type == TOperand::EType::Imm || sourceType == destType || sourceType < 0) {
                    return std::nullopt;
                }
                const auto sourceKind = Module.Types.GetKind(sourceType);
                // A narrower value keeps its form unless a signed one becomes unsigned.
                const size_t sourceBytes = NarrowIntegerBytes(sourceKind);
                const bool widens = sourceBytes != 0 && sourceBytes < NarrowIntegerBytes(Module.Types.GetKind(destType))
                    && (!IsSignedNarrowInteger(sourceKind) || IsSignedNarrowInteger(Module.Types.GetKind(destType)));
                if (sourceKind == EKind::I1 || widens) {
                    return std::nullopt;
                }
                return format;
            }
            case "load"_op:
                // Through its address a local gets only the bytes of its width.
                if (source.Type == TOperand::EType::Local && !addressTaken.contains(source.Local.Idx)) {
                    return std::nullopt;
                }
                return format;
            case "call"_op:
                // A native result has no defined bits above its width.
                if (source.Type == TOperand::EType::Imm && Module.SymIdToExtFuncIdx.contains(source.Imm.Value)) {
                    return format;
                }
                return std::nullopt;
            default:
                return std::nullopt;
        }
    };

    auto& code = funcOut.VMCode;
    code.resize(std::count(paramInFrame.begin(), paramInFrame.end(), true));
    std::unordered_set<int> usedTmps;
    for (const auto& block : function.Blocks) {
        labelToPC[block.Label.Idx] = code.size();
        for (const auto& instr : block.Instrs) {
            if (instr.Op == "prefetch"_op) {
                continue;
            }
            if (aliasedParamLoad(instr)) {
                funcOut.TmpByteOffsets[instr.Dest.Idx] = params.Offsets[paramOfLocal.at(instr.Operands[0].Local.Idx)];
                continue;
            }
            if (instr.Dest.Idx >= 0) {
                usedTmps.insert(instr.Dest.Idx);
            }
            for (int i = 0; i < instr.OperandCount; ++i) {
                if (instr.Operands[i].Type == TOperand::EType::Tmp && instr.Operands[i].Tmp.Idx >= 0) {
                    usedTmps.insert(instr.Operands[i].Tmp.Idx);
                }
            }
            code.emplace_back(); // placeholder
            if (instr.Op == "await"_op && instr.Operands[0].Type == TOperand::EType::Imm) {
                code.emplace_back();
            }
        }
        labelToLastPC[block.Label.Idx] = code.size() - 1;
    }

    // Compute byte offset for each local variable and address-backed temporary.
    // VM pointers must refer to memory owned by the current call frame; allocating
    // per instruction would make struct-heavy loops grow runtime-owned buffers.
    std::vector<int> tmpFrameOffsets(function.TmpTypes.size(), -1);
    {
        int offset = 0;
        for (int typeId : function.LocalTypes) {
            offset = AlignUp(offset, 8);
            funcOut.LocalByteOffsets.push_back(offset);
            offset += Module.Types.SizeInBytes(typeId);
        }

        for (int tmpIdx = 0; tmpIdx < (int)function.TmpTypes.size(); ++tmpIdx) {
            const int typeId = function.TmpTypes[tmpIdx];
            if (usedTmps.contains(tmpIdx) && typeId >= 0 && Module.Types.GetKind(typeId) == EKind::Struct) {
                offset = AlignUp(offset, 8);
                tmpFrameOffsets[tmpIdx] = offset;
                offset += Module.Types.SizeInBytes(typeId);
            }
        }

        for (const auto& block : function.Blocks) {
            for (const auto& instr : block.Instrs) {
                if (instr.Op != "salloc"_op || instr.Dest.Idx < 0 || instr.OperandCount != 1) {
                    continue;
                }
                offset = AlignUp(offset, 8);
                if (instr.Dest.Idx >= (int)tmpFrameOffsets.size()) {
                    tmpFrameOffsets.resize(instr.Dest.Idx + 1, -1);
                }
                tmpFrameOffsets[instr.Dest.Idx] = offset;
                offset += static_cast<int>(instr.Operands[0].Imm.Value);
            }
        }

        funcOut.NumLocals = AlignUp(offset, 8); // frame size in bytes
    }

    auto require = [&](const TInstr& ins, int requireDest, size_t requireOperands) {
        // requireDest = -1/0/1 = no, optional, required
        if (requireDest == 1) {
            if (ins.Dest.Idx < 0) {
                throw std::runtime_error("Instruction " + ins.Op.ToString() + " needs a destination tmp");
            }
        } else if (requireDest == 0) {
            // optional
        } else {
            // no dest
            if (ins.Dest.Idx >= 0) {
                throw std::runtime_error("Instruction " + ins.Op.ToString() + " must not have a destination tmp");
            }
        }
        if (ins.OperandCount != requireOperands) {
            throw std::runtime_error("Instruction " + ins.Op.ToString() + " needs " + std::to_string(requireOperands) + " operands");
        }
    };

    auto typeId = [&](const TTmp& t) -> int {
        if (t.Idx < 0 || t.Idx >= function.TmpTypes.size()) return -1;
        return function.TmpTypes[t.Idx];
    };

    auto typeIdOp = [&](const TOperand& s) -> int {
        return OperandType(function, Module, s);
    };

    auto cmpType = [&](const TInstr& ins) -> int {
        auto leftType = typeIdOp(ins.Operands[0]);
        auto rightType = typeIdOp(ins.Operands[1]);
        // -1 - signed
        //  0 - float
        //  1 - unsigned
        if (Module.Types.IsFloat(leftType) || Module.Types.IsFloat(rightType)) {
            return 0;
        }
        return Module.Types.IsUnsigned(leftType) ? 1 : -1;
    };

    auto cmp128 = [&](const TInstr& ins) -> bool {
        return Is128BitInteger(Module.Types, typeIdOp(ins.Operands[0]))
            || Is128BitInteger(Module.Types, typeIdOp(ins.Operands[1]));
    };

    auto isSignedInteger = [&](int typeId) -> bool {
        // The IR type table has unsigned kinds reserved, but source integer
        // lowering currently produces signed integer kinds only.
        return Module.Types.GetKind(typeId) != EKind::U8
            && Module.Types.GetKind(typeId) != EKind::U16
            && Module.Types.GetKind(typeId) != EKind::U32
            && Module.Types.GetKind(typeId) != EKind::U64
            && Module.Types.GetKind(typeId) != EKind::U128;
    };

    auto is128 = [&](int typeId) -> bool {
        return Is128BitInteger(Module.Types, typeId);
    };

    auto isF32 = [&](int typeId) -> bool {
        return typeId >= 0 && Module.Types.GetKind(typeId) == EKind::F32;
    };

    auto cmpF32 = [&](const TInstr& ins) -> bool {
        return isF32(typeIdOp(ins.Operands[0])) || isF32(typeIdOp(ins.Operands[1]));
    };

    std::unordered_map<int64_t, TParamLayout> calleeParams;
    auto paramsOf = [&](int64_t calleeIdx) -> const TParamLayout& {
        auto it = calleeParams.find(calleeIdx);
        if (it == calleeParams.end()) {
            it = calleeParams.emplace(calleeIdx, LayoutParams(Module.Types, Module.Functions[calleeIdx])).first;
        }
        return it->second;
    };
    // An indirect call writes its arguments by the signature of the fnptr type.
    auto signatureParams = [&](const TInstr& call) {
        const int fnPtrType = OperandType(function, Module, call.Operands[0]);
        return LayoutParams(Module.Types, Module.Types.GetFuncSig(Module.Types.UnderlyingType(fnPtrType)).Params);
    };
    // Arguments of VM calls are written to the callee's parameter registers, which
    // start at the end of this function's registers; AllocateRegisters knows where.
    std::vector<std::pair<size_t, int>> outgoingArgs; // VM index, offset in the callee's window
    int maxOutgoingBytes = -1; // -1: no VM calls
    size_t pendingArgs = 0;

    // Offset and type of the VM callee's parameter that the arg at `index` feeds; none for an extern callee.
    auto outgoingParam = [&](const TBlock& block, size_t index, size_t position) -> std::optional<std::pair<int, int>> {
        for (size_t i = index + 1; i < block.Instrs.size(); ++i) {
            const auto& next = block.Instrs[i];
            if (next.Op == "arg"_op) {
                continue;
            }
            // Lowering emits the args right before their call; anything else would misattribute them.
            assert((next.Op == "call"_op || next.Op == "await"_op) && "arg must be followed by args and a call");
            if (next.Op == "call"_op && next.Operands[0].Type == TOperand::EType::Tmp) {
                const auto layout = signatureParams(next);
                if (position >= layout.Offsets.size()) {
                    throw std::runtime_error("too many arguments for an indirect call");
                }
                return std::pair{layout.Offsets[position], layout.TypeIds[position]};
            }
            if (next.Operands[0].Type != TOperand::EType::Imm) {
                return std::nullopt;
            }
            auto callee = Module.SymIdToFuncIdx.find(next.Operands[0].Imm.Value);
            if (callee == Module.SymIdToFuncIdx.end()) {
                return std::nullopt;
            }
            const auto& layout = paramsOf(callee->second);
            if (position >= layout.Offsets.size()) {
                throw std::runtime_error("too many arguments for `" + std::string(Module.Functions[callee->second].Name) + "'");
            }
            return std::pair{layout.Offsets[position], layout.TypeIds[position]};
        }
        throw std::runtime_error("arg without a call");
    };

    auto ins2vm = [&](const TBlock& block, size_t index, TVMInstr*& ptr) {
        const TInstr& ins = block.Instrs[index];
        if (ins.Op == "prefetch"_op || aliasedParamLoad(ins)) {
            return;
        }
        std::optional<std::pair<int, int>> outgoing;
        if (ins.Op == "arg"_op) {
            outgoing = outgoingParam(block, index, pendingArgs++);
        }
        auto& out = *ptr++;
        int offset = 0;
        if (ins.Dest.Idx >= 0) {
            out.Operands[0] = ins.Dest;
            offset = 1;
        }
        // Select stores its first argument in Mask; the two values use regular operands.
        const size_t first = ins.Op == "select"_op
            ? 1
            : 0;
        for (size_t i = first; i < ins.OperandCount && i - first + offset < out.Operands.size(); ++i) {
            auto& operand = out.Operands[i - first + offset];
            switch (ins.Operands[i].Type) {
                case TOperand::EType::Tmp:
                    operand = ins.Operands[i].Tmp;
                    break;
                case TOperand::EType::Slot:
                    operand = ins.Operands[i].Slot;
                    break;
                case TOperand::EType::Local: {
                    // Translate var index -> byte offset in frame
                    int varIdx = ins.Operands[i].Local.Idx;
                    if (varIdx < 0 || varIdx >= (int)function.LocalTypes.size()) {
                        throw std::runtime_error("Local variable index out of bounds");
                    }
                    int byteOffset = funcOut.LocalByteOffsets[varIdx];
                    operand = TLocal{byteOffset};
                    break;
                }
                case TOperand::EType::Imm:
                    operand = ins.Operands[i].Imm;
                    if (ins.Operands[i].Imm.TypeId >= 0) {
                        operand.Imm.Value = ExtendToWord(
                            Module.Types.GetKind(ins.Operands[i].Imm.TypeId), ins.Operands[i].Imm.Value);
                    }
                    // A string literal immediate is its id; every instruction reads its address.
                    if (ins.Operands[i].Imm.TypeId == lowStringTypeId) {
                        const auto id = ins.Operands[i].Imm.Value;
                        if (id < 0 || id >= static_cast<int64_t>(Module.StringLiterals.size())) {
                            throw std::runtime_error("Invalid string literal id");
                        }
                        operand = TImm{
                            reinterpret_cast<int64_t>(Module.StringLiterals[id].c_str()),
                            lowStringTypeId};
                    }
                    break;
                case TOperand::EType::Label:
                    TVMInstr* pc = &code[labelToPC.at(ins.Operands[i].Label.Idx)];
                    operand = TImm{reinterpret_cast<int64_t>(pc)};
                    break;
            };
        }

        if (outgoing) {
            out.Op = EVMOp::Mov;
            out.Operands[1] = out.Operands[0];
            out.Operands[0] = TTmp{-1}; // set after the registers are allocated
            out.Format = ParamFormat(Module.Types, outgoing->second);
            outgoingArgs.emplace_back(&out - code.data(), outgoing->first);
            return;
        }
        if ((ins.Op == "load"_op || ins.Op == "stre"_op) && ins.Operands[0].Type == TOperand::EType::Local) {
            auto param = paramOfLocal.find(ins.Operands[0].Local.Idx);
            if (param != paramOfLocal.end() && !paramInFrame[param->second]) {
                const TTmp reg{paramTmpBase + static_cast<int>(param->second)};
                out.Op = EVMOp::Mov;
                out.Operands[ins.Op == "load"_op ? 1 : 0] = reg;
                out.Format = ParamFormat(Module.Types, params.TypeIds[param->second]);
                return;
            }
        }

        if (CompileVectorInstruction(function, ins, out)) {
            return;
        }

        // TODO: check operand types
        switch (ins.Op) {
            case "salloc"_op: {
                require(ins, 1, 1);
                out.Op = EVMOp::SAlloc;
                const int tmpIdx = ins.Dest.Idx;
                if (tmpIdx < 0 || tmpIdx >= (int)tmpFrameOffsets.size()
                    || tmpFrameOffsets[tmpIdx] < 0)
                {
                    throw std::runtime_error("salloc temporary has no frame storage");
                }
                out.Operands[1] = TUntypedImm{tmpFrameOffsets[tmpIdx]};
                out.Operands[2] = TUntypedImm{ins.Operands[0].Imm.Value};
                break;
            }
            case "ste"_op: {
                require(ins, 0, 2);
                int storeTypeId = typeIdOp(ins.Operands[1]);
                const int ptrTypeId = typeIdOp(ins.Operands[0]);
                if (Module.Types.IsPointer(ptrTypeId)) {
                    storeTypeId = Module.Types.UnderlyingType(ptrTypeId);
                }
                out.Op = is128(storeTypeId) ? EVMOp::Ste128 : EVMOp::Ste;
                out.Operands[2] = TUntypedImm{Module.Types.SizeInBytes(storeTypeId)};
                break;
            }
            case "lde"_op: {
                require(ins, 1, 1);
                const int destType = typeId(ins.Dest);
                // A bool is 0 or 1 in a register, so only the integer kinds sign-extend.
                const bool narrowSigned = IsSignedNarrowInteger(Module.Types.GetKind(destType));
                out.Op = is128(destType)
                    ? EVMOp::Lde128
                    : (narrowSigned ? EVMOp::LdeS : EVMOp::Lde);
                out.Operands[2] = TUntypedImm{Module.Types.SizeInBytes(typeId(ins.Dest))};
                break;
            }
            case "lea"_op: {
                require(ins, 1, 1);
                out.Op = EVMOp::Lea;
                break;
            }
            case '+'_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    out.Op = isF32(t) ? EVMOp::FAdd32 : EVMOp::FAdd;
                } else {
                    out.Op = is128(t) ? EVMOp::IAdd128 : EVMOp::IAdd;
                }
                break;
            }
            case '-'_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    out.Op = isF32(t) ? EVMOp::FSub32 : EVMOp::FSub;
                } else {
                    out.Op = is128(t) ? EVMOp::ISub128 : EVMOp::ISub;
                }
                break;
            }
            case '*'_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    out.Op = isF32(t) ? EVMOp::FMul32 : EVMOp::FMul;
                } else if (is128(t)) {
                    out.Op = EVMOp::IMul128;
                } else {
                    out.Op = EVMOp::IMulS;
                }
                break;
            }
            case '/'_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    out.Op = isF32(t) ? EVMOp::FDiv32 : EVMOp::FDiv;
                } else if (is128(t)) {
                    out.Op = isSignedInteger(t) ? EVMOp::IDivS128 : EVMOp::IDivU128;
                } else {
                    out.Op = isSignedInteger(t) ? EVMOp::IDivS : EVMOp::IDivU;
                }
                break;
            }
            case '%'_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    throw std::runtime_error("Remainder '%' is not defined for float types");
                }
                if (is128(t)) {
                    out.Op = isSignedInteger(t) ? EVMOp::IRemS128 : EVMOp::IRemU128;
                } else {
                    out.Op = isSignedInteger(t) ? EVMOp::IRemS : EVMOp::IRemU;
                }
                break;
            }
            case '&'_op: {
                require(ins, 1, 2);
                if (Module.Types.IsFloat(typeId(out.Operands[0].Tmp))) {
                    throw std::runtime_error("Bitwise '&' is not defined for float types");
                }
                out.Op = is128(typeId(out.Operands[0].Tmp)) ? EVMOp::IAnd128 : EVMOp::IAnd;
                break;
            }
            case '|'_op: {
                require(ins, 1, 2);
                if (Module.Types.IsFloat(typeId(out.Operands[0].Tmp))) {
                    throw std::runtime_error("Bitwise '|' is not defined for float types");
                }
                out.Op = is128(typeId(out.Operands[0].Tmp)) ? EVMOp::IOr128 : EVMOp::IOr;
                break;
            }
            case '^'_op: {
                require(ins, 1, 2);
                if (Module.Types.IsFloat(typeId(out.Operands[0].Tmp))) {
                    throw std::runtime_error("Bitwise '^' is not defined for float types");
                }
                out.Op = is128(typeId(out.Operands[0].Tmp)) ? EVMOp::IXor128 : EVMOp::IXor;
                break;
            }
            case "<<"_op: {
                require(ins, 1, 2);
                if (Module.Types.IsFloat(typeId(out.Operands[0].Tmp))) {
                    throw std::runtime_error("Bitwise '<<' is not defined for float types");
                }
                out.Op = is128(typeId(out.Operands[0].Tmp)) ? EVMOp::IShl128 : EVMOp::IShl;
                break;
            }
            case ">>"_op: {
                require(ins, 1, 2);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    throw std::runtime_error("Bitwise '>>' is not defined for float types");
                }
                if (is128(t)) {
                    out.Op = isSignedInteger(t) ? EVMOp::IShrS128 : EVMOp::IShrU128;
                } else {
                    out.Op = isSignedInteger(t) ? EVMOp::IShrS : EVMOp::IShrU;
                }
                break;
            }
            case '<'_op: {
                require(ins, 1, 2);
                auto cType = cmpType(ins);
                if (cType == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpLT32 : EVMOp::FCmpLT;
                } else if (cType == 1) {
                    out.Op = cmp128(ins) ? EVMOp::ICmpLTU128 : EVMOp::ICmpLTU;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpLTS128 : EVMOp::ICmpLTS;
                }
                break;
            }
            case '>'_op: {
                require(ins, 1, 2);
                auto cType = cmpType(ins);
                if (cType == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpGT32 : EVMOp::FCmpGT;
                } else if (cType == 1) {
                    out.Op = cmp128(ins) ? EVMOp::ICmpGTU128 : EVMOp::ICmpGTU;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpGTS128 : EVMOp::ICmpGTS;
                }
                break;
            }
            case "<="_op: {
                require(ins, 1, 2);
                auto cType = cmpType(ins);
                if (cType == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpLE32 : EVMOp::FCmpLE;
                } else if (cType == 1) {
                    out.Op = cmp128(ins) ? EVMOp::ICmpLEU128 : EVMOp::ICmpLEU;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpLES128 : EVMOp::ICmpLES;
                }
                break;
            }
            case ">="_op: {
                require(ins, 1, 2);
                auto cType = cmpType(ins);
                if (cType == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpGE32 : EVMOp::FCmpGE;
                } else if (cType == 1) {
                    out.Op = cmp128(ins) ? EVMOp::ICmpGEU128 : EVMOp::ICmpGEU;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpGES128 : EVMOp::ICmpGES;
                }
                break;
            }
            case "=="_op: {
                require(ins, 1, 2);
                if (cmpType(ins) == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpEQ32 : EVMOp::FCmpEQ;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpEQ128 : EVMOp::ICmpEQ;
                }
                break;
            }
            case "!="_op: {
                require(ins, 1, 2);
                if (cmpType(ins) == 0) {
                    out.Op = cmpF32(ins) ? EVMOp::FCmpNE32 : EVMOp::FCmpNE;
                } else {
                    out.Op = cmp128(ins) ? EVMOp::ICmpNE128 : EVMOp::ICmpNE;
                }
                break;
            }
            case "neg"_op: {
                require(ins, 1, 1);
                auto t = typeId(out.Operands[0].Tmp);
                if (Module.Types.IsFloat(t)) {
                    out.Op = isF32(t) ? EVMOp::FNeg32 : EVMOp::FNeg;
                } else {
                    out.Op = is128(t) ? EVMOp::INeg128 : EVMOp::INeg;
                }
                break;
            }
            case "!"_op: {
                require(ins, 1, 1);
                if (Module.Types.IsFloat(typeIdOp(ins.Operands[0]))) {
                    out.Op = isF32(typeIdOp(ins.Operands[0])) ? EVMOp::FCmpEQ32 : EVMOp::FCmpEQ;
                    out.Operands[2] = TUntypedImm{0};
                } else {
                    out.Op = is128(typeIdOp(ins.Operands[0])) ? EVMOp::INot128 : EVMOp::INot;
                }
                break;
            }
            case '~'_op: {
                require(ins, 1, 1);
                if (Module.Types.IsFloat(typeId(out.Operands[0].Tmp))) {
                    throw std::runtime_error("Bitwise '~' is not defined for float types");
                }
                out.Op = is128(typeId(out.Operands[0].Tmp)) ? EVMOp::IBitNot128 : EVMOp::IBitNot;
                break;
            }
            case "jmp"_op: {
                require(ins, -1, 1);
                out.Op = EVMOp::Jmp;
                break;
            }
            case "cmp"_op: {
                require(ins, -1, 3);
                out.Op = EVMOp::Cmp;
                break;
            }
            case "mov"_op: {
                require(ins, 1, 1);
                const bool isImm = ins.Operands[0].Type == TOperand::EType::Imm;
                const int dstType = typeId(ins.Dest);
                const int srcType = typeIdOp(ins.Operands[0]);
                if (Module.Types.IsFloat(dstType) && Module.Types.IsFloat(srcType) && isF32(dstType) != isF32(srcType)) {
                    out.Op = isF32(srcType) ? EVMOp::FExt32 : EVMOp::FTrunc64;
                } else if (is128(dstType)) {
                    // A 128-bit literal carries its low half only, so an immediate
                    // widens exactly like a 64-bit register of its type does.
                    const bool signExtend = srcType < 0 || isSignedInteger(srcType);
                    if (is128(srcType) && !isImm) {
                        out.Op = EVMOp::Mov;
                        out.Format = TVMInstr::MakeFormat(4);
                    } else if (Module.Types.GetKind(srcType) == EKind::I1) {
                        // A bool widens to all ones, as on LLVM.
                        if (isImm) {
                            out.Op = EVMOp::CmovS128;
                            out.Operands[1] = TImm{ins.Operands[0].Imm.Value ? -1 : 0};
                        } else {
                            out.Op = EVMOp::B2I128;
                        }
                    } else if (isImm) {
                        out.Op = signExtend ? EVMOp::CmovS128 : EVMOp::CmovU128;
                    } else {
                        out.Op = signExtend ? EVMOp::SExt128 : EVMOp::ZExt128;
                    }
                } else if (is128(srcType) && !isImm) {
                    out.Op = EVMOp::Trunc128;
                } else if (Module.Types.GetKind(srcType) == EKind::I1 && Module.Types.IsInteger(dstType)
                    && Module.Types.GetKind(dstType) != EKind::I1)
                {
                    // A bool widens to all ones, as on LLVM: -1, or 0xFF for u8.
                    const int size = Module.Types.SizeInBytes(dstType);
                    const int64_t ones = isSignedInteger(dstType) || size >= 8
                        ? -1
                        : (int64_t{1} << (8 * size)) - 1;
                    if (isImm) {
                        out.Op = EVMOp::Cmov;
                        out.Operands[1] = TImm{ins.Operands[0].Imm.Value ? ones : 0};
                    } else {
                        out.Op = EVMOp::IMulS;
                        out.Operands[2] = TUntypedImm{ones};
                    }
                } else if (isImm) {
                    out.Op = EVMOp::Cmov;
                    if (dstType >= 0) {
                        out.Operands[1].Imm.Value = ExtendToWord(Module.Types.GetKind(dstType), out.Operands[1].Imm.Value);
                    }
                } else {
                    out.Op = EVMOp::Mov;
                }
                break;
            }
            case "i2b"_op: {
                require(ins, 1, 1);
                out.Op = is128(typeIdOp(ins.Operands[0])) ? EVMOp::I2B128 : EVMOp::ICmpNE;
                out.Operands[2] = TUntypedImm{0};
                break;
            }
            case "i2f"_op: {
                require(ins, 1, 1);
                const int srcType = typeIdOp(ins.Operands[0]);
                if (isF32(typeId(ins.Dest))) {
                    if (is128(srcType)) {
                        // TODO: add I2F128 variants that produce f32
                        throw std::runtime_error("VM: 128-bit integer to f32 conversion is not supported");
                    }
                    out.Op = Module.Types.GetKind(srcType) == EKind::I1
                        ? EVMOp::B2F32
                        : (Module.Types.GetKind(srcType) == EKind::U64 ? EVMOp::U2F32 : EVMOp::I2F32);
                } else if (is128(srcType)) {
                    out.Op = isSignedInteger(srcType) ? EVMOp::I2F128S : EVMOp::I2F128U;
                } else {
                    out.Op = Module.Types.GetKind(srcType) == EKind::I1
                        ? EVMOp::B2F
                        : (Module.Types.GetKind(srcType) == EKind::U64 ? EVMOp::U2F : EVMOp::I2F);
                }
                break;
            }
            case "f2b"_op: {
                require(ins, 1, 1);
                out.Op = isF32(typeIdOp(ins.Operands[0])) ? EVMOp::FCmpNE32 : EVMOp::FCmpNE;
                out.Operands[2] = TUntypedImm{0};
                break;
            }
            case "f2i"_op: {
                require(ins, 1, 1);
                const int dstType = typeId(ins.Dest);
                // Narrower unsigned results are exact through the signed 64-bit conversion.
                const bool toU64 = dstType >= 0 && Module.Types.GetKind(dstType) == EKind::U64;
                if (isF32(typeIdOp(ins.Operands[0]))) {
                    if (is128(dstType)) {
                        // TODO: add an F2I128 variant that reads f32
                        throw std::runtime_error("VM: f32 to 128-bit integer conversion is not supported");
                    }
                    out.Op = toU64 ? EVMOp::F2U32 : EVMOp::F2I32;
                } else if (is128(dstType)) {
                    out.Op = isSignedInteger(dstType) ? EVMOp::F2I128 : EVMOp::F2U128;
                } else {
                    out.Op = toU64 ? EVMOp::F2U : EVMOp::F2I;
                }
                break;
            }
            case "bitcast"_op: {
                require(ins, 1, 1);
                if (is128(typeId(ins.Dest)) || is128(typeIdOp(ins.Operands[0]))) {
                    out.Op = EVMOp::Mov;
                    out.Format = TVMInstr::MakeFormat(4);
                } else {
                    out.Op = EVMOp::Bitcast;
                }
                break;
            }
            case "arg"_op: {
                require(ins, -1, 1);
                // Only arguments of extern calls get here.
                if (ins.Operands[0].Type == TOperand::EType::Tmp) {
                    out.Op = is128(typeIdOp(ins.Operands[0])) ? EVMOp::ArgTmp128 : EVMOp::ArgTmp;
                } else if (ins.Operands[0].Type == TOperand::EType::Imm) {
                    out.Op = EVMOp::ArgConst;
                } else {
                    throw std::runtime_error("arg operand must be Imm or Tmp");
                }
                break;
            }
            case "await"_op:
            case "call"_op: {
                require(ins, 0, 1);
                if (ins.Op == "await"_op && ins.Operands[0].Type == TOperand::EType::Tmp) {
                    out.Op = ins.Dest.Idx < 0
                        ? EVMOp::AwaitVoid
                        : EVMOp::Await;
                    break;
                }
                const bool awaitCall = ins.Op == "await"_op;
                const TTmp future{function.NextTmpIdx};
                const int64_t calleeId = ins.Operands[0].Imm.Value;

                if (ins.Dest.Idx < 0) {
                    out.Operands[0] = TTmp{-1}; // no dest
                }

                if (ins.Operands[0].Type == TOperand::EType::Tmp) {
                    const auto layout = signatureParams(ins);
                    if (pendingArgs != layout.Offsets.size()) {
                        throw std::runtime_error("an indirect call expects " + std::to_string(layout.Offsets.size())
                            + " arguments, got " + std::to_string(pendingArgs));
                    }
                    maxOutgoingBytes = std::max(maxOutgoingBytes, layout.Bytes);
                    // The register holds the fnptr; eval checks it for null.
                    out.Operands[1] = ins.Operands[0].Tmp;
                    out.Op = EVMOp::Call;
                } else if (Module.SymIdToFuncIdx.contains(calleeId)) {
                    const int64_t calleeIdx = Module.SymIdToFuncIdx.at(calleeId);
                    assert(calleeIdx >=0 && calleeIdx < Module.Functions.size() && "Invalid callee idx");
                    const auto& calleeLayout = paramsOf(calleeIdx);
                    if (pendingArgs != calleeLayout.Offsets.size()) {
                        throw std::runtime_error("`" + std::string(Module.Functions[calleeIdx].Name) + "' expects "
                            + std::to_string(calleeLayout.Offsets.size()) + " arguments, got " + std::to_string(pendingArgs));
                    }
                    maxOutgoingBytes = std::max(maxOutgoingBytes, calleeLayout.Bytes);
                    out.Operands[1] = TImm{calleeIdx};
                    out.Op = EVMOp::Call;
                } else if (Module.SymIdToExtFuncIdx.contains(calleeId)) {
                    const int64_t calleeIdx = Module.SymIdToExtFuncIdx.at(calleeId);
                    assert(calleeIdx >=0 && calleeIdx < Module.ExternalFunctions.size() && "Invalid callee idx");
                    const auto& ext = Module.ExternalFunctions[calleeIdx];
                    if (Module.Types.IsVector(ext.ReturnTypeId)
                        || std::any_of(ext.ArgTypes.begin(), ext.ArgTypes.end(),
                            [&](int typeId) { return Module.Types.IsVector(typeId); }))
                    {
                        throw std::runtime_error("VM external calls with vectors are not supported");
                    }
                    NFFI::IFunction* thunk = GetOrCreateExternalThunk(static_cast<int>(calleeIdx));
                    if (!thunk) {
                        throw std::runtime_error(
                            "cannot resolve external function `"
                            + Module.ExternalFunctions[calleeIdx].MangledName + "'");
                    }
                    out.Operands[1] = TImm{reinterpret_cast<int64_t>(thunk)};
                    out.Op = EVMOp::ECall;
                } else {
                    throw std::runtime_error("Unknown callee id in call: " + std::to_string(calleeId));
                }

                pendingArgs = 0;
                if (awaitCall) {
                    out.Operands[0] = future;
                    auto& resume = *ptr++;
                    if (ins.Dest.Idx < 0) {
                        resume.Op = EVMOp::AwaitVoid;
                        resume.Operands[0] = future;
                    } else {
                        resume.Op = EVMOp::Await;
                        resume.Operands[0] = ins.Dest;
                        resume.Operands[1] = future;
                    }
                }
                break;
            }
            case "fnptr"_op: {
                require(ins, 1, 1);
                // A VM fnptr is the function index + 1, so that 0 is null.
                out.Op = EVMOp::Cmov;
                out.Operands[1] = TImm{Module.SymIdToFuncIdx.at(ins.Operands[0].Imm.Value) + 1};
                break;
            }
            case "ret"_op: {
                if (ins.OperandCount == 0) {
                    out.Op = EVMOp::RetVoid;
                } else if (is128(typeIdOp(ins.Operands[0]))) {
                    out.Op = EVMOp::Ret128;
                } else {
                    out.Op = EVMOp::Ret;
                }
                break;
            }
            case "load"_op: {
                require(ins, 1, 1);
                int destType = typeId(ins.Dest);
                if (destType >= 0 && Module.Types.GetKind(destType) == EKind::Struct) {
                    // IR load is a struct value; VM represents struct values as 64-bit addresses.
                    out.Op = EVMOp::Lea;
                } else {
                    out.Op = EVMOp::Load;
                    out.Format = TVMInstr::MakeFormat(is128(destType) ? 4 : 3);
                }
                break;
            }
            case "stre"_op: {
                require(ins, 0, 2);
                // If destination local has struct type, emit StructStore (dst=Local, src=Tmp ptr, size)
                if (ins.Operands[0].Type == TOperand::EType::Local) {
                    int varIdx = ins.Operands[0].Local.Idx;
                    int dstTypeId = (varIdx >= 0 && varIdx < (int)function.LocalTypes.size())
                        ? function.LocalTypes[varIdx] : -1;
                    if (dstTypeId >= 0 && Module.Types.GetKind(dstTypeId) == EKind::Struct) {
                        out.Op = EVMOp::StructStore;
                        out.Operands[2] = TUntypedImm{Module.Types.SizeInBytes(dstTypeId)};
                        break;
                    }
                }
                out.Op = EVMOp::Store;
                out.Format = TVMInstr::MakeFormat(is128(typeIdOp(ins.Operands[1])) ? 4 : 3);
                break;
            }
            case "copy"_op: {
                require(ins, -1, 3); // no dest, args: dst_ptr(Tmp), src_ptr(Tmp), size_imm
                out.Op = EVMOp::Copy;
                break;
            }
            default:
                throw std::runtime_error("Unknown instruction in CompileUltraLow: " + ins.Op.ToString());
        }
    };

    auto* ptr = code.data();
    for (size_t i = 0; i < params.Offsets.size(); ++i) {
        if (!paramInFrame[i]) {
            continue;
        }
        auto& out = *ptr++;
        out.Operands[0] = TLocal{funcOut.LocalByteOffsets[function.ArgLocals[i].Idx]};
        out.Operands[1] = TTmp{paramTmpBase + static_cast<int>(i)};
        if (params.Kinds[i] == EArgKind::Struct) {
            out.Op = EVMOp::StructStore;
            out.Operands[2] = TUntypedImm{params.Sizes[i]};
        } else {
            out.Op = EVMOp::Store;
            out.Format = ParamFormat(Module.Types, params.TypeIds[i]);
        }
    }
    for (const auto& block : function.Blocks) {
        pendingArgs = 0;
        for (size_t i = 0; i < block.Instrs.size(); ++i) {
            const size_t firstVMIndex = ptr - code.data();
            ins2vm(block, i, ptr);
            if (auto format = narrowOpFormat(block.Instrs[i])) {
                assert(ptr != code.data() + firstVMIndex);
                auto& produced = code[firstVMIndex];
                produced.Op = NarrowOp(produced.Op);
                produced.Format = *format;
            }
            if (!block.InstrDebugInfo.empty()) {
                const size_t lastVMIndex = ptr - code.data();
                funcOut.InstrDebugInfo.resize(lastVMIndex);
                const auto debugInfo = i < block.InstrDebugInfo.size()
                    ? block.InstrDebugInfo[i] : TInstrDebugInfo{};
                // 1 instr may produce > 1 VM instr
                for (size_t vmIndex = firstVMIndex; vmIndex < lastVMIndex; ++vmIndex) {
                    funcOut.InstrDebugInfo[vmIndex] = debugInfo;
                }
            }
        }
    }
    if (!funcOut.InstrDebugInfo.empty()) {
        funcOut.InstrDebugInfo.resize(ptr - code.data());
    }
    AllocateRegisters(function, tmpFrameOffsets, funcOut);

    if (maxOutgoingBytes >= 0) {
        // A callee's window starts after the registers, at the arguments written there.
        const int windowOffset = AlignUp(funcOut.RegisterFileSize, MaxRegisterAlignment);
        for (const auto& [index, offset] : outgoingArgs) {
            code[index].Operands[0].Tmp.Idx = windowOffset + offset;
        }
        for (auto& instr : code) {
            if (instr.Op == EVMOp::Call) {
                instr.Operands[2] = TUntypedImm{windowOffset};
            }
        }
        funcOut.RegisterFileSize = windowOffset + maxOutgoingBytes;
    }
}

void TVMCompiler::AllocateRegisters(
    const TFunction& function,
    const std::vector<int>& tmpFrameOffsets,
    TExecFunc& out)
{
    int offset = out.Params.Bytes;
    auto allocate = [&](TTmp& tmp) {
        if (tmp.Idx < 0) {
            return;
        }
        const int tmpId = tmp.Idx;
        if (auto it = out.TmpByteOffsets.find(tmpId); it != out.TmpByteOffsets.end()) {
            tmp.Idx = it->second;
            return;
        }
        // Direct await calls share one backend scratch register for their Future.
        const int typeId = tmpId == function.NextTmpIdx
            ? Module.Types.Ptr(Module.Types.I(EKind::Void))
            : function.GetTmpType(tmpId);
        const bool isStruct = typeId >= 0 && Module.Types.GetKind(typeId) == EKind::Struct;
        // Existing scalar opcodes read/write a full machine word; struct values are addresses.
        const int size = isStruct
            ? 8
            : std::max(8, Module.Types.SizeInBytes(typeId));
        const int alignment = RegisterAlignment(Module.Types, typeId);
        if (offset > std::numeric_limits<int32_t>::max() - alignment - size) {
            throw std::runtime_error("VM register file is too large");
        }
        offset = AlignUp(offset, alignment);
        out.TmpByteOffsets[tmpId] = offset;
        if (isStruct) {
            const int frameOffset = tmpFrameOffsets.at(tmpId);
            out.StructRegisters[offset] = {frameOffset, Module.Types.SizeInBytes(typeId)};
        }
        tmp.Idx = offset;
        offset += size;
        out.RegisterFileAlignment = std::max(out.RegisterFileAlignment, alignment);
    };
    for (auto& instr : out.VMCode) {
        for (auto& operand : instr.Operands) {
            if (operand.Type == TVMOperand::EType::Tmp) {
                allocate(operand.Tmp);
            }
        }
        allocate(instr.Mask);
    }
    out.RegisterFileSize = offset;
}

} // namespace NIR
} // namespace NQumir

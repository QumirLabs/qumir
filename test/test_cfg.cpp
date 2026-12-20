#include <gtest/gtest.h>
#include "test_types.h"

#include <qumir/parser/parser.h>
#include <qumir/semantics/transform/transform.h>
#include <qumir/modules/system/system.h>
#include <qumir/ir/lowering/lower_ast.h>
#include <qumir/ir/type.h>
#include <qumir/ir/passes/analysis/cfg.h>
#include <qumir/ir/passes/transforms/locals2ssa.h>
#include <qumir/ir/passes/transforms/de_ssa.h>
#include <qumir/ir/passes/transforms/pipeline.h>
#include <qumir/ir/eval.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <regex>
#include <set>
#include <sstream>

using namespace NQumir;
using namespace NQumir::NIR;
using namespace NQumir::NIR::NPasses;
using namespace NQumir::NIR::NLiterals;

namespace {

// TODO: move to utils
std::string BuildIR(NAst::TTokenStream& ts, NIR::TModule& module, bool emitDebugInfo = false) {
    NSemantics::TNameResolver resolver(NQumir::NTest::TestTypes());
    NRegistry::SystemModule sys(NQumir::NTest::TestTypes());
    resolver.RegisterModule(&sys);
    resolver.ImportModule(sys.Name());

    NAst::TParser p(NQumir::NTest::TestTypes());
    auto parsed = p.parse(ts, &resolver);
    if (!parsed) {
        return "Error: " + parsed.error().ToString() + "\n";
    }

    auto expr = parsed.value();
    auto error = NTransform::Pipeline(expr, resolver);
    if (!error) {
        return "Error: " + error.error().ToString() + "\n";
    }

    NIR::TBuilder builder(module);
    NIR::TAstLowerer lowerer(module, builder, resolver, {.EmitDebugInfo = emitDebugInfo});
    auto lowerRes = lowerer.LowerTop(expr);
    if (!lowerRes) {
        return "Error: " + lowerRes.error().ToString() + "\n";
    }

    std::ostringstream out;
    module.Print(out);
    return out.str();
}

// PromoteLocalsToSSA must not leave a use of a phi it removed as trivial.
void ExpectDefinedTmps(const NIR::TFunction& function) {
    std::set<int> defined;
    for (const auto& block : function.Blocks) {
        for (const auto& phi : block.Phis) {
            defined.insert(phi.Dest.Idx);
        }
        for (const auto& instr : block.Instrs) {
            defined.insert(instr.Dest.Idx);
        }
    }
    auto check = [&](const NIR::TOperand& operand) {
        EXPECT_TRUE(operand.Type != NIR::TOperand::EType::Tmp || defined.contains(operand.Tmp.Idx))
            << function.Name << ": tmp " << operand.Tmp.Idx;
    };
    for (const auto& block : function.Blocks) {
        for (const auto& phi : block.Phis) {
            for (const auto& operand : phi.Operands) {
                check(operand);
            }
        }
        for (const auto& instr : block.Instrs) {
            for (int i = 0; i < instr.OperandCount; ++i) {
                check(instr.Operands[i]);
            }
        }
    }
}

// Emits straight-line IR over i64 locals into the current block of `Builder`.
struct TLocalsFunction {
    TLocalsFunction(int localCount, int argCount = 0) {
        std::vector<TLocal> args;
        for (int i = 0; i < argCount; ++i) {
            args.push_back(TLocal{i});
        }
        Builder.NewFunction("f", args, 0);
        Builder.SetReturnType(I64);
        for (int i = 0; i < localCount; ++i) {
            Builder.SetType(TLocal{i}, I64, {});
        }
    }

    TTmp Load(int local) {
        auto tmp = Builder.Emit1("load"_op, {TLocal{local}});
        Builder.SetType(tmp, I64);
        return tmp;
    }

    TTmp Op(TOp op, TOperand left, TOperand right, bool isCompare = false) {
        auto tmp = Builder.Emit1(op, {left, right});
        Builder.SetType(tmp, isCompare ? I1 : I64);
        return tmp;
    }

    void Store(int local, TOperand value) {
        Builder.Emit0("stre"_op, {TLocal{local}, value});
    }

    TImm Imm(int64_t value) const {
        return TImm{value, I64};
    }

    // Starts a block with a preallocated label.
    void Begin(TLabel label) {
        Builder.NewBlock(label);
    }

    void Jmp(TLabel label) {
        Builder.Emit0("jmp"_op, {label});
    }

    void Cmp(TOperand cond, TLabel ifTrue, TLabel ifFalse) {
        Builder.Emit0("cmp"_op, {cond, ifTrue, ifFalse});
    }

    NIR::TModule Module;
    NIR::TBuilder Builder{Module};
    const int I64 = Module.Types.I(EKind::I64);
    const int I1 = Module.Types.I(EKind::I1);
};

// A chain of if-else diamonds over `locals` locals, local 0 is the argument. Each diamond
// changes one of two locals, so most phis at the joins are trivial.
void EmitDiamonds(TLocalsFunction& f, int locals, int diamonds) {
    auto& b = f.Builder;
    for (int i = 1; i < locals; ++i) {
        f.Store(i, f.Op("+"_op, f.Load(0), f.Imm(i)));
    }
    for (int k = 0; k < diamonds; ++k) {
        const int x = 1 + k % (locals - 1);
        const int y = 1 + (k * 7 + 3) % (locals - 1);
        const TLabel left = b.NewLabel(), right = b.NewLabel(), join = b.NewLabel();
        f.Cmp(f.Op("=="_op, f.Op("&"_op, f.Load(x), f.Imm(1)), f.Imm(0), true), left, right);
        f.Begin(left);
        f.Store(x, f.Op("&"_op, f.Op("+"_op, f.Load(x), f.Load(y)), f.Imm(1023)));
        f.Jmp(join);
        f.Begin(right);
        f.Store(y, f.Op("&"_op, f.Op("+"_op, f.Load(y), f.Imm(k)), f.Imm(1023)));
        f.Jmp(join);
        f.Begin(join);
    }
    TOperand sum = f.Load(1);
    for (int i = 2; i < locals; ++i) {
        sum = f.Op("+"_op, sum, f.Load(i));
    }
    b.Emit0("ret"_op, {sum});
}

// What the function from EmitDiamonds returns for `arg`.
int64_t DiamondsResult(int locals, int diamonds, int64_t arg) {
    std::vector<int64_t> values(locals);
    for (int i = 1; i < locals; ++i) {
        values[i] = arg + i;
    }
    for (int k = 0; k < diamonds; ++k) {
        const int x = 1 + k % (locals - 1);
        const int y = 1 + (k * 7 + 3) % (locals - 1);
        if ((values[x] & 1) == 0) {
            values[x] = (values[x] + values[y]) & 1023;
        } else {
            values[y] = (values[y] + k) & 1023;
        }
    }
    int64_t sum = 0;
    for (int i = 1; i < locals; ++i) {
        sum += values[i];
    }
    return sum;
}

// A loop whose body is a chain of blocks, block k adds local k; the locals are stored once,
// before the loop. Locals: 0 the argument, 1 the sum, 2 the counter, 3.. the summands.
void EmitLoopOverLocals(TLocalsFunction& f, int summands) {
    auto& b = f.Builder;
    for (int k = 0; k < summands; ++k) {
        f.Store(3 + k, f.Op("+"_op, f.Load(0), f.Imm(k)));
    }
    f.Store(1, f.Imm(0));
    f.Store(2, f.Imm(0));
    const TLabel header = b.NewLabel(), exit = b.NewLabel();
    f.Jmp(header);
    f.Begin(header);
    const TLabel first = b.NewLabel();
    f.Cmp(f.Op("<"_op, f.Load(2), f.Imm(3), true), first, exit);
    f.Begin(first);
    for (int k = 0; k < summands; ++k) {
        f.Store(1, f.Op("+"_op, f.Load(1), f.Load(3 + k)));
        const TLabel next = b.NewLabel();
        f.Jmp(next);
        f.Begin(next);
    }
    f.Store(2, f.Op("+"_op, f.Load(2), f.Imm(1)));
    f.Jmp(header);
    f.Begin(exit);
    b.Emit0("ret"_op, {f.Load(1)});
}

// A random structured function: assignments, if-else, loops with conditional break and continue,
// so every block is reachable. Local 0 is the argument; with an odd seed local 1 has its address taken.
struct TRandomFunction {
    TRandomFunction(TLocalsFunction& f, uint32_t seed, int locals, bool initialize)
        : F(f)
        , Rng(seed)
        , Locals(locals)
    {
        if (seed % 2 == 1) {
            F.Builder.SetType(F.Builder.Emit1("lea"_op, {TLocal{1}}), F.I64);
        }
        for (int local = 1; initialize && local < Locals; ++local) {
            F.Store(local, F.Imm(local));
        }
        Statements(0, 3 + Pick(4), TLabel{-1}, TLabel{-1});
        F.Builder.Emit0("ret"_op, {F.Load(Pick(Locals))});
    }

    int Pick(int n) {
        return Rng() % n;
    }

    TOperand Value() {
        if (Pick(3) == 0) {
            return F.Imm(Pick(100));
        }
        return F.Load(Pick(Locals));
    }

    TOperand Condition() {
        return F.Op("<"_op, F.Load(Pick(Locals)), F.Imm(Pick(50)), true);
    }

    void Statements(int depth, int count, TLabel breakLabel, TLabel continueLabel) {
        auto& b = F.Builder;
        for (int i = 0; i < count; ++i) {
            const int kind = Pick(depth < 3 ? 6 : 2);
            if (kind == 2 || kind == 3) {
                const TLabel then = b.NewLabel(), otherwise = b.NewLabel(), join = b.NewLabel();
                F.Cmp(Condition(), then, otherwise);
                F.Begin(then);
                Statements(depth + 1, Pick(3), breakLabel, continueLabel);
                F.Jmp(join);
                F.Begin(otherwise);
                Statements(depth + 1, Pick(3), breakLabel, continueLabel);
                F.Jmp(join);
                F.Begin(join);
            } else if (kind == 4) {
                const TLabel header = b.NewLabel(), body = b.NewLabel(), exit = b.NewLabel();
                F.Jmp(header);
                F.Begin(header);
                F.Cmp(Condition(), body, exit);
                F.Begin(body);
                Statements(depth + 1, 1 + Pick(3), exit, header);
                F.Jmp(header);
                F.Begin(exit);
            } else if (kind == 5 && breakLabel.Idx >= 0) {
                const TLabel next = b.NewLabel();
                F.Cmp(Condition(), Pick(2) == 0 ? breakLabel : continueLabel, next);
                F.Begin(next);
            } else {
                F.Store(1 + Pick(Locals - 1), F.Op("+"_op, F.Load(Pick(Locals)), Value()));
            }
        }
    }

    TLocalsFunction& F;
    std::mt19937 Rng;
    int Locals;
};

// The IR as text, with phi tmps named in the order the instructions reach them and the phis of a
// block sorted by that name: the builders number and order phis differently.
std::vector<std::string> NormalizedIR(const TFunction& function) {
    std::map<int, std::pair<const TPhi*, TLabel>> phis;
    for (const auto& block : function.Blocks) {
        for (const auto& phi : block.Phis) {
            if (phi.Op == "phi"_op) {
                phis[phi.Dest.Idx] = {&phi, block.Label};
            }
        }
    }
    std::map<int, int> names;
    std::vector<int> queue;
    auto text = [&](const TOperand& op) -> std::string {
        switch (op.Type) {
            case TOperand::EType::Tmp: {
                if (!phis.contains(op.Tmp.Idx)) {
                    return "t" + std::to_string(op.Tmp.Idx);
                }
                auto [it, added] = names.emplace(op.Tmp.Idx, (int)names.size());
                if (added) {
                    queue.push_back(op.Tmp.Idx);
                }
                return "p" + std::to_string(it->second);
            }
            case TOperand::EType::Imm: {
                return "imm " + std::to_string(op.Imm.Value) + ":" + std::to_string(op.Imm.TypeId);
            }
            case TOperand::EType::Label: {
                return "L" + std::to_string(op.Label.Idx);
            }
            case TOperand::EType::Local: {
                return "local " + std::to_string(op.Local.Idx);
            }
            case TOperand::EType::Slot: {
                return "slot " + std::to_string(op.Slot.Idx);
            }
        }
        return {};
    };
    std::map<int, std::vector<std::string>> instrs;
    for (const auto& block : function.Blocks) {
        for (const auto& instr : block.Instrs) {
            std::string line = "t" + std::to_string(instr.Dest.Idx) + " = " + std::to_string(uint64_t(instr.Op));
            for (int i = 0; i < instr.OperandCount; ++i) {
                line += " " + text(instr.Operands[i]);
            }
            instrs[block.Label.Idx].push_back(line);
        }
    }
    std::map<std::pair<int, int>, std::string> phiLines;
    size_t named = 0;
    auto nameOperands = [&]() {
        for (; named < queue.size(); ++named) {
            const int tmp = queue[named];
            const auto [phi, label] = phis.at(tmp);
            std::string line = "p" + std::to_string(names.at(tmp)) + ":"
                + std::to_string(function.GetTmpType(tmp)) + " = phi";
            for (const auto& op : phi->Operands) {
                line += " " + text(op);
            }
            phiLines[{label.Idx, names.at(tmp)}] = line;
        }
    };
    nameOperands();
    // Phis that no instruction reaches get their names last, in block order.
    for (const auto& block : function.Blocks) {
        for (const auto& phi : block.Phis) {
            if (phi.Op == "phi"_op) {
                text(TOperand{phi.Dest});
            }
        }
    }
    nameOperands();
    std::vector<std::string> lines;
    for (const auto& block : function.Blocks) {
        lines.push_back("L" + std::to_string(block.Label.Idx) + ":");
        for (auto it = phiLines.lower_bound({block.Label.Idx, 0}); it != phiLines.end() && it->first.first == block.Label.Idx; ++it) {
            lines.push_back(it->second);
        }
        for (const auto& line : instrs[block.Label.Idx]) {
            lines.push_back(line);
        }
    }
    return lines;
}

} // namespace

TEST(IRType, VectorInterningPreservesElementTypeAndCount) {
    TTypeTable types;
    const int i64 = types.I(EKind::I64);
    const int f64 = types.I(EKind::F64);
    const int vec4 = types.Vec(i64, 4);
    EXPECT_EQ(types.Vec(i64, 4), vec4);
    EXPECT_NE(types.Vec(i64, 8), vec4);
    EXPECT_NE(types.Vec(f64, 4), vec4);
    EXPECT_EQ(types.GetKind(vec4), EKind::Vec);
    EXPECT_EQ(types.UnderlyingType(vec4), i64);
    EXPECT_EQ(types.VectorSize(vec4), 4);
}

TEST(IRType, VectorPrintingIncludesElementTypeAndCount) {
    TTypeTable types;
    types.I(EKind::I8);
    const int i64 = types.I(EKind::I64);
    const int vec4 = types.Vec(i64, 4);
    const int vec8 = types.Vec(i64, 8);
    std::ostringstream out;
    types.Print(out, vec4);
    out << " ";
    types.Print(out, vec8);
    EXPECT_EQ(out.str(), "vec<i64, 4> vec<i64, 8>");
}

TEST(IRType, VectorsAreDistinctFromScalarTypes) {
    TTypeTable types;
    const int i64 = types.I(EKind::I64);
    const int f64 = types.I(EKind::F64);
    EXPECT_TRUE(types.IsPrimitive(i64));
    EXPECT_TRUE(types.IsPrimitive(f64));
    EXPECT_FALSE(types.IsVector(i64));
    EXPECT_FALSE(types.IsVector(-1));
    for (int vector : {types.Vec(i64, 4), types.Vec(f64, 4)}) {
        EXPECT_TRUE(types.IsVector(vector));
        EXPECT_FALSE(types.IsPrimitive(vector));
        EXPECT_FALSE(types.IsInteger(vector));
        EXPECT_FALSE(types.IsFloat(vector));
        EXPECT_FALSE(types.IsSigned(vector));
        EXPECT_FALSE(types.IsUnsigned(vector));
    }
}

TEST(IRType, VectorPayloadUsesElementWidthWithoutPadding) {
    TTypeTable types;
    const int f32 = types.I(EKind::F32);
    EXPECT_EQ(types.SizeInBytes(f32), 4);
    EXPECT_EQ(types.SizeInBytes(types.Vec(f32, 4)), 16);
    EXPECT_EQ(types.SizeInBytes(types.Vec(types.I(EKind::F64), 4)), 32);
    EXPECT_EQ(types.SizeInBytes(types.Vec(types.I(EKind::I1), 2)), 2);
    EXPECT_EQ(types.SizeInBytes(types.Vec(types.I(EKind::I8), 32)), 32);
    EXPECT_EQ(types.SizeInBytes(types.Vec(types.I(EKind::I128), 32)), 512);
}

TEST(IRType, NestedStructAlignsLikeItsWidestField) {
    TTypeTable types;
    const int wide = types.Struct({types.I(EKind::I128)});
    const int pair = types.Struct({types.I(EKind::I64), types.I(EKind::I64)});
    EXPECT_EQ(types.AlignInBytes(wide), 16);
    EXPECT_EQ(types.AlignInBytes(pair), 8);

    const int flagged = types.Struct({types.I(EKind::I1), wide});
    EXPECT_EQ(types.FieldOffset(flagged, 1), 16);
    EXPECT_EQ(types.SizeInBytes(flagged), 32);
    const int flaggedPair = types.Struct({types.I(EKind::I1), pair});
    EXPECT_EQ(types.FieldOffset(flaggedPair, 1), 8);
    EXPECT_EQ(types.SizeInBytes(flaggedPair), 24);
}

TEST(IRType, AstVectorAliasesUseTheSameIRType) {
    TTypeTable types;
    auto vector = NQumir::NTest::TestTypes().MakeVector(
        NQumir::NTest::TestTypes().MakeInteger(NAst::TIntegerType::I32), 4);
    auto alias = NQumir::NTest::TestTypes().MakeNamed("V", vector);
    const int expected = types.Vec(types.I(EKind::I32), 4);
    EXPECT_EQ(FromAstType(vector, types), expected);
    EXPECT_EQ(FromAstType(alias, types), expected);
    EXPECT_EQ(FromAstType(NQumir::NTest::TestTypes().MakePointer(alias), types), types.Ptr(expected));
}

TEST(CfgTest, InstructionDebugInfoIsOptional) {
    const std::string source = "алг main\nнач\n  цел x\n  x := 7\nкон\n";

    std::istringstream plainInput(source);
    NAst::TTokenStream plainTokens(plainInput);
    NIR::TModule plainModule;
    BuildIR(plainTokens, plainModule);
    ASSERT_EQ(plainModule.Functions.size(), 1);
    EXPECT_FALSE(plainModule.Functions[0].DebugInfo);
    EXPECT_TRUE(plainModule.Functions[0].LocalDebugInfo.empty());
    for (const auto& block : plainModule.Functions[0].Blocks) {
        EXPECT_TRUE(block.InstrDebugInfo.empty());
    }

    std::istringstream debugInput(source);
    NAst::TTokenStream debugTokens(debugInput);
    NIR::TModule debugModule;
    BuildIR(debugTokens, debugModule, true);
    ASSERT_EQ(debugModule.Functions.size(), 1);
    const auto& functionInfo = debugModule.Functions[0].DebugInfo;
    ASSERT_TRUE(functionInfo);
    EXPECT_EQ(functionInfo->Name, "main");
    EXPECT_EQ(functionInfo->Location.Line, 1);
    EXPECT_GE(functionInfo->ScopeId, 0);
    EXPECT_TRUE(NAst::TMaybeType<NAst::TFunctionType>(functionInfo->AstType));
    bool hasSourceLocation = false;
    bool hasNamedLocal = false;
    for (const auto& info : debugModule.Functions[0].LocalDebugInfo) {
        hasNamedLocal |= info.Name == "x";
    }
    EXPECT_TRUE(hasNamedLocal);
    for (const auto& block : debugModule.Functions[0].Blocks) {
        ASSERT_EQ(block.InstrDebugInfo.size(), block.Instrs.size());
        for (const auto& info : block.InstrDebugInfo) {
            EXPECT_GE(info.ScopeId, 0);
            hasSourceLocation |= info.Location.Line > 0;
        }
    }
    EXPECT_TRUE(hasSourceLocation);
}

TEST(CfgTest, DeSSAPreservesInstructionDebugInfo) {
    using namespace NIR::NLiterals;

    NIR::TModule module;
    NIR::TBuilder builder(module);
    builder.NewFunction("f", {}, 0);
    const int i64 = module.Types.I(EKind::I64);
    const TLabel entryLabel = builder.CurrentBlockLabel();
    const TLabel thenLabel = builder.NewLabel();
    const TLabel joinLabel = builder.NewLabel();
    const TInstrDebugInfo entryInfo{TLocation{1, 0, 0}, 1};
    const TInstrDebugInfo thenInfo{TLocation{2, 0, 0}, 1};
    const TInstrDebugInfo joinInfo{TLocation{3, 0, 0}, 1};

    builder.Emit0("cmp"_op, {TImm{1, i64}, thenLabel, joinLabel}, entryInfo);
    builder.NewBlock(thenLabel);
    builder.Emit0("jmp"_op, {joinLabel}, thenInfo);
    builder.NewBlock(joinLabel);
    auto phi = builder.Emit1(
        "phi"_op,
        {TImm{11, i64}, entryLabel, TImm{22, i64}, thenLabel},
        joinInfo);
    builder.SetType(phi, i64);
    builder.Emit0("ret"_op, {phi}, joinInfo);

    auto& function = module.Functions.front();
    BuildCfg(function);
    DeSSA(function, module);

    ASSERT_EQ(function.Blocks.size(), 4);
    for (const auto& block : function.Blocks) {
        ASSERT_EQ(block.InstrDebugInfo.size(), block.Instrs.size());
    }
    EXPECT_EQ(function.Blocks[1].InstrDebugInfo.back().Location.Line, 2);
    EXPECT_EQ(function.Blocks[2].InstrDebugInfo.back().Location.Line, 3);
    const auto& splitBlock = function.Blocks.back();
    ASSERT_EQ(splitBlock.Instrs.size(), 3);
    EXPECT_FALSE(splitBlock.InstrDebugInfo[0]);
    EXPECT_FALSE(splitBlock.InstrDebugInfo[1]);
    EXPECT_EQ(splitBlock.InstrDebugInfo.back().Location.Line, 1);
}

TEST(CfgTest, Basic) {
    std::string s = R"(
алг
нач
    цел ф
    ф := 0
    нц пока ф < 10
        ф := ф + 1
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);
    auto& function = module.Functions[0];
    BuildCfg(function);
    function.Print(std::cout, module);
    EXPECT_EQ(function.Blocks.size(), 5);
    EXPECT_EQ(function.Blocks[0].Succ.size(), 1);
    EXPECT_EQ(function.Blocks[1].Succ.size(), 2);
    EXPECT_EQ(function.Blocks[2].Succ.size(), 1);
    EXPECT_EQ(function.Blocks[3].Succ.size(), 1);

    EXPECT_EQ(function.Blocks[0].Pred.size(), 0);
    EXPECT_EQ(function.Blocks[1].Pred.size(), 2);
    EXPECT_EQ(function.Blocks[2].Pred.size(), 1);
    EXPECT_EQ(function.Blocks[3].Pred.size(), 1);

    EXPECT_EQ(function.Blocks[0].Succ, std::list<TLabel>{function.Blocks[1].Label});
    EXPECT_EQ(function.Blocks[1].Succ, (std::list<TLabel>{function.Blocks[2].Label, function.Blocks[3].Label}));
    EXPECT_EQ(function.Blocks[2].Succ, std::list<TLabel>{function.Blocks[1].Label});

    EXPECT_EQ(function.Blocks[1].Pred, (std::list<TLabel>{function.Blocks[0].Label, function.Blocks[2].Label}));
    EXPECT_EQ(function.Blocks[2].Pred, std::list<TLabel>{function.Blocks[1].Label});
    EXPECT_EQ(function.Blocks[3].Pred, std::list<TLabel>{function.Blocks[1].Label});
}

TEST(CfgTest, RPO) {
std::string s = R"(
алг
нач
    цел ф
    ф := 0
    нц пока ф < 10
        ф := ф + 1
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);

    BuildCfg(module.Functions[0]);
    std::vector<TLabel> rpo = ComputeRPO(module.Functions[0]);
    EXPECT_EQ(rpo, (std::vector<TLabel>{{0}, {2}, {4}, {1}, {3}}));
}

// The SSA tests run against both builders.
class PromoteLocalsToSSATest : public ::testing::TestWithParam<ESsaConstruction> {};

INSTANTIATE_TEST_SUITE_P(Builders, PromoteLocalsToSSATest,
    ::testing::Values(ESsaConstruction::Braun, ESsaConstruction::Cytron),
    [](const ::testing::TestParamInfo<ESsaConstruction>& info) {
        return std::string(info.param == ESsaConstruction::Braun ? "Braun" : "Cytron");
    });

TEST_P(PromoteLocalsToSSATest, While) {
std::string s = R"(
алг
нач
    цел ф
    ф := 0
    нц пока ф < 10
        ф := ф + 1
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);

    auto& function = module.Functions[0];

    function.Print(std::cout, module);

    PromoteLocalsToSSA(function, module, GetParam());

    function.Print(std::cout, module);
}

TEST_P(PromoteLocalsToSSATest, For) {
std::string s = R"(
алг
нач
    цел ф, i
    ф := 0
    нц для i от 0 до 10 шаг 1
        ф := ф + 1
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);

    auto& function = module.Functions[0];

    function.Print(std::cout, module);

    PromoteLocalsToSSA(function, module, GetParam());

    function.Print(std::cout, module);
}

TEST_P(PromoteLocalsToSSATest, Factorial) {
std::string s = R"(
алг цел факториал(цел число)
нач
    цел i
    знач := 1
    нц для i от 1 до число
        знач := знач * i
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);

    auto& function = module.Functions[0];

    function.Print(std::cout, module);

    PromoteLocalsToSSA(function, module, GetParam());

    function.Print(std::cout, module);

    DeSSA(function, module);

    function.Print(std::cout, module);

}

TEST_P(PromoteLocalsToSSATest, Continue) {
std::string s = R"(
алг
нач
    цел i, s
    i := 0
    s := 0
    нц пока i < 4
        если mod(i, 2) = 0 то
            i := i + 1
            далее
        все
        s := s + i
        i := i + 1
    кц
кон
    )";

    std::istringstream ss(s);
    NAst::TTokenStream ts(ss);
    NIR::TModule module;
    std::string got = BuildIR(ts, module);
    ASSERT_TRUE(module.Functions.size() == 1);

    auto& function = module.Functions[0];

    function.Print(std::cout, module);

    PromoteLocalsToSSA(function, module, GetParam());

    function.Print(std::cout, module);
}

TEST_P(PromoteLocalsToSSATest, SelfReferencingPhiInUnreachableLoop) {
    // A loop that cannot be entered from the entry gives a phi made only of its own value.
    NIR::TModule module;
    NIR::TBuilder builder(module);
    const int i64 = module.Types.I(EKind::I64);
    const int i1 = module.Types.I(EKind::I1);
    builder.NewFunction("f", {}, 0);
    builder.SetReturnType(i64);
    builder.SetType(TLocal{0}, i64, {});
    const TLabel join = builder.NewLabel(), exit = builder.NewLabel(), loop = builder.NewLabel();
    builder.Emit0("jmp"_op, {join});
    builder.NewBlock(join);
    auto value = builder.Emit1("load"_op, {TLocal{0}});
    builder.SetType(value, i64);
    builder.Emit0("ret"_op, {value});
    builder.NewBlock(exit);
    auto exitCond = builder.Emit1("=="_op, {TImm{0, i64}, TImm{0, i64}});
    builder.SetType(exitCond, i1);
    builder.Emit0("cmp"_op, {exitCond, join, loop});
    builder.NewBlock(loop);
    auto loopCond = builder.Emit1("=="_op, {TImm{0, i64}, TImm{0, i64}});
    builder.SetType(loopCond, i1);
    builder.Emit0("cmp"_op, {loopCond, exit, loop});

    auto& function = module.Functions.front();
    BuildCfg(function);
    PromoteLocalsToSSA(function, module, GetParam());
    ExpectDefinedTmps(function);
}

TEST_P(PromoteLocalsToSSATest, ExitFromNestedLoopsInsideLoop) {
    // A search loop nested in an outer loop leaves both loops for the code after the search.
    // Locals: 0 total, 1 row, 2 g, 3 probes, 4 m, 5 found.
    TLocalsFunction f(6);
    auto& b = f.Builder;
    const TLabel outerCond = b.NewLabel(), outerBody = b.NewLabel(), probeCond = b.NewLabel();
    const TLabel probeBody = b.NewLabel(), mCond = b.NewLabel(), mBody = b.NewLabel();
    const TLabel mStep = b.NewLabel(), mEnd = b.NewLabel(), probeEnd = b.NewLabel();
    const TLabel found = b.NewLabel(), after = b.NewLabel(), end = b.NewLabel();

    f.Store(0, f.Imm(0));
    f.Store(1, f.Imm(0));
    f.Jmp(outerCond);

    f.Begin(outerCond);
    f.Cmp(f.Op("<"_op, f.Load(1), f.Imm(6), true), outerBody, end);

    f.Begin(outerBody);
    f.Store(2, f.Op("&"_op, f.Load(1), f.Imm(3)));
    f.Store(3, f.Imm(0));
    f.Jmp(probeCond);

    f.Begin(probeCond);
    f.Cmp(f.Op("<"_op, f.Load(3), f.Imm(4), true), probeBody, probeEnd);

    f.Begin(probeBody);
    f.Store(4, f.Op("+"_op, f.Load(2), f.Imm(1)));
    f.Jmp(mCond);

    f.Begin(mCond);
    f.Cmp(f.Op("!="_op, f.Load(4), f.Imm(0), true), mBody, mEnd);

    f.Begin(mBody);
    f.Cmp(f.Op("=="_op, f.Op("+"_op, f.Load(2), f.Load(4)), f.Imm(3), true), found, mStep);

    f.Begin(mStep);
    f.Store(4, f.Op("-"_op, f.Load(4), f.Imm(1)));
    f.Jmp(mCond);

    f.Begin(mEnd);
    f.Store(2, f.Op("&"_op, f.Op("+"_op, f.Load(2), f.Imm(1)), f.Imm(3)));
    f.Store(3, f.Op("+"_op, f.Load(3), f.Imm(1)));
    f.Jmp(probeCond);

    f.Begin(found);
    f.Store(5, f.Op("+"_op, f.Load(2), f.Load(4)));
    f.Jmp(after);

    f.Begin(probeEnd);
    f.Store(5, f.Imm(-1));
    f.Jmp(after);

    f.Begin(after);
    f.Store(0, f.Op("+"_op, f.Op("*"_op, f.Load(0), f.Imm(10)), f.Load(5)));
    f.Store(1, f.Op("+"_op, f.Load(1), f.Imm(1)));
    f.Jmp(outerCond);

    f.Begin(end);
    b.Emit0("ret"_op, {f.Load(0)});

    auto& function = f.Module.Functions.front();
    BuildCfg(function);
    PromoteLocalsToSSA(function, f.Module, GetParam());
    ExpectDefinedTmps(function);
}

TEST_P(PromoteLocalsToSSATest, TrivialPhisInsideLoop) {
    // Two diamonds join a value in front of and inside a loop; some of their phis are trivial,
    // and removing one leads to the phi that is being removed.
    // Locals: 0 flag (argument), 1 shift, 2 capacity, 3 g, 4 probes, 5 step, 6 found.
    TLocalsFunction f(7, 1);
    auto& b = f.Builder;
    const TLabel shiftA = b.NewLabel(), shiftB = b.NewLabel(), shiftJoin = b.NewLabel();
    const TLabel cond = b.NewLabel(), body = b.NewLabel(), stepA = b.NewLabel(), stepB = b.NewLabel();
    const TLabel stepJoin = b.NewLabel(), hit = b.NewLabel(), next = b.NewLabel(), end = b.NewLabel();

    f.Cmp(f.Op("=="_op, f.Load(0), f.Imm(2), true), shiftA, shiftB);

    f.Begin(shiftA);
    f.Store(1, f.Imm(4));
    f.Jmp(shiftJoin);

    f.Begin(shiftB);
    f.Store(1, f.Imm(3));
    f.Jmp(shiftJoin);

    f.Begin(shiftJoin);
    f.Store(2, f.Imm(64));
    f.Store(3, f.Op("&"_op, f.Op(">>"_op, f.Load(2), f.Load(1)), f.Imm(7)));
    f.Store(4, f.Imm(0));
    f.Jmp(cond);

    f.Begin(cond);
    f.Cmp(f.Op("<"_op, f.Load(4), f.Load(2), true), body, end);

    f.Begin(body);
    f.Cmp(f.Op("=="_op, f.Load(0), f.Imm(2), true), stepA, stepB);

    f.Begin(stepA);
    f.Store(5, f.Imm(4));
    f.Jmp(stepJoin);

    f.Begin(stepB);
    f.Store(5, f.Imm(3));
    f.Jmp(stepJoin);

    f.Begin(stepJoin);
    f.Store(6, f.Op("<<"_op, f.Load(3), f.Load(5)));
    f.Cmp(f.Op("!="_op, f.Op("&"_op, f.Load(6), f.Imm(64)), f.Imm(0), true), hit, next);

    f.Begin(hit);
    b.Emit0("ret"_op, {f.Op("+"_op, f.Load(6), f.Load(1))});

    f.Begin(next);
    f.Store(3, f.Op("&"_op, f.Op("+"_op, f.Load(3), f.Imm(1)), f.Imm(7)));
    f.Store(4, f.Op("+"_op, f.Load(4), f.Imm(1)));
    f.Jmp(cond);

    f.Begin(end);
    b.Emit0("ret"_op, {f.Imm(-1)});

    auto& function = f.Module.Functions.front();
    BuildCfg(function);
    PromoteLocalsToSSA(function, f.Module, GetParam());
    ExpectDefinedTmps(function);
}

TEST_P(PromoteLocalsToSSATest, UnreachableSinglePredecessorCycles) {
    // Unreachable blocks form a self-loop and a two-block cycle, each block with one predecessor.
    NIR::TModule module;
    NIR::TBuilder builder(module);
    const int i64 = module.Types.I(EKind::I64);
    const int i1 = module.Types.I(EKind::I1);
    builder.NewFunction("f", {}, 0);
    builder.SetReturnType(i64);
    builder.SetType(TLocal{0}, i64, {});
    const TLabel join = builder.NewLabel();
    const TLabel self = builder.NewLabel();
    const TLabel first = builder.NewLabel();
    const TLabel second = builder.NewLabel();
    builder.Emit0("jmp"_op, {join});
    builder.NewBlock(join);
    auto value = builder.Emit1("load"_op, {TLocal{0}});
    builder.SetType(value, i64);
    builder.Emit0("ret"_op, {value});
    builder.NewBlock(self);
    auto selfCond = builder.Emit1("=="_op, {TImm{0, i64}, TImm{0, i64}});
    builder.SetType(selfCond, i1);
    builder.Emit0("cmp"_op, {selfCond, self, join});
    builder.NewBlock(first);
    auto firstCond = builder.Emit1("=="_op, {TImm{0, i64}, TImm{0, i64}});
    builder.SetType(firstCond, i1);
    builder.Emit0("cmp"_op, {firstCond, second, join});
    builder.NewBlock(second);
    builder.Emit0("jmp"_op, {first});

    auto& function = module.Functions.front();
    BuildCfg(function);
    PromoteLocalsToSSA(function, module, GetParam());

    // The local is never stored, so the join reads undef from every predecessor.
    const TInstr* ret = nullptr;
    for (const auto& block : function.Blocks) {
        for (const auto& instr : block.Instrs) {
            EXPECT_NE(instr.Op, "load"_op);
            if (instr.Op == "ret"_op) {
                ret = &instr;
            }
        }
    }
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->OperandCount, 1);
    ASSERT_EQ(ret->Operands[0].Type, TOperand::EType::Imm);
    EXPECT_EQ(module.Types.GetKind(ret->Operands[0].Imm.TypeId), EKind::Undef);
}

TEST_P(PromoteLocalsToSSATest, ManyTrivialPhisScaleLinearly) {
    const int locals = 16;
    auto promote = [&](int diamonds) {
        TLocalsFunction f(locals, 1);
        EmitDiamonds(f, locals, diamonds);
        const auto start = std::chrono::steady_clock::now();
        PromoteLocalsToSSA(f.Module.Functions.front(), f.Module, GetParam());
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    // Removing a trivial phi used to rescan the whole function: 4x the diamonds took 16x the time.
    double small = 1e9;
    double large = 1e9;
    for (int run = 0; run < 3; ++run) {
        small = std::min(small, promote(1000));
        large = std::min(large, promote(4000));
    }
    EXPECT_LT(large, 8 * small);

    const int diamonds = 2000;
    TLocalsFunction f(locals, 1);
    EmitDiamonds(f, locals, diamonds);
    auto& function = f.Module.Functions.front();
    NPasses::Pipeline(function, f.Module, GetParam());
    ExpectDefinedTmps(function);
    for (const auto& block : function.Blocks) {
        for (const auto& instr : block.Instrs) {
            EXPECT_FALSE(instr.Op == "stre"_op || (instr.Op == "load"_op && instr.Operands[0].Local.Idx != 0));
        }
    }
    TVMCompiler compiler(f.Module);
    std::ostringstream out;
    std::istringstream in;
    TInterpreter interpreter(f.Module, compiler, out, in);
    for (int64_t arg : {0, 5, 100}) {
        EXPECT_EQ(interpreter.EvalRaw(function, {arg}, {}), DiamondsResult(locals, diamonds, arg));
    }
}

TEST(CfgTest, PromoteLocalsToSSALoopInvariantLocalsScaleLinearly) {
    auto promote = [&](int summands) {
        TLocalsFunction f(3 + summands, 1);
        EmitLoopOverLocals(f, summands);
        const auto start = std::chrono::steady_clock::now();
        PromoteLocalsToSSA(f.Module.Functions.front(), f.Module, ESsaConstruction::Cytron);
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
    // Braun's look-ups walk from a load back to its store, locals x blocks: 4x the summands take 16x the time.
    double small = 1e9;
    double large = 1e9;
    for (int run = 0; run < 3; ++run) {
        small = std::min(small, promote(1000));
        large = std::min(large, promote(4000));
    }
    EXPECT_LT(large, 8 * small);

    const int summands = 300;
    TLocalsFunction f(3 + summands, 1);
    EmitLoopOverLocals(f, summands);
    auto& function = f.Module.Functions.front();
    NPasses::Pipeline(function, f.Module);
    ExpectDefinedTmps(function);
    for (const auto& block : function.Blocks) {
        for (const auto& instr : block.Instrs) {
            EXPECT_FALSE(instr.Op == "stre"_op || (instr.Op == "load"_op && instr.Operands[0].Local.Idx != 0));
        }
    }
    TVMCompiler compiler(f.Module);
    std::ostringstream out;
    std::istringstream in;
    TInterpreter interpreter(f.Module, compiler, out, in);
    for (int64_t arg : {0, 5, -7}) {
        EXPECT_EQ(interpreter.EvalRaw(function, {arg}, {}), 3 * (summands * arg + summands * (summands - 1) / 2));
    }
}

TEST(CfgTest, PromoteLocalsToSSABuildersAgree) {
    // Each emitter builds the same function twice, once for each builder. A local read before any
    // store is undefined: Braun's builder makes it a typed imm 0 when the read crosses a join,
    // Cytron's keeps the untyped undef, so `sameUndef` compares every imm 0 as undef.
    auto check = [](const std::string& name, const std::function<void(TLocalsFunction&)>& emit, int locals, bool sameUndef) {
        TLocalsFunction braun(locals, 1);
        TLocalsFunction cytron(locals, 1);
        emit(braun);
        emit(cytron);
        PromoteLocalsToSSA(braun.Module.Functions.front(), braun.Module, ESsaConstruction::Braun);
        PromoteLocalsToSSA(cytron.Module.Functions.front(), cytron.Module, ESsaConstruction::Cytron);
        auto expected = NormalizedIR(braun.Module.Functions.front());
        auto got = NormalizedIR(cytron.Module.Functions.front());
        ASSERT_EQ(expected.size(), got.size()) << name;
        const std::regex zero("imm 0:[0-9]+");
        for (size_t i = 0; i < expected.size(); ++i) {
            if (sameUndef) {
                expected[i] = std::regex_replace(expected[i], zero, "undef");
                got[i] = std::regex_replace(got[i], zero, "undef");
            }
            ASSERT_EQ(expected[i], got[i]) << name << ", line " << i;
        }
    };
    check("loop over locals", [](TLocalsFunction& f) { EmitLoopOverLocals(f, 50); }, 53, false);
    check("diamonds", [](TLocalsFunction& f) { EmitDiamonds(f, 16, 200); }, 16, false);
    for (uint32_t seed = 0; seed < 500; ++seed) {
        const bool initialize = seed < 250;
        check("seed " + std::to_string(seed), [seed, initialize](TLocalsFunction& f) {
            TRandomFunction random(f, seed, 6, initialize);
        }, 6, !initialize);
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

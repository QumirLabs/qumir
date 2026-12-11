#include <gtest/gtest.h>
#include "test_types.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/codegen/llvm/llvm_runner.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/runner/runner_llvm.h>

#include <cstdint>
#include <sstream>
#include <string>

using namespace NQumir;

namespace {

// An object of `source` in which only `entry` stays global.
std::string CompileObject(const std::string& source, const std::string& entry, int optLevel) {
    std::istringstream in(source);
    NAst::NCore::TTokenStream tokens(in);
    TLLVMRunner compiler({
        .NativeCode = true,
        .CoreInput = true,
        .ResolveCoreInput = true,
        .AllowOverloads = true,
        .OptLevel = optLevel,
    });
    NAst::NCore::TParser parser(compiler.TypeFactory());
    auto parsed = parser.Parse(tokens);
    EXPECT_TRUE(parsed) << parsed.error().ToString();
    std::string err;
    auto obj = parsed
        ? compiler.CompileKernelAstToObject(*parsed, {entry}, &err)
        : std::nullopt;
    EXPECT_TRUE(obj.has_value()) << err;
    return obj.value_or("");
}

} // namespace

TEST(LinkAndLookup, LoadsPrebuiltObjectAndRuns) {
    auto obj = CompileObject("(block (fun f () -> i64 (block (return (: 42 i64)))))", "f", 0);

    std::string err;
    NCodeGen::TLlvmRunner jit;
    auto linked = jit.LinkAndLookup({}, {obj}, nullptr, /*nativeCode=*/true, {"f"}, &err);
    ASSERT_EQ(linked.Entries.size(), 1u) << err;
    auto* f = reinterpret_cast<int64_t (*)()>(linked.Entries["f"]);
    EXPECT_EQ(f(), 42);
}

// A library compiled on its own calls a function of another object through a fnptr.
TEST(LinkAndLookup, CallsThroughFnPtrAcrossObjects) {
    auto library = CompileObject(R"(
        (block
          (fun lib_apply ((var f <fnptr i64 (i64)>) (var x i64)) -> i64
            (block
              (return (+ (call f x) 1)))))
    )", "lib_apply", 3);
    for (int optLevel : {0, 3}) {
        SCOPED_TRACE(optLevel);
        auto query = CompileObject(R"(
            (block
              (fun lib_apply ((var f <fnptr i64 (i64)>) (var x i64)) -> i64 (attrs extern)
                (block))
              (fun run () -> i64
                (block
                  (return (call lib_apply (fnptr twice) 20))))
              (fun twice ((var x i64)) -> i64
                (block
                  (return (* x 2)))))
        )", "run", optLevel);

        std::string err;
        NCodeGen::TLlvmRunner jit;
        auto linked = jit.LinkAndLookup({}, {library, query}, nullptr, /*nativeCode=*/true, {"run"}, &err);
        ASSERT_EQ(linked.Entries.size(), 1u) << err;
        auto* run = reinterpret_cast<int64_t (*)()>(linked.Entries["run"]);
        EXPECT_EQ(run(), 41);
    }
}

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

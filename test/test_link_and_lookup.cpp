#include <gtest/gtest.h>
#include "test_types.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/codegen/llvm/llvm_runner.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/runner/runner_llvm.h>

#include <array>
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

// With AVX-512, LLVM 22 loses the mask of the negative values of this loop: see TMachineCodePasses.
TEST(LinkAndLookup, NegatesWideIntegersByMask) {
    const std::string source = R"(
        (block
          (fun absolute ((var out <ptr i128>) (var in <ptr i32>) (var count i64))
            (block
              (var i = (: 0 i64))
              (while (< i count)
                (block
                  (var value = (index in i))
                  (var wide = (* (cast value i128) (: 10000 i128)))
                  (= out [i] (if (< value (: 0 i32)) (- wide) wide))
                  (= i (+ i 1)))))))
    )";
    auto check = [](void* entry) {
        ASSERT_NE(entry, nullptr);
        std::array<int32_t, 32> in;
        for (size_t i = 0; i < in.size(); ++i) {
            in[i] = -1 - static_cast<int32_t>(i);
        }
        std::array<__int128, 32> out{};
        reinterpret_cast<void (*)(__int128*, const int32_t*, int64_t)>(entry)(out.data(), in.data(), in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            EXPECT_EQ(static_cast<int64_t>(out[i]), in[i] * int64_t{-10000});
        }
    };

    std::string err;
    NCodeGen::TLlvmRunner jit;
    auto linked = jit.LinkAndLookup(
        {}, {CompileObject(source, "absolute", 3)}, nullptr, /*nativeCode=*/true, {"absolute"}, &err);
    EXPECT_EQ(err, "");
    check(linked.Entries["absolute"]);

    std::istringstream in(source);
    NAst::NCore::TTokenStream tokens(in);
    TLLVMRunner compiler({
        .NativeCode = true,
        .CoreInput = true,
        .ResolveCoreInput = true,
        .OptLevel = 3,
    });
    NAst::NCore::TParser parser(compiler.TypeFactory());
    auto parsed = parser.Parse(tokens);
    ASSERT_TRUE(parsed) << parsed.error().ToString();
    check(compiler.CompileKernelAst(*parsed, "absolute", &err));
    EXPECT_EQ(err, "");
}

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

#include <gtest/gtest.h>
#include "test_types.h"

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>

#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace NQumir;
using namespace NQumir::NAst;

namespace {

// Prints the type, reads the text back and expects the same text again.
std::string RoundTrip(const TTypePtr& type) {
    auto text = NCore::PrintType(type);
    std::istringstream in(text);
    NCore::TTokenStream tokens(in);
    auto parsed = NCore::ParseType(tokens, NTest::TestTypes());
    EXPECT_TRUE(parsed.has_value()) << text << ": " << (parsed ? "" : parsed.error().ToString());
    if (!parsed) {
        return {};
    }
    EXPECT_TRUE(tokens.Next().IsEof()) << "trailing tokens after " << text;
    auto again = NCore::PrintType(*parsed);
    EXPECT_EQ(text, again);
    EXPECT_EQ(type, *parsed) << text;
    return text;
}

} // namespace

TEST(TypeRoundTrip, Scalars) {
    auto& types = NTest::TestTypes();
    EXPECT_EQ(RoundTrip(types.MakeInteger(TIntegerType::I64)), "i64");
    EXPECT_EQ(RoundTrip(types.MakeFloat(TFloatType::F64)), "f64");
    RoundTrip(types.MakeFloat(TFloatType::F32));
    RoundTrip(types.MakeInteger(TIntegerType::I16));
    RoundTrip(types.MakeInteger(TIntegerType::U8));
    RoundTrip(types.Make<TBoolType>());
    RoundTrip(types.Make<TStringType>());
    RoundTrip(types.Make<TSymbolType>());
    RoundTrip(types.Make<TVoidType>());
}

TEST(TypeRoundTrip, Composites) {
    auto& types = NTest::TestTypes();
    auto i64 = types.MakeInteger(TIntegerType::I64);
    RoundTrip(types.MakeVector(i64, 4));
    RoundTrip(types.MakeGenericVector(i64, "N"));
    RoundTrip(types.MakeTensor(i64, {2, 3}));
    RoundTrip(types.MakeArray(i64, 2));
    RoundTrip(types.MakePointer(i64));
    RoundTrip(types.MakeReference(i64));
    RoundTrip(types.MakeFuture(i64));
    RoundTrip(types.MakeFunction({i64, types.Make<TStringType>()}, i64));
    RoundTrip(types.MakePointer(types.MakeFunction({i64}, i64)));
}

TEST(TypeRoundTrip, NamedTypes) {
    auto& types = NTest::TestTypes();
    auto i64 = types.MakeInteger(TIntegerType::I64);
    RoundTrip(types.MakeNamed("Plain"));
    RoundTrip(types.MakeNamed("Alias", i64));
    RoundTrip(types.MakeNamed("Decimal", nullptr, {TGenericArg::ValueArg("38"), TGenericArg::ValueArg("2")}));
    RoundTrip(types.MakeNamed("Box", nullptr, {TGenericArg::TypeArg(i64)}));
    RoundTrip(types.MakeNamed("BoxOf", i64, {TGenericArg::TypeArg(i64), TGenericArg::ValueArg("7")}));
    RoundTrip(types.MakeNamed("Nested", nullptr, {TGenericArg::TypeArg(types.MakeNamed("Inner", nullptr, {TGenericArg::TypeArg(i64)}))}));
    RoundTrip(types.MakeNamed("Neg", nullptr, {TGenericArg::ValueArg("-5")}));
    RoundTrip(types.MakeNamed("sum(x)", nullptr, {TGenericArg::ValueArg("1")}));
}

TEST(TypeRoundTrip, StructFieldNames) {
    auto& types = NTest::TestTypes();
    auto i64 = types.MakeInteger(TIntegerType::I64);
    auto str = types.Make<TStringType>();
    auto decimal = types.MakeNamed("DECIMAL", nullptr, {TGenericArg::ValueArg("38"), TGenericArg::ValueArg("2")});
    EXPECT_EQ(
        RoundTrip(types.MakeStruct({{"n", i64}, {"sum(x)", decimal}, {"a\"b,c", str}})),
        "<struct (n i64) (|sum(x)| <named DECIMAL [38 2]>) (|a\"b,c| string)>");

    const std::vector<std::string> names = {
        "plain", "x1", "a b", " lead", "trail ", "sum(x)", "a\"b,c", "a|b", "a\\b", "a\nb", "a\tb",
        "a\rb", std::string("a\0b", 3), "\x01", "(", ")", "()", "[a]", "<", ">", "<<", "<=", ">=", ">>",
        "<main>", "<a b>", "-", "+", "1abc", "123", "-1", "#t", "nil", "i64", "string", "'q'", ";x",
        "a;b", "\xD0\xB8\xD0\xBC\xD1\x8F", "a.b", "a:b", "=", "|", "\\", "||", "\x7f",
    };
    for (const auto& name : names) {
        SCOPED_TRACE(name);
        RoundTrip(types.MakeStruct({{name, i64}}));
        RoundTrip(types.MakeStruct({{"first", str}, {name, i64}, {name + "_2", str}}));
    }
}

TEST(TypeRoundTrip, NullableDecimalWrapper) {
    auto& types = NTest::TestTypes();
    auto decimal = types.MakeNamed("DECIMAL", nullptr, {TGenericArg::ValueArg("38"), TGenericArg::ValueArg("2")});
    auto nullable = types.MakeNamed("Nullable", nullptr, {TGenericArg::TypeArg(decimal)});
    EXPECT_EQ(RoundTrip(nullable), "<named Nullable [<named DECIMAL [38 2]>]>");
    RoundTrip(types.MakeStruct({{"n", types.MakeInteger(TIntegerType::I64)}, {"sum(x)", nullable}}));
}

TEST(TypeRoundTrip, EmptyFieldNameHasNoTextualForm) {
    auto& types = NTest::TestTypes();
    auto type = types.MakeStruct({{"", types.MakeInteger(TIntegerType::I64)}});
    EXPECT_THROW(NCore::PrintType(type), std::invalid_argument);
}

TEST(TypeRoundTrip, NestedComposites) {
    auto& types = NTest::TestTypes();
    auto i64 = types.MakeInteger(TIntegerType::I64);
    auto inner = types.MakeStruct({{"a b", i64}, {"c\"d", types.MakeVector(i64, 3)}});
    auto named = types.MakeNamed("Row", inner, {TGenericArg::TypeArg(inner)});
    auto outer = types.MakeStruct({{"x|y", types.MakePointer(inner)}, {"z", named}, {"f", types.MakeFunction({inner}, named)}});
    RoundTrip(outer);
    RoundTrip(types.MakeTensor(i64, {2}));
    RoundTrip(types.MakeFuture(outer));
    RoundTrip(types.MakeStruct({}));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

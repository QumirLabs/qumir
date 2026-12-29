#include <gtest/gtest.h>

#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type_factory.h>

#include <sstream>

using namespace NQumir::NAst;

TEST(ParserLib, ParsesAndPrintsType) {
    TTypeFactory types;
    std::istringstream in("<vec i64 3>");
    NCore::TTokenStream tokens(in);
    auto type = NCore::ParseType(tokens, types);
    ASSERT_TRUE(type.has_value());
    EXPECT_EQ(NCore::PrintType(*type), "<vec i64 3>");
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

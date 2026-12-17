#include <gtest/gtest.h>

#include <qumir/error.h>
#include <qumir/i18n/catalog.h>
#include <qumir/i18n/po.h>

#include <list>
#include <string>

using NQumir::EErrorClass;
using NQumir::Msg;
using NQumir::TCatalog;
using NQumir::TError;
using NQumir::TLocation;

// Generated from test/i18n/test.po by qumir_po2cpp.
const TCatalog& TestCatalog();

static_assert(NQumir::CountPlaceholders("a {} b {{}} c {}") == 2);
static_assert(!NQumir::CountPlaceholders("a {0}"));
static_assert(!NQumir::CountPlaceholders("a {:x}"));
static_assert(!NQumir::CountPlaceholders("a }"));

TEST(I18nTest, MessageFormatsArguments) {
    TError error(Msg(EErrorClass::Type, "cannot convert {} to {}", std::string("строка"), 42));
    EXPECT_STREQ(error.what(), "cannot convert строка to 42");
    EXPECT_EQ(error.ToString(), "Error: cannot convert строка to 42\n");

    TError braces(Msg(EErrorClass::Syntax, "braces {{}} around {}", 7));
    EXPECT_STREQ(braces.what(), "braces {} around 7");

    TError braceArg(Msg(EErrorClass::Syntax, "braces {{}} around {}", "{}"));
    EXPECT_STREQ(braceArg.what(), "braces {} around {}");
    EXPECT_EQ(braceArg.ToString(TestCatalog()), "error[syntax]: скобки {} вокруг {}\n");
}

TEST(I18nTest, EnglishToStringUnchanged) {
    TLocation loc{.Line = 3, .Byte = 10, .Column = 4};
    TError classified(loc, Msg(EErrorClass::Name, "unknown name {}", "x"));
    TError plain(loc, std::string("unknown name x"));
    EXPECT_EQ(classified.ToString(), plain.ToString());
    EXPECT_EQ(classified.ToString(), "Error: unknown name x @ Line: 3, Byte: 10, Column: 4\n");
}

TEST(I18nTest, TranslationFound) {
    TLocation loc{.Line = 1, .Byte = 2, .Column = 3};
    TError error(loc, Msg(EErrorClass::Type, "cannot convert {} to {}", "строка", 42));
    EXPECT_EQ(error.ToString(TestCatalog()), "error[type]: нельзя преобразовать строка в 42 @ Line: 1, Byte: 2, Column: 3\n");

    TError braces(Msg(EErrorClass::Syntax, "braces {{}} around {}", 7));
    EXPECT_EQ(braces.ToString(TestCatalog()), "error[syntax]: скобки {} вокруг 7\n");
}

TEST(I18nTest, MissingTranslationKeepsEnglish) {
    EXPECT_EQ(
        TError(Msg(EErrorClass::Limit, "not translated")).ToString(TestCatalog()),
        "error[limit]: not translated\n");
    EXPECT_EQ(
        TError(Msg(EErrorClass::Unsupported, "needs review")).ToString(TestCatalog()),
        "error[unsupported]: needs review\n");
    EXPECT_EQ(
        TError(Msg(EErrorClass::Internal, "absent key {}", 5)).ToString(TestCatalog()),
        "error[internal]: absent key 5\n");
    EXPECT_EQ(
        TError(Msg(EErrorClass::Name, "unknown name {}", "x")).ToString(TCatalog()),
        "error[name]: unknown name x\n");
}

TEST(I18nTest, PlainErrorHasNoClass) {
    TError error(TLocation{.Line = 1}, std::string("старое сообщение"));
    EXPECT_FALSE(error.GetClass());
    EXPECT_EQ(error.ToString(TestCatalog()), error.ToString());
}

TEST(I18nTest, ClassKeptAndInheritedFromOneChild) {
    TError child(TLocation{.Line = 2}, Msg(EErrorClass::Name, "unknown name {}", "x"));
    EXPECT_EQ(child.GetClass(), EErrorClass::Name);

    TError wrapped(TLocation{.Line = 1}, child);
    EXPECT_EQ(wrapped.GetClass(), EErrorClass::Name);
    EXPECT_EQ(wrapped.ToString(TestCatalog()), "error[name]: неизвестное имя x @ Line: 2, Byte: 0, Column: 0\n");

    TError single(TLocation{.Line = 1}, std::list<TError>{child});
    EXPECT_EQ(single.GetClass(), EErrorClass::Name);

    TError other(Msg(EErrorClass::Type, "cannot convert {} to {}", 1, 2));
    TError several(TLocation{.Line = 1}, std::list<TError>{child, other});
    EXPECT_FALSE(several.GetClass());
}

TEST(I18nTest, ErrorClassNames) {
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Syntax), "syntax");
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Name), "name");
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Type), "type");
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Unsupported), "unsupported");
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Limit), "limit");
    EXPECT_EQ(NQumir::ErrorClassName(EErrorClass::Internal), "internal");
}

TEST(I18nTest, GeneratedCatalog) {
    const auto& catalog = TestCatalog();
    EXPECT_EQ(catalog.Translate("unknown name {}"), "неизвестное имя {}");
    EXPECT_EQ(catalog.Translate("cannot convert {} to {}"), "нельзя преобразовать {} в {}");
    EXPECT_EQ(
        catalog.Translate("quote \" backslash \\ newline \n tab \t"),
        "кавычка \" черта \\ строка \n табуляция \t");
    EXPECT_EQ(catalog.Translate(""), "");
}

TEST(I18nTest, ParsePoSortsAndSkips) {
    auto entries = NQumir::ParsePo(
        "msgid \"\"\n"
        "msgstr \"Language: ru\\n\"\n"
        "\n"
        "msgid \"b\"\n"
        "msgstr \"\"\n"
        "\"2\"\r\n"
        "msgid \"c\"\n"
        "msgstr \"\"\n"
        "#, c-format, fuzzy\n"
        "msgid \"d\"\n"
        "msgstr \"4\"\n"
        "  msgid   \"a\"  \n"
        "msgstr \"1\"\n"
        "#, fuzzy\n"
        "#~ msgid \"e\"\n"
        "#~ msgstr \"5\"\n"
        "msgid \"f\"\n"
        "msgstr \"6\"\n"
        "#, fuzzy\n"
        "\n"
        "msgid \"g\"\n"
        "msgstr \"7\"");
    ASSERT_TRUE(entries) << entries.error().Line << ": " << entries.error().Message;
    ASSERT_EQ(entries->size(), 4u);
    EXPECT_EQ((*entries)[0].Id, "a");
    EXPECT_EQ((*entries)[0].Text, "1");
    EXPECT_EQ((*entries)[1].Id, "b");
    EXPECT_EQ((*entries)[1].Text, "2");
    EXPECT_EQ((*entries)[2].Id, "f");
    EXPECT_EQ((*entries)[2].Text, "6");
    EXPECT_EQ((*entries)[3].Id, "g");
    EXPECT_EQ((*entries)[3].Text, "7");
}

TEST(I18nTest, ParsePoRejectsMalformedInput) {
    struct TCase {
        const char* Text;
        int Line;
    };
    const TCase cases[] = {
        {"msgid \"a\"\n", 1},
        {"msgid \"a\"\nmsgid \"b\"\nmsgstr \"c\"\n", 2},
        {"msgstr \"a\"\n", 1},
        {"msgid \"a\"\nmsgstr \"b\"\nmsgstr \"c\"\n", 3},
        {"\"a\"\n", 1},
        {"msgid \"a\"\nmsgstr \"b\"\n\n\"c\"\n", 4},
        {"msgid \"a\nmsgstr \"b\"\n", 1},
        {"msgid \"a\\\"\nmsgstr \"b\"\n", 1},
        {"msgid \"a\\x\"\nmsgstr \"b\"\n", 1},
        {"msgid \"a\" b\nmsgstr \"b\"\n", 1},
        {"msgid a\nmsgstr \"b\"\n", 1},
        {"msgctxt \"c\"\nmsgid \"a\"\nmsgstr \"b\"\n", 1},
        {"msgid \"a\"\nmsgid_plural \"as\"\nmsgstr[0] \"b\"\n", 2},
        {"msgid \"a\"\nmsgstr[0] \"b\"\n", 2},
        {"garbage\n", 1},
        {"msgid \"a\"\nmsgstr \"b\"\nmsgid \"a\"\nmsgstr \"c\"\n", 3},
        {"msgid \"a {}\"\nmsgstr \"b\"\n", 2},
        {"msgid \"a {}\"\nmsgstr \"b {} {}\"\n", 2},
        {"msgid \"a {}\"\nmsgstr \"b {0}\"\n", 2},
        {"msgid \"a {:x}\"\nmsgstr \"\"\n", 1},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.Text);
        auto entries = NQumir::ParsePo(c.Text);
        ASSERT_FALSE(entries);
        EXPECT_EQ(entries.error().Line, c.Line);
        EXPECT_FALSE(entries.error().Message.empty());
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

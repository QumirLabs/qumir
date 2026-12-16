#include "po.h"

#include "catalog.h"

#include <algorithm>
#include <format>

namespace NQumir {

namespace {

struct TParsedEntry {
    std::string Id;
    std::string Text;
    int Line = 0;
    int TextLine = 0;
    bool Fuzzy = false;
};

std::string_view Trim(std::string_view text) {
    auto begin = text.find_first_not_of(" \t\r");
    if (begin == std::string_view::npos) {
        return {};
    }
    return text.substr(begin, text.find_last_not_of(" \t\r") - begin + 1);
}

// Poedit marks translations that need review as fuzzy; msgfmt leaves them out too.
bool HasFuzzyFlag(std::string_view flags) {
    while (true) {
        auto comma = flags.find(',');
        if (Trim(flags.substr(0, comma)) == "fuzzy") {
            return true;
        }
        if (comma == std::string_view::npos) {
            return false;
        }
        flags.remove_prefix(comma + 1);
    }
}

std::expected<std::string, std::string> ParseQuoted(std::string_view text) {
    if (text.empty() || text.front() != '"') {
        return std::unexpected("expected a quoted string");
    }
    std::string result;
    size_t i = 1;
    while (i < text.size() && text[i] != '"') {
        char ch = text[i++];
        if (ch != '\\') {
            result += ch;
            continue;
        }
        if (i == text.size()) {
            break;
        }
        switch (text[i++]) {
            case '"':
                result += '"';
                break;
            case '\\':
                result += '\\';
                break;
            case 'n':
                result += '\n';
                break;
            case 't':
                result += '\t';
                break;
            default:
                return std::unexpected(std::format("unsupported escape \\{}", text[i - 1]));
        }
    }
    if (i == text.size()) {
        return std::unexpected("unterminated string");
    }
    if (!Trim(text.substr(i + 1)).empty()) {
        return std::unexpected("text after the closing quote");
    }
    return result;
}

std::unexpected<TPoError> Fail(int line, std::string message) {
    return std::unexpected(TPoError{.Line = line, .Message = std::move(message)});
}

} // namespace

std::expected<std::vector<TPoEntry>, TPoError> ParsePo(std::string_view text) {
    enum class EField {
        None,
        Id,
        Text,
    };

    std::vector<TParsedEntry> entries;
    EField field = EField::None;
    bool fuzzy = false;
    int lineNo = 0;
    while (!text.empty()) {
        auto newline = text.find('\n');
        auto line = Trim(text.substr(0, newline));
        text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
        ++lineNo;

        if (line.empty() || line.front() == '#') {
            field = EField::None;
            if (line.empty() || line.starts_with("#~")) {
                // A flag belongs to the entry right after it, not across a blank line or an obsolete block.
                fuzzy = false;
            } else if (line.starts_with("#,") && HasFuzzyFlag(line.substr(2))) {
                fuzzy = true;
            }
            continue;
        }
        if (line.front() == '"') {
            if (field == EField::None) {
                return Fail(lineNo, "a string continues neither msgid nor msgstr");
            }
            auto value = ParseQuoted(line);
            if (!value) {
                return Fail(lineNo, value.error());
            }
            auto& entry = entries.back();
            (field == EField::Id ? entry.Id : entry.Text) += *value;
            continue;
        }

        auto keyword = line.substr(0, line.find_first_of(" \t"));
        if (keyword != "msgid" && keyword != "msgstr") {
            return Fail(lineNo, std::format("unsupported keyword {}", keyword));
        }
        auto value = ParseQuoted(Trim(line.substr(keyword.size())));
        if (!value) {
            return Fail(lineNo, value.error());
        }
        if (keyword == "msgid") {
            if (!entries.empty() && entries.back().TextLine == 0) {
                return Fail(lineNo, "msgid follows a msgid without msgstr");
            }
            entries.push_back({.Id = std::move(*value), .Line = lineNo, .Fuzzy = fuzzy});
            fuzzy = false;
            field = EField::Id;
        } else {
            if (entries.empty() || entries.back().TextLine != 0) {
                return Fail(lineNo, "msgstr without msgid");
            }
            entries.back().Text = std::move(*value);
            entries.back().TextLine = lineNo;
            field = EField::Text;
        }
    }
    if (!entries.empty() && entries.back().TextLine == 0) {
        return Fail(entries.back().Line, "msgid without msgstr");
    }

    std::ranges::stable_sort(entries, {}, &TParsedEntry::Id);
    auto duplicate = std::ranges::adjacent_find(entries, {}, &TParsedEntry::Id);
    if (duplicate != entries.end()) {
        return Fail(std::next(duplicate)->Line, "duplicate msgid");
    }

    std::vector<TPoEntry> result;
    for (auto& entry : entries) {
        // The header entry has an empty msgid.
        if (entry.Id.empty()) {
            continue;
        }
        auto placeholders = CountPlaceholders(entry.Id);
        if (!placeholders) {
            return Fail(entry.Line, "msgid may use only {} placeholders and {{ }} braces");
        }
        if (entry.Text.empty() || entry.Fuzzy) {
            continue;
        }
        if (CountPlaceholders(entry.Text) != placeholders) {
            return Fail(entry.TextLine, std::format("msgstr and msgid must have the same {{}} placeholders (msgid has {})", *placeholders));
        }
        result.push_back({.Id = std::move(entry.Id), .Text = std::move(entry.Text)});
    }
    return result;
}

} // namespace NQumir

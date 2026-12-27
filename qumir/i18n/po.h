#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace NQumir {

struct TPoEntry {
    std::string Id;
    std::string Text;
};

struct TPoError {
    int Line = 0;
    std::string Message;
};

// Reads the gettext subset the catalogs use: comments, msgid, msgstr and continuation lines.
// Returns the translated entries sorted by Id; the header, empty and fuzzy msgstr are left out.
std::expected<std::vector<TPoEntry>, TPoError> ParsePo(std::string_view text);

} // namespace NQumir

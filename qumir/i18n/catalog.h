#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

namespace NQumir {

// Messages use only plain {} placeholders, {{ and }} are literal braces.
// Calls onChar for every literal character and onPlaceholder for every {};
// returns false for any other use of braces. Counting and substitution share it.
template <class TOnChar, class TOnPlaceholder>
constexpr bool ScanPlaceholders(std::string_view text, TOnChar onChar, TOnPlaceholder onPlaceholder) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '{' && text[i] != '}') {
            onChar(text[i]);
            continue;
        }
        if (i + 1 >= text.size()) {
            return false;
        }
        if (text[i] == '{' && text[i + 1] == '}') {
            onPlaceholder();
        } else if (text[i + 1] == text[i]) {
            onChar(text[i]);
        } else {
            return false;
        }
        ++i;
    }
    return true;
}

// Returns the number of placeholders, or nullopt for any other use of braces.
constexpr std::optional<size_t> CountPlaceholders(std::string_view text) {
    size_t count = 0;
    if (!ScanPlaceholders(text, [](char) {}, [&] { ++count; })) {
        return std::nullopt;
    }
    return count;
}

struct TCatalogEntry {
    std::string_view Id;
    std::string_view Text;
};

// Translations of English message keys, generated from a .po file at build time.
// An empty catalog keeps the English text.
class TCatalog {
public:
    constexpr TCatalog() = default;

    // The entries must be sorted by Id.
    constexpr explicit TCatalog(std::span<const TCatalogEntry> entries)
        : Entries_(entries)
    {}

    // The translation of the key, or the key itself when there is none.
    std::string_view Translate(std::string_view key) const;

private:
    std::span<const TCatalogEntry> Entries_;
};

// Built from qumir/i18n/ru.po.
const TCatalog& RussianCatalog();

} // namespace NQumir

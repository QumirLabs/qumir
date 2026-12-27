#include "catalog.h"

#include <algorithm>

namespace NQumir {

std::string_view TCatalog::Translate(std::string_view key) const {
    auto it = std::ranges::lower_bound(Entries_, key, {}, &TCatalogEntry::Id);
    if (it != Entries_.end() && it->Id == key) {
        return it->Text;
    }
    return key;
}

} // namespace NQumir

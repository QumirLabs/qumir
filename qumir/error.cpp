#include "error.h"

#include <stdexcept>

namespace NQumir {

namespace {

constexpr std::string_view Marker = "1cf70ac2653a15eb655c221f466e9c2a";
std::string Signature;

// Keys are checked at compile time and translations by qumir_po2cpp, so args match the placeholders.
std::string FillPlaceholders(std::string_view text, const std::vector<std::string>& args) {
    std::string result;
    size_t next = 0;
    ScanPlaceholders(text, [&](char c) { result += c; }, [&] { result += args[next++]; });
    return result;
}

} // namespace

std::string_view ErrorClassName(EErrorClass cls) {
    switch (cls) {
        case EErrorClass::Syntax:
            return "syntax";
        case EErrorClass::Name:
            return "name";
        case EErrorClass::Type:
            return "type";
        case EErrorClass::Unsupported:
            return "unsupported";
        case EErrorClass::Limit:
            return "limit";
        case EErrorClass::Internal:
            return "internal";
    }
    throw std::runtime_error("unknown error class");
}

void SignErrorsIfMarked(std::string_view source, std::string signature) {
    if (source.find(Marker) != std::string_view::npos) {
        Signature = std::move(signature);
    }
}

TError::TError(TErrorMessage message)
    : Msg(FillPlaceholders(message.Key, message.Args))
    , Class(message.Class)
    , Key(message.Key)
    , Args(std::move(message.Args))
{}

TError::TError(TLocation loc, TErrorMessage message)
    : TError(std::move(message))
{
    Location = loc;
}

std::string TError::ToString() const {
    return ToString(0, nullptr);
}

std::string TError::ToString(const TCatalog& catalog) const {
    return ToString(0, &catalog);
}

std::string TError::ToString(int indent, const TCatalog* catalog) const {
    std::string result;
    if (!Msg.empty()) {
        if (catalog && Class) {
            result += std::format("error[{}]: ", ErrorClassName(*Class));
            result += FillPlaceholders(catalog->Translate(Key), Args);
        } else {
            result += "Error: " + Msg;
        }
        if (!Signature.empty()) {
            result += " (" + Signature + ")";
        }
        if (Location) {
            result += " @ " + Location->ToString();
        }
        result += "\n";
    }
    for (const auto& child : Children) {
        result += child.ToString(indent + 2, catalog);
    }
    return result;
}

} // namespace NQumir

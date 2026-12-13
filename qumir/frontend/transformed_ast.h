#pragma once

#include <qumir/parser/ast.h>
#include <qumir/semantics/name_resolution/name_resolver.h>

#include <iosfwd>
#include <string_view>

namespace NQumir {
namespace NFrontend {

// Goes up with every change of what PrintTransformedAst prints, so that a reader can refuse a format it does not know.
constexpr int TransformedAstVersion = 1;

// The transformed program as qumirc --transformed-ast prints it for tools (docs/arch/core-lang.md):
// a header with the version and `commit`, a type on every literal and `var`, distinct names for the
// variables of a function, and the declarations of source modules that the compiled program keeps.
void PrintTransformedAst(
    std::ostream& out,
    const NAst::TExprPtr& program,
    const NSemantics::TNameResolver& resolver,
    std::string_view commit);

} // namespace NFrontend
} // namespace NQumir

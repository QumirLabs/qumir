#include "transformed_ast.h"

#include <qumir/frontend/compose.h>
#include <qumir/parser/core/printer.h>

#include <ostream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace NQumir {
namespace NFrontend {

using namespace NAst;

namespace {

// Resolves names by Lookup in the scope of the enclosing block, as the type annotation and
// the lowering do, so a variable is told from a function or another variable of its name.
class TNameWalk {
public:
    explicit TNameWalk(const NSemantics::TNameResolver& resolver)
        : Resolver_(resolver)
    {}

    // The names that `stmt` uses and that are no variables of a function: functions, globals, builtins.
    std::unordered_set<std::string> GlobalsOf(const TExprPtr& stmt) {
        std::unordered_set<std::string> globals;
        Globals_ = &globals;
        Walk(stmt.Get(), -1);
        Globals_ = nullptr;
        return globals;
    }

    // The variables of each function, by symbol, in the order in which they first occur.
    std::vector<std::vector<int32_t>> Functions;
    std::unordered_map<int32_t, std::string> SourceNames;
    // Every node that declares, reads or assigns a variable, with its symbol.
    std::vector<std::pair<const TExpr*, int32_t>> Uses;

private:
    void Name(const TExpr* node, const std::string& name, int32_t scope) {
        auto symbol = scope >= 0
            ? Resolver_.Lookup(name, NSemantics::TScopeId{scope})
            : std::nullopt;
        if (!symbol || FunScope_ < 0 || symbol->FuncScopeId != FunScope_) {
            Globals_->insert(name);
            return;
        }
        if (SourceNames.emplace(symbol->Id, name).second) {
            Functions[Function_].push_back(symbol->Id);
        }
        Uses.emplace_back(node, symbol->Id);
    }

    void Walk(TExpr* node, int32_t scope) {
        if (!node) {
            return;
        }
        if (auto fun = TMaybeNode<TFunDecl>(node)) {
            WalkFunction(*fun.Cast());
            return;
        }
        if (auto block = TMaybeNode<TBlockExpr>(node)) {
            if (block.Cast()->Scope >= 0) {
                scope = block.Cast()->Scope;
            }
        } else if (auto ident = TMaybeNode<TIdentExpr>(node)) {
            Name(node, ident.Cast()->Name, scope);
        } else if (auto assign = TMaybeNode<TAssignExpr>(node)) {
            Name(node, assign.Cast()->Name, scope);
        } else if (auto store = TMaybeNode<TArrayAssignExpr>(node)) {
            Name(node, store.Cast()->Name, scope);
        } else if (auto loop = TMaybeNode<TForStmtExpr>(node)) {
            Name(node, loop.Cast()->VarName, scope);
        } else if (auto var = TMaybeNode<TVarStmt>(node)) {
            Name(node, var.Cast()->Name, scope);
        }
        for (const auto& child : node->Children()) {
            Walk(child.Get(), scope);
        }
    }

    void WalkFunction(TFunDecl& fun) {
        auto saved = std::tuple{Function_, FunScope_};
        Function_ = Functions.size();
        FunScope_ = fun.Scope;
        Functions.emplace_back();
        // Parameters are no children of the function.
        for (const auto& param : fun.Params) {
            Walk(param.Get(), fun.Scope);
        }
        Walk(fun.BodyExpr().Get(), fun.Scope);
        if (fun.LastAssert()) {
            // The resolver reads `expect_after` in the scope of the body.
            Walk(fun.LastAssert().Get(), fun.Body()->Scope);
        }
        std::tie(Function_, FunScope_) = saved;
    }

    const NSemantics::TNameResolver& Resolver_;
    std::unordered_set<std::string>* Globals_ = nullptr;
    size_t Function_ = 0;
    int32_t FunScope_ = -1;
};

// What a top-level statement declares or, as an assignment to a global, initializes.
void DeclaredNames(const TExprPtr& stmt, std::vector<std::string>& names) {
    if (auto fun = TMaybeNode<TFunDecl>(stmt)) {
        names.push_back(fun.Cast()->Name);
    } else if (auto var = TMaybeNode<TVarStmt>(stmt)) {
        names.push_back(var.Cast()->Name);
    } else if (auto assign = TMaybeNode<TAssignExpr>(stmt)) {
        names.push_back(assign.Cast()->Name);
    } else if (auto store = TMaybeNode<TArrayAssignExpr>(stmt)) {
        names.push_back(store.Cast()->Name);
    } else if (auto vars = TMaybeNode<TVarsBlockExpr>(stmt)) {
        for (const auto& var : vars.Cast()->Vars) {
            DeclaredNames(var, names);
        }
    }
}

} // namespace

void PrintTransformedAst(
    std::ostream& out,
    const TExprPtr& program,
    const NSemantics::TNameResolver& resolver,
    std::string_view commit)
{
    auto block = TMaybeNode<TBlockExpr>(program);
    const std::vector<TExprPtr> single{program};
    const auto& stmts = block ? block.Cast()->Stmts : single;

    // The module functions that the lowering keeps, so the dump is the compiled program.
    const auto unreachable = UnreachableModuleFunctions(program, {}, /*transformed=*/true);
    TNameWalk walk(resolver);
    // No variable takes the name of a function, a global or a builtin of the printed program.
    std::unordered_set<std::string> reserved;
    std::vector<TExprPtr> printed;
    for (const auto& stmt : stmts) {
        if (unreachable.contains(stmt.Get())) {
            continue;
        }
        printed.push_back(stmt);
        reserved.merge(walk.GlobalsOf(stmt));
        std::vector<std::string> names;
        DeclaredNames(stmt, names);
        reserved.insert(names.begin(), names.end());
    }

    // Variables of one function get distinct names: the source name, else the first free name_N.
    std::unordered_map<int32_t, std::string> renamed;
    for (const auto& vars : walk.Functions) {
        std::unordered_set<std::string> source;
        for (auto symbol : vars) {
            source.insert(walk.SourceNames.at(symbol));
        }
        std::unordered_set<std::string> taken;
        for (auto symbol : vars) {
            const auto& name = walk.SourceNames.at(symbol);
            auto unique = name;
            if (reserved.contains(unique) || taken.contains(unique)) {
                for (int k = 1; ; ++k) {
                    unique = name + "_" + std::to_string(k);
                    if (!reserved.contains(unique) && !taken.contains(unique) && !source.contains(unique)) {
                        break;
                    }
                }
                renamed.emplace(symbol, unique);
            }
            taken.insert(unique);
        }
    }
    std::unordered_map<const TExpr*, std::string> names;
    for (const auto& [node, symbol] : walk.Uses) {
        if (auto it = renamed.find(symbol); it != renamed.end()) {
            names.emplace(node, it->second);
        }
    }

    TExprPtr root = program;
    if (block) {
        root = MakeIntrusive<TBlockExpr>(program->Location, std::move(printed));
    }
    out << ";; transformed-ast " << TransformedAstVersion << " qumir " << commit << '\n';
    // Module declarations are printed as part of the program, so its `use` of them is not.
    NCore::PrintAst(out, root, {
        .TypeMode = NCore::ETypePrintMode::Binders,
        .HideResolvedOrigins = false,
        .Names = &names,
    });
    out << '\n';
}

} // namespace NFrontend
} // namespace NQumir

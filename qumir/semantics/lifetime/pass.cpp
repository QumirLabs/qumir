#include "pass.h"

#include <string_view>

namespace NQumir {
namespace NSemantics {
namespace {

using namespace NAst;

enum class EValueOwnership {
    NotApplicable,
    Borrowed,
    Owned,
    Literal,
};

TTypePtr ValueType(TTypePtr type) {
    while (true) {
        if (auto reference = TMaybeType<TReferenceType>(type)) {
            type = reference.Cast()->ReferencedType;
        } else if (auto named = TMaybeType<TNamedType>(type)) {
            type = named.Cast()->UnderlyingType();
        } else {
            return type;
        }
    }
}

bool IsString(const TTypePtr& type) {
    return static_cast<bool>(TMaybeType<TStringType>(ValueType(type)));
}

TMaybeType<TArrayType> AsArray(const TTypePtr& type) {
    return TMaybeType<TArrayType>(ValueType(type));
}

bool IsStringArray(const TTypePtr& type) {
    auto array = AsArray(type);
    return array && IsString(array.Cast()->ElementType);
}

TExprPtr Integer(TTypeFactory& types, const TLocation& location, int64_t value) {
    auto result = MakeIntrusive<TNumberExpr>(location, value, types);
    result->Type = types.MakeInteger();
    return result;
}

TExprPtr Binary(
    TTypeFactory& types,
    const TLocation& location,
    TOperator op,
    const TExprPtr& left,
    const TExprPtr& right)
{
    auto result = MakeIntrusive<TBinaryExpr>(
        location,
        op,
        left,
        right);
    result->Type = types.MakeInteger();
    return result;
}

// In elements, not bytes: the width of an element belongs to the target.
TExprPtr ArrayAllocationSize(TTypeFactory& types, const TVarStmt& variable) {
    TExprPtr elements = Integer(types, variable.Location, 1);
    for (const auto& [lower, upper] : variable.Bounds()) {
        auto dimension = Binary(types,
            variable.Location,
            '+',
            Binary(types, variable.Location, '-', upper, lower),
            Integer(types, variable.Location, 1));
        elements = Binary(types,
            variable.Location,
            '*',
            std::move(elements),
            std::move(dimension));
    }
    return elements;
}

bool IsReusableArrayBound(const TExprPtr& expr) {
    return TMaybeNode<TNumberExpr>(expr) || TMaybeNode<TIdentExpr>(expr);
}

bool IsLifetimeNode(const TExprPtr& expr) {
    return TMaybeNode<TRetainExpr>(expr)
        || TMaybeNode<TOwnLiteralExpr>(expr)
        || TMaybeNode<TMoveExpr>(expr)
        || TMaybeNode<TBorrowExpr>(expr)
        || TMaybeNode<TDestroyExpr>(expr)
        || TMaybeNode<TReplaceExpr>(expr)
        || TMaybeNode<TCleanupExitExpr>(expr)
        || TMaybeNode<TGlobalCleanupExpr>(expr);
}

bool ContainsLifetimeNode(const TExprPtr& expr) {
    if (IsLifetimeNode(expr)) {
        return true;
    }
    for (const auto& child : expr->Children()) {
        if (child && ContainsLifetimeNode(child)) {
            return true;
        }
    }
    return false;
}

bool IsSynthetic(std::string_view name) {
    return name.starts_with("__lifetime_");
}

std::expected<EValueOwnership, TError> ClassifyOwnership(const TExprPtr& expr) {
    if (!expr || !IsString(expr->Type)) {
        return EValueOwnership::NotApplicable;
    }
    if (TMaybeNode<TStringLiteralExpr>(expr)) {
        return EValueOwnership::Literal;
    }
    if (TMaybeNode<TIdentExpr>(expr)
        || TMaybeNode<TIndexExpr>(expr)
        || TMaybeNode<TMultiIndexExpr>(expr)
        || TMaybeNode<TFieldAccessExpr>(expr)
        || TMaybeNode<TBorrowExpr>(expr))
    {
        return EValueOwnership::Borrowed;
    }
    if (TMaybeNode<TCallExpr>(expr)
        || TMaybeNode<TAwaitExpr>(expr)
        || TMaybeNode<TRetainExpr>(expr)
        || TMaybeNode<TOwnLiteralExpr>(expr)
        || TMaybeNode<TMoveExpr>(expr))
    {
        return EValueOwnership::Owned;
    }
    if (auto block = TMaybeNode<TBlockExpr>(expr)) {
        if (block.Cast()->Stmts.empty()) {
            return EValueOwnership::NotApplicable;
        }
        return ClassifyOwnership(block.Cast()->Stmts.back());
    }
    return std::unexpected(TError(
        expr->Location,
        "Cannot determine ownership of string expression '"
            + expr->Kind.ToString() + "'."));
}

std::expected<TExprPtr, TError> RequireOwned(const TExprPtr& value) {
    auto ownership = ClassifyOwnership(value);
    if (!ownership) {
        return std::unexpected(ownership.error());
    }
    auto loc = value->Location;
    switch (*ownership) {
    case EValueOwnership::Literal:
        return MakeIntrusive<TOwnLiteralExpr>(loc, value);
    case EValueOwnership::Borrowed:
        return MakeIntrusive<TRetainExpr>(
            loc,
            MakeIntrusive<TBorrowExpr>(loc, value));
    case EValueOwnership::Owned:
        return MakeIntrusive<TMoveExpr>(loc, value);
    case EValueOwnership::NotApplicable:
        return std::unexpected(TError(
            loc,
            "Owned string value was required for a non-string expression."));
    }
    return std::unexpected(TError(loc, "Unknown string ownership."));
}

TExprPtr MakeNullString(TTypeFactory& types, const TLocation& location, const TTypePtr& type) {
    auto zero = MakeIntrusive<TNumberExpr>(location, int64_t{0}, types);
    zero->Type = types.MakeInteger();
    return MakeIntrusive<TBitcastExpr>(location, std::move(zero), type);
}

bool IsNullString(const TExprPtr& expr) {
    if (auto number = TMaybeNode<TNumberExpr>(expr)) {
        return IsString(number.Cast()->Type)
            && !number.Cast()->IsFloat()
            && number.Cast()->IntValue == 0;
    }
    auto bitcast = TMaybeNode<TBitcastExpr>(expr);
    if (!bitcast || !IsString(bitcast.Cast()->Type)) {
        return false;
    }
    auto number = TMaybeNode<TNumberExpr>(bitcast.Cast()->Operand);
    return number && !number.Cast()->IsFloat() && number.Cast()->IntValue == 0;
}

class TLifetimeRewriter {
public:
    TLifetimeRewriter(
        TNameResolver& context,
        TSyntheticNameGenerator& syntheticNames)
        : Context_(context)
        , SyntheticNames_(syntheticNames)
    {}

    std::expected<bool, TError> Rewrite(TExprPtr& root) {
        if (auto block = TMaybeNode<TBlockExpr>(root)) {
            size_t globalCleanupCount = 0;
            for (const auto& statement : block.Cast()->Stmts) {
                if (TMaybeNode<TGlobalCleanupExpr>(statement)) {
                    ++globalCleanupCount;
                }
            }
            if (globalCleanupCount > 1) {
                return std::unexpected(TError(
                    root->Location,
                    "Only one global cleanup node is allowed."));
            }
        }
        // Serialized core AST can re-enter the final pipeline. Any lifetime
        // node is a completion marker: the pass must never rewrite it twice.
        if (ContainsLifetimeNode(root)) {
            return false;
        }
        auto result = RewriteExpr(root, TScopeId{0}, false);
        if (!result) {
            return result;
        }
        if (GlobalLocals_.empty()) {
            return result;
        }
        auto block = TMaybeNode<TBlockExpr>(root);
        if (!block) {
            return std::unexpected(TError(
                root->Location,
                "Lifetime pass requires a root block for global cleanup."));
        }
        std::vector<TExprPtr> cleanups;
        cleanups.reserve(GlobalLocals_.size());
        for (auto local = GlobalLocals_.rbegin();
             local != GlobalLocals_.rend();
             ++local)
        {
            cleanups.push_back(MakeDestroy(*local));
        }
        block.Cast()->Stmts.push_back(MakeIntrusive<TGlobalCleanupExpr>(
            root->Location,
            std::move(cleanups), Context_.Types()));
        return true;
    }

private:
    struct TLocal {
        TLocation Location;
        std::string Name;
        TTypePtr Type = nullptr;
        std::optional<std::string> AuxName;
    };

    struct TLifetimeScope {
        std::vector<TLocal> Locals;
    };

    TExprPtr MakeDestroy(const TLocal& local) const {
        auto value = MakeIntrusive<TIdentExpr>(local.Location, local.Name);
        value->Type = local.Type;
        TExprPtr aux;
        if (local.AuxName) {
            aux = MakeIntrusive<TIdentExpr>(local.Location, *local.AuxName);
            aux->Type = Context_.Types().MakeInteger();
        }
        return MakeIntrusive<TDestroyExpr>(
            local.Location,
            std::move(value), Context_.Types(),
            std::move(aux));
    }

    // Builds cleanup actions for active scopes in lexical LIFO order.
    std::vector<TExprPtr> MakeCleanups(size_t firstScope) const {
        std::vector<TExprPtr> cleanups;
        for (size_t scopeIndex = Scopes_.size(); scopeIndex-- > firstScope; ) {
            const auto& locals = Scopes_[scopeIndex].Locals;
            for (auto local = locals.rbegin(); local != locals.rend(); ++local) {
                cleanups.push_back(MakeDestroy(*local));
            }
        }
        return cleanups;
    }

    // Detects exits after which the current lexical block cannot fall through.
    bool AlwaysExits(const TExprPtr& expr) const {
        if (TMaybeNode<TCleanupExitExpr>(expr)) {
            return true;
        }
        if (auto block = TMaybeNode<TBlockExpr>(expr)) {
            for (const auto& statement : block.Cast()->Stmts) {
                if (AlwaysExits(statement)) {
                    return true;
                }
            }
            return false;
        }
        if (auto branch = TMaybeNode<TIfExpr>(expr)) {
            return branch.Cast()->Else()
                && AlwaysExits(branch.Cast()->Then())
                && AlwaysExits(branch.Cast()->Else());
        }
        return false;
    }

    // Converts a source return into a value-preserving structured cleanup exit.
    std::expected<bool, TError> RewriteReturn(
        TExprPtr& expr,
        TReturnExpr* returnExpr,
        TScopeId scopeId)
    {
        if (!FunctionBoundary_) {
            return std::unexpected(TError(returnExpr->Location, "`return` outside function."));
        }
        if (returnExpr->Value) {
            auto rewritten = RewriteExpr(returnExpr->Value, scopeId, true);
            if (!rewritten) {
                return std::unexpected(rewritten.error());
            }
        }

        auto cleanups = MakeCleanups(*FunctionBoundary_);
        TExprPtr value = std::move(returnExpr->Value);
        if (value && IsString(value->Type)) {
            auto owned = RequireOwned(std::move(value));
            if (!owned) {
                return std::unexpected(owned.error());
            }
            const auto resultName = SyntheticNames_.Next();
            auto result = MakeIntrusive<TVarStmt>(
                returnExpr->Location,
                resultName,
                Context_.Types().Make<TStringType>());
            result->Init() = std::move(owned.value());
            auto resultValue = MakeIntrusive<TIdentExpr>(
                returnExpr->Location,
                resultName);
            resultValue->Type = result->Type;
            auto exit = MakeIntrusive<TCleanupExitExpr>(
                returnExpr->Location,
                ECleanupExitKind::Return,
                MakeIntrusive<TMoveExpr>(
                    returnExpr->Location,
                    std::move(resultValue)),
                std::move(cleanups), Context_.Types());
            auto wrapper = MakeIntrusive<TBlockExpr>(
                returnExpr->Location,
                std::vector<TExprPtr>{std::move(result), std::move(exit)});
            wrapper->Type = Context_.Types().Make<TVoidType>();
            expr = std::move(wrapper);
            return true;
        }

        expr = MakeIntrusive<TCleanupExitExpr>(
            returnExpr->Location,
            ECleanupExitKind::Return,
            std::move(value),
            std::move(cleanups), Context_.Types());
        return true;
    }

    // Converts break/continue into an exit carrying only iteration-local cleanup.
    std::expected<bool, TError> RewriteLoopExit(
        TExprPtr& expr,
        ECleanupExitKind kind)
    {
        if (LoopBoundaries_.empty()) {
            return std::unexpected(TError(expr->Location, "Loop exit outside loop."));
        }
        expr = MakeIntrusive<TCleanupExitExpr>(
            expr->Location,
            kind,
            nullptr,
            MakeCleanups(LoopBoundaries_.back()), Context_.Types());
        return true;
    }

    // Rewrites loop operands normally and gives its body an iteration boundary.
    std::expected<bool, TError> RewriteLoop(
        std::vector<TExprPtr*> operands,
        TExprPtr& body,
        TScopeId scopeId)
    {
        bool changed = false;
        for (auto* operand : operands) {
            auto result = RewriteExpr(*operand, scopeId, true);
            if (!result) {
                return std::unexpected(result.error());
            }
            changed = result.value() || changed;
        }
        LoopBoundaries_.push_back(Scopes_.size());
        auto result = RewriteExpr(body, scopeId, false);
        LoopBoundaries_.pop_back();
        if (!result) {
            return std::unexpected(result.error());
        }
        return result.value() || changed;
    }

    std::expected<bool, TError> RewriteBlock(
        TBlockExpr* block,
        TScopeId parentScope,
        bool resultUsed)
    {
        auto scopeId = block->Scope >= 0
            ? TScopeId{block->Scope}
            : parentScope;
        Scopes_.push_back({});
        bool changed = false;
        std::vector<TExprPtr> statements;
        statements.reserve(block->Stmts.size());
        for (size_t statementIndex = 0;
             statementIndex < block->Stmts.size();
             ++statementIndex)
        {
            auto& statement = block->Stmts[statementIndex];
            const bool statementResultUsed = resultUsed
                && statementIndex + 1 == block->Stmts.size();
            if (auto variable = TMaybeNode<TVarStmt>(statement);
                variable && IsSynthetic(variable.Cast()->Name))
            {
                if (variable.Cast()->Init()) {
                    auto result = RewriteExpr(
                        variable.Cast()->Init(),
                        scopeId,
                        true);
                    if (!result) {
                        return std::unexpected(result.error());
                    }
                    changed = result.value() || changed;
                }
                statements.push_back(statement);
                continue;
            }
            if (auto variable = TMaybeNode<TVarStmt>(statement);
                variable && AsArray(variable.Cast()->Type))
            {
                for (auto [lower, upper] : variable.Cast()->Bounds()) {
                    for (auto* bound : {&lower, &upper}) {
                        auto result = RewriteExpr(*bound, scopeId, true);
                        if (!result) {
                            return std::unexpected(result.error());
                        }
                        changed = result.value() || changed;
                        if (IsStringArray(variable.Cast()->Type)
                            && !IsReusableArrayBound(*bound))
                        {
                            const auto boundName = SyntheticNames_.Next();
                            const auto boundLocation = (*bound)->Location;
                            auto boundValue = MakeIntrusive<TVarStmt>(
                                boundLocation,
                                boundName,
                                Context_.Types().MakeInteger());
                            if (FunctionBoundary_) {
                                boundValue->Init() = std::move(*bound);
                            }
                            statements.push_back(std::move(boundValue));
                            if (!FunctionBoundary_) {
                                statements.push_back(MakeIntrusive<TAssignExpr>(
                                    boundLocation,
                                    boundName,
                                    std::move(*bound)));
                            }
                            auto savedBound = MakeIntrusive<TIdentExpr>(
                                variable.Cast()->Location,
                                boundName);
                            savedBound->Type = Context_.Types().MakeInteger();
                            *bound = std::move(savedBound);
                            changed = true;
                        }
                    }
                }
                statements.push_back(statement);

                std::optional<std::string> auxName;
                if (IsStringArray(variable.Cast()->Type)) {
                    auxName = SyntheticNames_.Next();
                    auto allocationSize = MakeIntrusive<TVarStmt>(
                        variable.Cast()->Location,
                        *auxName,
                        Context_.Types().MakeInteger());
                    if (FunctionBoundary_) {
                        allocationSize->Init() = ArrayAllocationSize(Context_.Types(), *variable.Cast());
                    }
                    statements.push_back(std::move(allocationSize));
                    if (!FunctionBoundary_) {
                        statements.push_back(MakeIntrusive<TAssignExpr>(
                            variable.Cast()->Location,
                            *auxName,
                            ArrayAllocationSize(Context_.Types(), *variable.Cast())));
                    }
                    changed = true;
                }
                if (FunctionBoundary_) {
                    Scopes_.back().Locals.push_back({
                        variable.Cast()->Location,
                        variable.Cast()->Name,
                        variable.Cast()->Type,
                        std::move(auxName),
                    });
                } else {
                    GlobalLocals_.push_back({
                        variable.Cast()->Location,
                        variable.Cast()->Name,
                        variable.Cast()->Type,
                        std::move(auxName),
                    });
                }
                continue;
            }
            if (auto variable = TMaybeNode<TVarStmt>(statement);
                variable
                && IsString(variable.Cast()->Type))
            {
                if (IsNullString(variable.Cast()->Init())) {
                    statements.push_back(statement);
                    if (FunctionBoundary_) {
                        Scopes_.back().Locals.push_back({
                            variable.Cast()->Location,
                            variable.Cast()->Name,
                            variable.Cast()->Type,
                        });
                    } else {
                        GlobalLocals_.push_back({
                            variable.Cast()->Location,
                            variable.Cast()->Name,
                            variable.Cast()->Type,
                        });
                    }
                    continue;
                }
                auto init = std::move(variable.Cast()->Init());
                variable.Cast()->Init() = MakeNullString(Context_.Types(),
                    variable.Cast()->Location,
                    variable.Cast()->Type);
                statements.push_back(statement);
                changed = true;
                if (init) {
                    if (auto result = RewriteExpr(init, scopeId, true); !result) {
                        return std::unexpected(result.error());
                    } else {
                        changed = result.value() || changed;
                    }
                    auto owned = RequireOwned(std::move(init));
                    if (!owned) {
                        return std::unexpected(owned.error());
                    }
                    auto target = MakeIntrusive<TIdentExpr>(
                        variable.Cast()->Location,
                        variable.Cast()->Name);
                    target->Type = variable.Cast()->Type;
                    statements.push_back(MakeIntrusive<TReplaceExpr>(
                        variable.Cast()->Location,
                        std::move(target),
                        std::move(owned.value()), Context_.Types()));
                }
                if (FunctionBoundary_) {
                    Scopes_.back().Locals.push_back({
                        variable.Cast()->Location,
                        variable.Cast()->Name,
                        variable.Cast()->Type,
                    });
                } else {
                    GlobalLocals_.push_back({
                        variable.Cast()->Location,
                        variable.Cast()->Name,
                        variable.Cast()->Type,
                    });
                }
                continue;
            }

            if (auto result = RewriteExpr(
                statement,
                scopeId,
                statementResultUsed); !result)
            {
                return std::unexpected(result.error());
            } else {
                changed = result.value() || changed;
            }
            if (!statementResultUsed) {
                auto ownership = ClassifyOwnership(statement);
                if (!ownership) {
                    return std::unexpected(ownership.error());
                }
                if (*ownership == EValueOwnership::Owned) {
                    auto loc = statement->Location;
                    statement = MakeIntrusive<TDestroyExpr>(
                        loc,
                        MakeIntrusive<TMoveExpr>(
                            loc,
                            std::move(statement)), Context_.Types());
                    changed = true;
                }
            }
            statements.push_back(statement);
        }
        const bool fallsThrough = !AlwaysExits(
            MakeIntrusive<TBlockExpr>(block->Location, auto(statements)));
        if (FunctionBoundary_ && fallsThrough) {
            auto cleanups = MakeCleanups(Scopes_.size() - 1);
            if (!cleanups.empty()) {
                statements.insert(
                    statements.end(),
                    std::make_move_iterator(cleanups.begin()),
                    std::make_move_iterator(cleanups.end()));
                changed = true;
            }
        }
        block->Stmts = std::move(statements);
        Scopes_.pop_back();
        return changed;
    }

    std::expected<bool, TError> RewriteAssign(
        TExprPtr& expr,
        TAssignExpr* assign,
        TScopeId scopeId)
    {
        bool changed = false;
        if (auto result = RewriteExpr(assign->Value, scopeId, true); !result) {
            return std::unexpected(result.error());
        } else {
            changed = result.value();
        }
        auto symbol = Context_.Lookup(assign->Name, scopeId);
        if (!symbol) {
            return std::unexpected(TError(
                assign->Location,
                "Cannot resolve assignment target '" + assign->Name + "'."));
        }
        auto declaration = Context_.GetSymbolNode(TSymbolId{symbol->Id});
        if (!declaration || !IsString(declaration->Type)) {
            return changed;
        }
        auto owned = RequireOwned(std::move(assign->Value));
        if (!owned) {
            return std::unexpected(owned.error());
        }
        auto target = MakeIntrusive<TIdentExpr>(assign->Location, assign->Name);
        target->Type = declaration->Type;
        expr = MakeIntrusive<TReplaceExpr>(
            assign->Location,
            std::move(target),
            std::move(owned.value()), Context_.Types());
        return true;
    }

    std::expected<bool, TError> RewriteArrayAssign(
        TExprPtr& expr,
        TArrayAssignExpr* assign,
        TScopeId scopeId)
    {
        bool changed = false;
        for (auto& index : assign->Indices()) {
            auto result = RewriteExpr(index, scopeId, true);
            if (!result) {
                return std::unexpected(result.error());
            }
            changed = result.value() || changed;
        }
        if (auto result = RewriteExpr(assign->Value(), scopeId, true); !result) {
            return std::unexpected(result.error());
        } else {
            changed = result.value() || changed;
        }

        auto symbol = Context_.Lookup(assign->Name, scopeId);
        if (!symbol) {
            return std::unexpected(TError(
                assign->Location,
                "Cannot resolve indexed assignment target '" + assign->Name + "'."));
        }
        auto declaration = Context_.GetSymbolNode(TSymbolId{symbol->Id});
        auto collectionType = declaration
            ? ValueType(declaration->Type)
            : nullptr;
        TTypePtr elementType = nullptr;
        if (auto array = TMaybeType<TArrayType>(collectionType)) {
            elementType = array.Cast()->ElementType;
        } else if (auto pointer = TMaybeType<TPointerType>(collectionType)) {
            elementType = pointer.Cast()->PointeeType;
        }
        if (!IsString(elementType)) {
            return changed;
        }

        auto collection = MakeIntrusive<TIdentExpr>(assign->Location, assign->Name);
        collection->Type = declaration->Type;
        TExprPtr target;
        if (assign->Indices().size() == 1) {
            target = MakeIntrusive<TIndexExpr>(
                assign->Location,
                std::move(collection),
                std::move(assign->Indices().front()));
        } else {
            target = MakeIntrusive<TMultiIndexExpr>(
                assign->Location,
                std::move(collection),
                std::vector<TExprPtr>(
                    std::make_move_iterator(assign->Indices().begin()),
                    std::make_move_iterator(assign->Indices().end())));
        }
        target->Type = elementType;
        auto owned = RequireOwned(std::move(assign->Value()));
        if (!owned) {
            return std::unexpected(owned.error());
        }
        expr = MakeIntrusive<TReplaceExpr>(
            assign->Location,
            std::move(target),
            std::move(owned.value()), Context_.Types());
        return true;
    }

    std::expected<bool, TError> RewriteFieldAssign(
        TExprPtr& expr,
        TFieldAssignExpr* assign,
        TScopeId scopeId)
    {
        bool changed = false;
        if (auto result = RewriteExpr(assign->Object(), scopeId, true); !result) {
            return std::unexpected(result.error());
        } else {
            changed = result.value() || changed;
        }
        if (auto result = RewriteExpr(assign->Value(), scopeId, true); !result) {
            return std::unexpected(result.error());
        } else {
            changed = result.value() || changed;
        }

        const auto& objectType = ValueType(assign->Object()->Type);
        auto structType = TMaybeType<TStructType>(objectType);
        if (!structType
            || assign->FieldIndex < 0
            || static_cast<size_t>(assign->FieldIndex) >= structType.Cast()->Fields.size())
        {
            return changed;
        }
        auto fieldType = structType.Cast()->Fields[assign->FieldIndex].second;
        if (!IsString(fieldType)) {
            return changed;
        }
        auto target = MakeIntrusive<TFieldAccessExpr>(
            assign->Location,
            std::move(assign->Object()),
            assign->FieldName);
        target->FieldIndex = assign->FieldIndex;
        target->Type = fieldType;
        auto owned = RequireOwned(std::move(assign->Value()));
        if (!owned) {
            return std::unexpected(owned.error());
        }
        expr = MakeIntrusive<TReplaceExpr>(
            assign->Location,
            std::move(target),
            std::move(owned.value()), Context_.Types());
        return true;
    }

    // `valueNode' is the node whose value the rewritten block yields, and whose
    // type the block takes. It is the call itself everywhere except for a
    // suspending call reached through `await': there the awaited result, not
    // the future, is the value of the block - see RewriteAwaitedCall.
    std::expected<bool, TError> RewriteCall(
        TExprPtr& expr,
        TCallExpr* call,
        TScopeId scopeId,
        TExprPtr valueNode = nullptr)
    {
        if (!valueNode) {
            valueNode = TExprPtr(call);
        }
        bool changed = false;
        for (auto& argument : call->Args()) {
            auto result = RewriteExpr(argument, scopeId, true);
            if (!result) {
                return std::unexpected(result.error());
            }
            changed = result.value() || changed;
        }

        // A call through a fnptr value takes its parameter types from the signature.
        const auto* signature = FnPtrSignature(call->Callee()->Type);
        TFunDecl* function = nullptr;
        if (signature) {
            auto result = RewriteExpr(call->Callee(), scopeId, true);
            if (!result) {
                return std::unexpected(result.error());
            }
            changed = result.value() || changed;
        } else {
            auto callee = TMaybeNode<TIdentExpr>(call->Callee());
            if (!callee) {
                return std::unexpected(TError(
                    call->Location,
                    "Lifetime call rewrite requires an identifier callee."));
            }
            auto symbol = Context_.Lookup(callee.Cast()->Name, scopeId);
            auto declaration = symbol
                ? Context_.GetSymbolNode(TSymbolId{symbol->Id})
                : nullptr;
            function = TMaybeNode<TFunDecl>(declaration).Cast();
            if (!function) {
                return std::unexpected(TError(
                    call->Location,
                    "Cannot resolve call target '" + callee.Cast()->Name + "'."));
            }
        }
        const size_t paramCount = function
            ? function->Params.size()
            : signature->ParamTypes.size();
        if (call->Args().size() != paramCount) {
            return std::unexpected(TError(
                call->Location,
                "Call argument count changed before lifetime rewrite."));
        }

        std::vector<TExprPtr> prefix;
        std::vector<TExprPtr> cleanups;
        for (size_t i = 0; i < call->Args().size(); ++i) {
            auto& argument = call->Args()[i];
            const auto& parameterType = function
                ? function->Params[i]->Type
                : signature->ParamTypes[i];
            if (TMaybeType<TReferenceType>(parameterType)
                || !IsString(parameterType))
            {
                continue;
            }

            auto ownership = ClassifyOwnership(argument);
            if (!ownership) {
                return std::unexpected(ownership.error());
            }
            if (*ownership == EValueOwnership::Borrowed) {
                if (!TMaybeNode<TBorrowExpr>(argument)) {
                    auto loc = argument->Location;
                    argument = MakeIntrusive<TBorrowExpr>(
                        loc,
                        std::move(argument));
                    changed = true;
                }
                continue;
            }
            if (*ownership == EValueOwnership::Literal
                && function
                && function->IsExternal()
                && !function->RequireArgsMaterialization)
            {
                continue;
            }
            if (*ownership != EValueOwnership::Owned
                && *ownership != EValueOwnership::Literal)
            {
                continue;
            }

            auto owned = RequireOwned(std::move(argument));
            if (!owned) {
                return std::unexpected(owned.error());
            }
            const auto name = SyntheticNames_.Next();
            auto temporary = MakeIntrusive<TVarStmt>(
                call->Location,
                name,
                Context_.Types().Make<TStringType>());
            temporary->Init() = std::move(owned.value());
            prefix.push_back(temporary);

            auto borrowedStorage = MakeIntrusive<TIdentExpr>(
                call->Location,
                name);
            borrowedStorage->Type = parameterType;
            argument = MakeIntrusive<TBorrowExpr>(
                call->Location,
                std::move(borrowedStorage));

            auto ownedStorage = MakeIntrusive<TIdentExpr>(
                call->Location,
                name);
            ownedStorage->Type = parameterType;
            cleanups.push_back(MakeIntrusive<TDestroyExpr>(
                call->Location,
                std::move(ownedStorage), Context_.Types()));
            changed = true;
        }

        if (cleanups.empty()) {
            return changed;
        }

        std::vector<TExprPtr> statements = std::move(prefix);
        const bool returnsValue = !TMaybeType<TVoidType>(valueNode->Type);
        if (returnsValue) {
            const auto resultName = SyntheticNames_.Next();
            auto result = MakeIntrusive<TVarStmt>(
                call->Location,
                resultName,
                valueNode->Type);
            result->Init() = valueNode;
            statements.push_back(std::move(result));
            for (auto it = cleanups.rbegin(); it != cleanups.rend(); ++it) {
                statements.push_back(*it);
            }
            auto resultStorage = MakeIntrusive<TIdentExpr>(
                call->Location,
                resultName);
            resultStorage->Type = valueNode->Type;
            if (IsString(valueNode->Type)) {
                statements.push_back(MakeIntrusive<TMoveExpr>(
                    call->Location,
                    std::move(resultStorage)));
            } else {
                statements.push_back(std::move(resultStorage));
            }
        } else {
            statements.push_back(valueNode);
            for (auto it = cleanups.rbegin(); it != cleanups.rend(); ++it) {
                statements.push_back(*it);
            }
        }

        auto wrapper = MakeIntrusive<TBlockExpr>(
            call->Location,
            std::move(statements));
        wrapper->Type = valueNode->Type;
        expr = std::move(wrapper);
        return true;
    }

    // `await' over a call whose string arguments have to be materialized.
    //
    // Rewriting the call alone would leave the await outside the block the
    // rewrite builds, so the block would have to yield the future through a
    // local of type Future<T> - and IR lowering has no such type, it throws
    // "AST Future<T> cannot be lowered as a regular IR type". Rewrite the await
    // instead: the block then yields the awaited result and the temporaries are
    // destroyed after the operation has actually completed, which is also the
    // safer order.
    //
    //   (await (block (var s = "...") (var r = (call f (borrow s))) (destroy s) r))
    //   ->  (block (var s = "...") (await (call f (borrow s))) (destroy s))
    //
    // The only such function today is `написать' of the Чертёжник module: it is
    // the one external declaration that combines RequireArgsMaterialization
    // with a Future return type.
    std::expected<bool, TError> RewriteAwaitedCall(
        TExprPtr& expr,
        TAwaitExpr* await,
        TScopeId scopeId)
    {
        auto call = TMaybeNode<TCallExpr>(await->Operand);
        if (!call) {
            return RewriteChildren(expr, scopeId);
        }
        TExprPtr valueNode = expr;
        return RewriteCall(expr, call.Cast(), scopeId, std::move(valueNode));
    }

    std::expected<bool, TError> RewriteChildren(TExprPtr& expr, TScopeId scopeId)
    {
        bool changed = false;
        for (auto& child : expr->MutableChildren()) {
            if (!child) {
                continue;
            }
            auto result = RewriteExpr(child, scopeId, true);
            if (!result) {
                return std::unexpected(result.error());
            }
            changed = result.value() || changed;
        }
        return changed;
    }

    std::expected<bool, TError> RewriteExpr(
        TExprPtr& expr,
        TScopeId scopeId,
        bool resultUsed)
    {
        if (!expr) {
            return false;
        }
        if (auto block = TMaybeNode<TBlockExpr>(expr)) {
            return RewriteBlock(block.Cast(), scopeId, resultUsed);
        }
        if (auto function = TMaybeNode<TFunDecl>(expr)) {
            const auto previousFunctionBoundary = FunctionBoundary_;
            FunctionBoundary_ = Scopes_.size();
            TExprPtr body = function.Cast()->BodyExpr();
            auto result = RewriteExpr(
                body,
                TScopeId{function.Cast()->Scope},
                !TMaybeType<TVoidType>(function.Cast()->RetType));
            if (!result) {
                FunctionBoundary_ = previousFunctionBoundary;
                return result;
            }
            function.Cast()->BodyExpr() = StaticPointerCast<TBlockExpr>(body);
            bool changed = result.value();
            if (function.Cast()->LastAssert()) {
                auto assertResult = RewriteExpr(
                    function.Cast()->LastAssert(),
                    TScopeId{function.Cast()->Scope},
                    false);
                if (!assertResult) {
                    FunctionBoundary_ = previousFunctionBoundary;
                    return assertResult;
                }
                changed = assertResult.value() || changed;
            }
            FunctionBoundary_ = previousFunctionBoundary;
            return changed;
        }
        if (auto returnExpr = TMaybeNode<TReturnExpr>(expr)) {
            return RewriteReturn(expr, returnExpr.Cast(), scopeId);
        }
        if (TMaybeNode<TBreakStmt>(expr)) {
            return RewriteLoopExit(expr, ECleanupExitKind::Break);
        }
        if (TMaybeNode<TContinueStmt>(expr)) {
            return RewriteLoopExit(expr, ECleanupExitKind::Continue);
        }
        if (auto maybeLoop = TMaybeNode<TWhileStmtExpr>(expr)) {
            auto loop = maybeLoop.Cast();
            return RewriteLoop({&loop->Cond()}, loop->Body(), scopeId);
        }
        if (auto maybeLoop = TMaybeNode<TRepeatStmtExpr>(expr)) {
            auto loop = maybeLoop.Cast();
            return RewriteLoop({&loop->Cond()}, loop->Body(), scopeId);
        }
        if (auto maybeLoop = TMaybeNode<TForStmtExpr>(expr)) {
            auto loop = maybeLoop.Cast();
            return RewriteLoop(
                {&loop->From(), &loop->To(), &loop->Step()},
                loop->Body(),
                scopeId);
        }
        if (auto maybeLoop = TMaybeNode<TTimesStmtExpr>(expr)) {
            auto loop = maybeLoop.Cast();
            return RewriteLoop({&loop->Count()}, loop->Body(), scopeId);
        }
        if (auto assign = TMaybeNode<TAssignExpr>(expr)) {
            return RewriteAssign(expr, assign.Cast(), scopeId);
        }
        if (auto assign = TMaybeNode<TArrayAssignExpr>(expr)) {
            return RewriteArrayAssign(expr, assign.Cast(), scopeId);
        }
        if (auto assign = TMaybeNode<TFieldAssignExpr>(expr)) {
            return RewriteFieldAssign(expr, assign.Cast(), scopeId);
        }
        if (auto awaitExpr = TMaybeNode<TAwaitExpr>(expr)) {
            return RewriteAwaitedCall(expr, awaitExpr.Cast(), scopeId);
        }
        if (auto call = TMaybeNode<TCallExpr>(expr)) {
            return RewriteCall(expr, call.Cast(), scopeId);
        }

        return RewriteChildren(expr, scopeId);
    }

    TNameResolver& Context_;
    TSyntheticNameGenerator& SyntheticNames_;
    std::vector<TLifetimeScope> Scopes_;
    std::vector<TLocal> GlobalLocals_;
    std::vector<size_t> LoopBoundaries_;
    std::optional<size_t> FunctionBoundary_;
};

} // namespace

std::expected<bool, TError> LifetimePass(
    NAst::TExprPtr& expr,
    TNameResolver& context,
    TSyntheticNameGenerator& syntheticNames)
{
    return TLifetimeRewriter(context, syntheticNames).Rewrite(expr);
}

} // namespace NSemantics
} // namespace NQumir

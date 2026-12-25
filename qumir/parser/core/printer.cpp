#include "printer.h"
#include "lexer.h"

#include <cmath>
#include <format>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace NQumir {
namespace NAst {
namespace NCore {

TPrinter::TPrinter(std::ostream& out, TPrintOptions options)
    : Out(&out)
    , Options(options)
{}

void TPrinter::PrintExpr(const TExprPtr& expr) {
    PrintExpr(expr, /*allowTypeWrap=*/true, /*level=*/0);
}

void TPrinter::PrintType(const TTypePtr& type) {
    PrintType(type, /*level=*/0);
}

bool TPrinter::FitsOneLine(const TExprPtr& expr, bool allowTypeWrap, int level) {
    if (!Options.Pretty) {
        return true;
    }
    std::ostringstream buf;
    auto* savedOut = Out;
    Out = &buf;
    Options.Pretty = false;
    PrintExpr(expr, allowTypeWrap, level);
    Out = savedOut;
    Options.Pretty = true;
    return level * Options.IndentStep + buf.str().size() <= Options.LineWidth;
}

bool TPrinter::ForceMultiline(const TExprPtr& expr) const {
    return expr->Kind == TBlockExpr::NodeId
        || expr->Kind == TVarsBlockExpr::NodeId
        || expr->Kind == TFunDecl::NodeId;
}

void TPrinter::PrintCompact(const TExprPtr& expr, bool allowTypeWrap, int level) {
    // Restore only Pretty: reassigning the whole options would destroy the node
    // printer that is still running.
    Options.Pretty = false;
    PrintExpr(expr, allowTypeWrap, level);
    Options.Pretty = true;
}

void TPrinter::Separator(int level) {
    if (Options.Pretty) {
        *Out << '\n' << std::string(static_cast<size_t>(level * Options.IndentStep), ' ');
    } else {
        *Out << ' ';
    }
}

void TPrinter::Space() {
    *Out << ' ';
}

bool TPrinter::ShouldWrapType(const TExprPtr& expr) const {
    if (!expr || !expr->Type) {
        return false;
    }
    if (TMaybeNode<TVarStmt>(expr)) {
        return false;
    }
    if (TMaybeNode<TTypeDeclStmt>(expr)) {
        return false;
    }
    // A cast already prints its target type; the wrapper would just repeat it.
    if (TMaybeNode<TCastExpr>(expr) || TMaybeNode<TBitcastExpr>(expr)) {
        return false;
    }
    if (Options.TypeMode == ETypePrintMode::All) {
        if (TMaybeNode<TFunDecl>(expr)) {
            return false;
        }
        if (TMaybeNode<TBlockExpr>(expr) && TMaybeType<TVoidType>(expr->Type)) {
            return false; // void blocks are statements - don't annotate type
        }
        return true;
    }
    if (Options.TypeMode == ETypePrintMode::Binders
        && (TMaybeNode<TNumberExpr>(expr) || TMaybeNode<TStringLiteralExpr>(expr)))
    {
        return true;
    }
    return TMaybeType<TNamedType>(expr->Type)
        || TMaybeNode<TStructConstructExpr>(expr)
        || IsNonDefaultNumberLiteral(expr);
}

void TPrinter::PrintTyped(const TExprPtr& expr, const TTypePtr& type, int level) {
    *Out << "(: ";
    PrintExpr(expr, /*allowTypeWrap=*/false, level + 1);
    Separator(level + 1);
    PrintType(type, level + 1);
    *Out << ')';
}

const std::string& TPrinter::NameOf(const TExpr& node, const std::string& name) const {
    if (Options.Names) {
        if (auto it = Options.Names->find(&node); it != Options.Names->end()) {
            return it->second;
        }
    }
    return name;
}

bool TPrinter::IsNonDefaultNumberLiteral(const TExprPtr& expr) const {
    if (!TMaybeNode<TNumberExpr>(expr)) {
        return false;
    }
    if (auto floatType = TMaybeType<TFloatType>(expr->Type)) {
        return floatType.Cast()->Width != TFloatType::F64;
    }
    auto integerType = TMaybeType<TIntegerType>(expr->Type);
    return integerType && integerType.Cast()->Width != TIntegerType::I64;
}

void TPrinter::PrintGenericParams(const std::vector<TGenericParam>& params, int level) {
    if (params.empty()) {
        return;
    }
    *Out << " [";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i != 0) {
            Space();
        }
        if (params[i].Kind == TGenericParam::EKind::Type) {
            PrintIdentifier(params[i].Name);
        } else if (params[i].Kind == TGenericParam::EKind::Value) {
            *Out << "(const ";
            PrintIdentifier(params[i].Name);
            Space();
            PrintType(params[i].ValueType, level);
            *Out << ")";
        }
    }
    *Out << ']';
}

std::vector<std::string> TPrinter::PushGenericTypeParamShortNames(const std::vector<TGenericParam>& params) {
    std::vector<std::string> inserted;
    for (const auto& param : params) {
        if (param.Kind == TGenericParam::EKind::Type && Options.ShortNamedTypes.insert(param.Name).second) {
            inserted.push_back(param.Name);
        }
    }
    return inserted;
}

void TPrinter::PopShortNamedTypes(const std::vector<std::string>& names) {
    for (const auto& name : names) {
        Options.ShortNamedTypes.erase(name);
    }
}

void TPrinter::PrintType(const TTypePtr& type, int level) {
    if (!type) {
        *Out << "nil";
    } else if (auto t = TMaybeType<TIntegerType>(type)) {
        *Out << t.Cast()->ToString();
    } else if (auto t = TMaybeType<TFloatType>(type)) {
        *Out << t.Cast()->ToString();
    } else if (TMaybeType<TBoolType>(type)) {
        *Out << "bool";
    } else if (TMaybeType<TStringType>(type)) {
        *Out << "string";
    } else if (TMaybeType<TSymbolType>(type)) {
        *Out << "char";
    } else if (TMaybeType<TVoidType>(type)) {
        *Out << "void";
    } else if (auto t = TMaybeType<TVectorType>(type)) {
        *Out << "<vec ";
        PrintType(t.Cast()->ElementType, level);
        *Out << ' ' << t.Cast()->SizeText() << '>';
    } else if (auto t = TMaybeType<TTensorType>(type)) {
        *Out << "<tensor ";
        PrintType(t.Cast()->ElementType, level);
        for (int dim : t.Cast()->Shape) {
            *Out << ' ' << dim;
        }
        *Out << '>';
    } else if (auto t = TMaybeType<TFunctionType>(type)) {
        PrintFunctionType(*t.Cast(), level);
    } else if (auto t = TMaybeType<TFutureType>(type)) {
        *Out << "<future ";
        PrintType(t.Cast()->ResultType, level);
        *Out << '>';
    } else if (auto t = TMaybeType<TArrayType>(type)) {
        *Out << "<array ";
        PrintType(t.Cast()->ElementType, level);
        *Out << ' ' << t.Cast()->Arity << '>';
    } else if (auto t = TMaybeType<TPointerType>(type)) {
        if (auto function = TMaybeType<TFunctionType>(t.Cast()->PointeeType)) {
            PrintFunctionType(*function.Cast(), level, "fnptr");
        } else {
            *Out << "<ptr ";
            PrintType(t.Cast()->PointeeType, level);
            *Out << '>';
        }
    } else if (auto t = TMaybeType<TReferenceType>(type)) {
        *Out << "<ref ";
        PrintType(t.Cast()->ReferencedType, level);
        *Out << '>';
    } else if (auto t = TMaybeType<TNamedType>(type)) {
        const auto* named = t.Cast();
        PrintNamedType(named->Name, named->TypeArgs, named->UnderlyingType(), level);
    } else if (auto t = TMaybeType<TStructType>(type)) {
        PrintStructType(*t.Cast(), level);
    } else if (auto it = Options.TypePrinters.find(type->Kind); it != Options.TypePrinters.end()) {
        it->second(*type, *this, level);
    } else {
        throw std::runtime_error("unsupported type for core print: " + type->Kind.ToString());
    }
}

void TPrinter::PrintNamedType(
    const std::string& name,
    const std::vector<TGenericArg>& typeArgs,
    TTypePtr underlying,
    int level)
{
    if (Options.ShortNamedTypes.contains(name) && typeArgs.empty() && !underlying) {
        PrintIdentifier(name);
        return;
    }
    *Out << "<named ";
    PrintIdentifier(name);
    if (!typeArgs.empty()) {
        *Out << " [";
        for (size_t i = 0; i < typeArgs.size(); ++i) {
            if (i != 0) {
                Space();
            }
            const auto& arg = typeArgs[i];
            if (arg.Kind == TGenericArg::EKind::Type) {
                PrintType(arg.Type, level);
            } else {
                *Out << arg.Value;
            }
        }
        *Out << ']';
    }
    if (!Options.ShortNamedTypes.contains(name) && underlying) {
        *Out << ' ';
        PrintType(underlying, level);
    }
    *Out << '>';
}

namespace {

// True if the tokenizer reads `text` as "(", `prefix` identifiers, one identifier `name`, ")".
bool ReadsBackAs(const std::string& text, size_t prefix, const std::string& name) {
    std::istringstream input(text);
    try {
        TTokenStream tokens(input);
        if (tokens.Next().RawValue != "(") {
            return false;
        }
        for (size_t i = 0; i < prefix; ++i) {
            if (tokens.Next().Type != TToken::Identifier) {
                return false;
            }
        }
        auto ident = tokens.Next();
        auto close = tokens.Next();
        return ident.Type == TToken::Identifier && ident.Name == name
            && close.RawValue == ")" && tokens.Next().IsEof();
    } catch (const std::exception&) {
        return false;
    }
}

// True if the tokenizer reads `name` back as one identifier both right after "(" and in a
// non-head position (the lexer reads "<<", "<=", ">=", ">>" differently in the two).
bool IsSingleIdentifier(const std::string& name) {
    // Reading back runs the tokenizer twice per printed name. A name that starts like an
    // identifier does not need it: the lexer reads its plain prefix, the rest is another token.
    if (StartsPlainIdentifier(name)) {
        return IsPlainIdentifier(name);
    }
    return ReadsBackAs("(" + name + ")", 0, name) && ReadsBackAs("(x " + name + ")", 1, name);
}

// The parser also accepts "<name>" as a single name, e.g. "<main>".
bool IsBareName(const std::string& name) {
    if (name.size() > 2 && name.front() == '<' && name.back() == '>') {
        return IsSingleIdentifier(name.substr(1, name.size() - 2));
    }
    return IsSingleIdentifier(name);
}

} // namespace

void TPrinter::PrintIdentifier(const std::string& value) {
    if (value.empty()) {
        // "||" would be read back as the identifier "||".
        throw std::invalid_argument("cannot print an empty identifier");
    }
    if (IsBareName(value)) {
        *Out << value;
        return;
    }
    *Out << '|';
    for (size_t i = 0; i < value.size(); ++i) {
        switch (value[i]) {
            case '|': *Out << "\\|"; break;
            case '\\': *Out << "\\\\"; break;
            case '\n': *Out << "\\n"; break;
            case '\t': *Out << "\\t"; break;
            case '\r': *Out << "\\r"; break;
            case '\v': *Out << "\\v"; break;
            case '\f': *Out << "\\f"; break;
            // A leading space or ')' would make "|" a lone identifier.
            case ' ': case ')': *Out << (i == 0 ? "\\" : "") << value[i]; break;
            default: {
                // Any other control byte as \xHH, so that the text holds none.
                const auto byte = static_cast<unsigned char>(value[i]);
                if (byte < 0x20 || byte == 0x7f) {
                    *Out << std::format("\\x{:02x}", byte);
                } else {
                    *Out << value[i];
                }
            }
        }
    }
    *Out << '|';
}

void TPrinter::PrintString(const std::string& value, char quote) {
    *Out << quote;
    for (char ch : value) {
        switch (ch) {
            case '\n': *Out << "\\n"; break;
            case '\t': *Out << "\\t"; break;
            case '\\': *Out << "\\\\"; break;
            case '"': *Out << (quote == '"' ? "\\\"" : "\""); break;
            case '\'': *Out << (quote == '\'' ? "\\'" : "'"); break;
            default: *Out << ch;
        }
    }
    *Out << quote;
}

void TPrinter::PrintNumber(TNumberExpr& node) {
    if (TMaybeType<TBoolType>(node.Type)) {
        *Out << (node.IntValue ? "#t" : "#f");
    } else if (TMaybeType<TSymbolType>(node.Type)) {
        PrintString(std::string(1, static_cast<char>(node.IntValue)), '\'');
    } else if (node.IsFloat()) {
        std::ostringstream literal;
        literal << std::setprecision(std::numeric_limits<double>::max_digits10) << node.FloatValue;
        auto spelling = literal.str();
        if (std::isfinite(node.FloatValue) && spelling.find_first_of(".eE") == std::string::npos) {
            spelling += ".0";
        }
        *Out << spelling;
    } else {
        *Out << node.IntValue;
    }
}

void TPrinter::PrintExprList(std::string_view head, const std::vector<TExprPtr>& items, int level) {
    *Out << '(' << head;
    for (const auto& item : items) {
        Separator(level + 1);
        PrintExpr(item, true, level + 1);
    }
    *Out << ')';
}

void TPrinter::PrintIfLike(std::string_view head, const TExprPtr& cond, const TExprPtr& thenBranch, const TExprPtr& elseBranch, int level) {
    *Out << '(' << head;
    Separator(level + 1);
    PrintExpr(cond, true, level + 1);
    Separator(level + 1);
    PrintExpr(thenBranch, true, level + 1);
    if (elseBranch) {
        Separator(level + 1);
        PrintExpr(elseBranch, true, level + 1);
    }
    *Out << ')';
}

void TPrinter::PrintArrayAssign(TArrayAssignExpr& node, int level) {
    *Out << "(= ";
    PrintIdentifier(NameOf(node, node.Name));
    Separator(level + 1);
    PrintIndexVector(node.Indices(), level + 1);
    Separator(level + 1);
    PrintExpr(node.Value(), true, level + 1);
    *Out << ')';
}

void TPrinter::PrintIndexVector(std::span<const TExprPtr> indices, int level) {
    *Out << '[';
    for (size_t i = 0; i < indices.size(); ++i) {
        if (i != 0) {
            Separator(level + 1);
        }
        PrintExpr(indices[i], true, level + 1);
    }
    *Out << ']';
}

void TPrinter::PrintWhile(TWhileStmtExpr& node, int level) {
    *Out << "(while";
    Separator(level + 1);
    PrintExpr(node.Cond(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.Body(), true, level + 1);
    *Out << ')';
}

void TPrinter::PrintRepeat(TRepeatStmtExpr& node, int level) {
    *Out << "(repeat";
    Separator(level + 1);
    PrintExpr(node.Body(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.Cond(), true, level + 1);
    *Out << ')';
}

void TPrinter::PrintFor(TForStmtExpr& node, int level) {
    *Out << "(for ";
    PrintIdentifier(NameOf(node, node.VarName));
    Separator(level + 1);
    PrintExpr(node.From(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.To(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.Step(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.Body(), true, level + 1);
    *Out << ')';
}

void TPrinter::PrintTimes(TTimesStmtExpr& node, int level) {
    *Out << "(times";
    Separator(level + 1);
    PrintExpr(node.Count(), true, level + 1);
    Separator(level + 1);
    PrintExpr(node.Body(), true, level + 1);
    *Out << ')';
}

void TPrinter::PrintVar(TVarStmt& node, int level) {
    *Out << "(var ";
    PrintIdentifier(NameOf(node, node.Name));
    if (node.Init()) {
        *Out << " =";
        Space();
        const bool isCast = TMaybeNode<TCastExpr>(node.Init()) || TMaybeNode<TBitcastExpr>(node.Init());
        // The variable's type, which differs from a reference initializer's; a cast to it says it already.
        if (Options.TypeMode == ETypePrintMode::Binders && node.Type && !(isCast && node.Init()->Type == node.Type)) {
            PrintTyped(node.Init(), node.Type, level + 1);
        } else {
            PrintExpr(node.Init(), true, level + 1);
        }
    } else {
        Space();
        PrintType(node.Type, level);
        for (const auto& [from, to] : node.Bounds()) {
            Separator(level + 1);
            *Out << '[';
            PrintExpr(from, true, level + 1);
            Space();
            PrintExpr(to, true, level + 1);
            *Out << ']';
        }
        // Access mode of the variable; the default (readable and mutable) is not printed.
        if (node.Access.Readable && !node.Access.Mutable) {
            Space();
            *Out << "(attrs readonly)";
        } else if (!node.Access.Readable && node.Access.Mutable) {
            Space();
            *Out << "(attrs writeonly)";
        } else if (!node.Access.Readable && !node.Access.Mutable) {
            throw std::runtime_error("variable cannot be both unreadable and immutable");
        }
    }
    *Out << ')';
}

void TPrinter::PrintFun(TFunDecl& node, int level) {
    *Out << "(fun ";
    PrintIdentifier(node.Name);
    auto shortNames = PushGenericTypeParamShortNames(node.GenericParams);
    PrintGenericParams(node.GenericParams, level);
    *Out << " (";
    for (size_t i = 0; i < node.Params.size(); ++i) {
        if (i != 0) {
            Separator(level + 2);
        }
        PrintExpr(node.Params[i], true, level + 2);
    }
    *Out << ')';
    if (!TMaybeType<TVoidType>(node.RetType)) {
        *Out << " ->";
        Space();
        PrintType(node.RetType, level);
    }
    const bool hasAttrs = node.LastAssert()
        || node.OperatorName
        || node.LiteralSuffix
        || node.Cacheable
        || node.Inline
        || node.Used
        || node.IsExternal();
    if (hasAttrs) {
        Space();
        *Out << "(attrs";
        if (node.Cacheable) {
            Separator(level + 2);
            *Out << "cacheable";
        }
        if (node.Inline) {
            Separator(level + 2);
            *Out << "inline";
        }
        if (node.Used) {
            Separator(level + 2);
            *Out << "used";
        }
        if (node.LastAssert()) {
            Separator(level + 2);
            *Out << "(expect_after";
            Space();
            PrintExpr(node.LastAssert(), true, level + 2);
            *Out << ')';
        }
        if (node.OperatorName) {
            Separator(level + 2);
            if (*node.OperatorName == "print") {
                *Out << "print";
            } else {
                *Out << "(operator ";
                PrintString(*node.OperatorName, '"');
                *Out << ')';
            }
        }
        if (node.LiteralSuffix) {
            Separator(level + 2);
            *Out << "(literal ";
            PrintString(*node.LiteralSuffix, '"');
            *Out << ')';
        }
        if (node.IsExternal()) {
            Separator(level + 2);
            *Out << "(extern ";
            PrintIdentifier(node.MangledName);
            *Out << ')';
        }
        *Out << ')';
    }
    Separator(level + 1);
    PrintExpr(node.BodyExpr(), true, level + 1);
    *Out << ')';
    PopShortNamedTypes(shortNames);
}

void TPrinter::PrintCall(TCallExpr& node, int level) {
    *Out << "(call";
    Separator(level + 1);
    PrintExpr(node.Callee(), true, level + 1);
    for (const auto& arg : node.Args()) {
        Separator(level + 1);
        PrintExpr(arg, true, level + 1);
    }
    *Out << ')';
}

void TPrinter::PrintOutput(TOutputExpr& node, int level) {
    *Out << "(output";
    for (const auto& arg : node.Args()) {
        Separator(level + 1);
        if (!arg.Width && !arg.Precision) {
            PrintExpr(arg.Expr, true, level + 1);
        } else {
            *Out << "(fmt ";
            PrintExpr(arg.Expr, true, level + 2);
            Space();
            PrintExpr(arg.Width, true, level + 2);
            if (arg.Precision) {
                Space();
                PrintExpr(arg.Precision, true, level + 2);
            }
            *Out << ')';
        }
    }
    *Out << ')';
}

void TPrinter::PrintMultiIndex(TMultiIndexExpr& node, int level) {
    *Out << "(index ";
    PrintExpr(node.Collection(), true, level + 1);
    Separator(level + 1);
    PrintIndexVector(node.Indices(), level + 1);
    *Out << ')';
}

void TPrinter::PrintSlice(TSliceExpr& node, int level) {
    *Out << "(slice ";
    PrintExpr(node.Collection(), true, level + 1);
    Separator(level + 1);
    *Out << '[';
    PrintExpr(node.Start(), true, level + 1);
    if (node.End()) {
        Space();
        PrintExpr(node.End(), true, level + 1);
    }
    *Out << "])";
}

void TPrinter::PrintStructConstruct(TStructConstructExpr& node, int level) {
    *Out << "(struct (";
    auto structType = GetStructType(node.Type);
    for (size_t i = 0; i < node.Fields.size(); ++i) {
        if (i != 0) {
            Separator(level + 2);
        }
        *Out << '(';
        if (i < node.FieldNames.size()) {
            PrintIdentifier(node.FieldNames[i]);
        } else if (structType && i < structType->Fields.size()) {
            PrintIdentifier(structType->Fields[i].first);
        } else {
            PrintIdentifier("_" + std::to_string(i));
        }
        Space();
        PrintExpr(node.Fields[i], true, level + 2);
        *Out << ')';
    }
    *Out << "))";
}

const TStructType* TPrinter::GetStructType(const TTypePtr& type) {
    if (auto named = TMaybeType<TNamedType>(type)) {
        return TMaybeType<TStructType>(named.Cast()->UnderlyingType()).Cast();
    }
    return TMaybeType<TStructType>(type).Cast();
}

void TPrinter::PrintFunctionType(const TFunctionType& type, int level, std::string_view head) {
    *Out << '<' << head << ' ';
    PrintType(type.ReturnType, level);
    *Out << " (";
    for (size_t i = 0; i < type.ParamTypes.size(); ++i) {
        if (i != 0) {
            Space();
        }
        PrintType(type.ParamTypes[i], level);
    }
    *Out << ")>";
}

void TPrinter::PrintStructType(const TStructType& type, int level) {
    *Out << "<struct";
    for (const auto& [name, fieldType] : type.Fields) {
        *Out << " (";
        PrintIdentifier(name);
        Space();
        PrintType(fieldType, level);
        *Out << ')';
    }
    *Out << '>';
}

namespace NImpl {

namespace {

using TNamedTypeMap = std::map<std::string, const TNamedType*>;

void CollectFromType(const TTypePtr& type, TNamedTypeMap& out) {
    if (!type) return;
    if (auto t = TMaybeType<TNamedType>(type)) {
        auto named = t.Cast();
        for (const auto& arg : named->TypeArgs) {
            if (arg.Kind == TGenericArg::EKind::Type) {
                CollectFromType(arg.Type, out);
            }
        }
        if (named->UnderlyingType() && !out.contains(named->Name)) {
            out[named->Name] = named;
            CollectFromType(named->UnderlyingType(), out);
        }
        return;
    }
    if (auto t = TMaybeType<TFunctionType>(type)) {
        for (const auto& p : t.Cast()->ParamTypes) CollectFromType(p, out);
        CollectFromType(t.Cast()->ReturnType, out);
    } else if (auto t = TMaybeType<TFutureType>(type)) {
        CollectFromType(t.Cast()->ResultType, out);
    } else if (auto t = TMaybeType<TArrayType>(type)) {
        CollectFromType(t.Cast()->ElementType, out);
    } else if (auto t = TMaybeType<TPointerType>(type)) {
        CollectFromType(t.Cast()->PointeeType, out);
    } else if (auto t = TMaybeType<TReferenceType>(type)) {
        CollectFromType(t.Cast()->ReferencedType, out);
    } else if (auto t = TMaybeType<TStructType>(type)) {
        for (const auto& [name, fieldType] : t.Cast()->Fields) {
            CollectFromType(fieldType, out);
        }
    }
}

void CollectTypesFromExpr(const TExprPtr& expr, TNamedTypeMap& out) {
    if (!expr) return;
    CollectFromType(expr->Type, out);
    if (auto fd = TMaybeNode<TFunDecl>(expr)) {
        CollectFromType(fd.Cast()->RetType, out);
        for (const auto& p : fd.Cast()->Params) {
            CollectFromType(p->Type, out);
        }
    }
    for (const auto& child : expr->Children()) {
        CollectTypesFromExpr(child, out);
    }
}

std::string_view CleanupExitKindName(ECleanupExitKind kind) {
    switch (kind) {
        case ECleanupExitKind::Break:
            return "break";
        case ECleanupExitKind::Continue:
            return "continue";
        case ECleanupExitKind::Return:
            return "return";
    }
    throw std::runtime_error("unknown cleanup exit kind");
}

} // anonymous namespace

struct TPrintExpr {
    TPrintExpr(std::ostream* out, TPrinter& printer, TPrintFrame frame)
        : Out(out)
        , Printer(printer)
        , Frame(frame)
    {}

    void Print(TExpr& node) {
        switch (node.Kind) {
            case TIdentExpr::NodeId:
                Print(static_cast<TIdentExpr&>(node));
                return;
            case TAssignExpr::NodeId:
                Print(static_cast<TAssignExpr&>(node));
                return;
            case TArrayAssignExpr::NodeId:
                Print(static_cast<TArrayAssignExpr&>(node));
                return;
            case TNumberExpr::NodeId:
                Print(static_cast<TNumberExpr&>(node));
                return;
            case TStringLiteralExpr::NodeId:
                Print(static_cast<TStringLiteralExpr&>(node));
                return;
            case TUnaryExpr::NodeId:
                Print(static_cast<TUnaryExpr&>(node));
                return;
            case TBinaryExpr::NodeId:
                Print(static_cast<TBinaryExpr&>(node));
                return;
            case TBlockExpr::NodeId:
                Print(static_cast<TBlockExpr&>(node));
                return;
            case TTypeDeclStmt::NodeId:
                Print(static_cast<TTypeDeclStmt&>(node));
                return;
            case TIfExpr::NodeId:
                Print(static_cast<TIfExpr&>(node));
                return;
            case TWhileStmtExpr::NodeId:
                Print(static_cast<TWhileStmtExpr&>(node));
                return;
            case TRepeatStmtExpr::NodeId:
                Print(static_cast<TRepeatStmtExpr&>(node));
                return;
            case TForStmtExpr::NodeId:
                Print(static_cast<TForStmtExpr&>(node));
                return;
            case TTimesStmtExpr::NodeId:
                Print(static_cast<TTimesStmtExpr&>(node));
                return;
            case TReturnExpr::NodeId:
                Print(static_cast<TReturnExpr&>(node));
                return;
            case TVarStmt::NodeId:
                Print(static_cast<TVarStmt&>(node));
                return;
            case TVarsBlockExpr::NodeId:
                Print(static_cast<TVarsBlockExpr&>(node));
                return;
            case TFunDecl::NodeId:
                Print(static_cast<TFunDecl&>(node));
                return;
            case TCallExpr::NodeId:
                Print(static_cast<TCallExpr&>(node));
                return;
            case TAwaitExpr::NodeId:
                Print(static_cast<TAwaitExpr&>(node));
                return;
            case TInputExpr::NodeId:
                Print(static_cast<TInputExpr&>(node));
                return;
            case TOutputExpr::NodeId:
                Print(static_cast<TOutputExpr&>(node));
                return;
            case TCastExpr::NodeId:
                Print(static_cast<TCastExpr&>(node));
                return;
            case TBitcastExpr::NodeId:
                Print(static_cast<TBitcastExpr&>(node));
                return;
            case TIndexExpr::NodeId:
                Print(static_cast<TIndexExpr&>(node));
                return;
            case TMultiIndexExpr::NodeId:
                Print(static_cast<TMultiIndexExpr&>(node));
                return;
            case TSliceExpr::NodeId:
                Print(static_cast<TSliceExpr&>(node));
                return;
            case TUseExpr::NodeId:
                Print(static_cast<TUseExpr&>(node));
                return;
            case TAssertStmt::NodeId:
                Print(static_cast<TAssertStmt&>(node));
                return;
            case TFieldAccessExpr::NodeId:
                Print(static_cast<TFieldAccessExpr&>(node));
                return;
            case TStructConstructExpr::NodeId:
                Print(static_cast<TStructConstructExpr&>(node));
                return;
            case TFieldAssignExpr::NodeId:
                Print(static_cast<TFieldAssignExpr&>(node));
                return;
            case TRetainExpr::NodeId:
                Print(static_cast<TRetainExpr&>(node));
                return;
            case TOwnLiteralExpr::NodeId:
                Print(static_cast<TOwnLiteralExpr&>(node));
                return;
            case TMoveExpr::NodeId:
                Print(static_cast<TMoveExpr&>(node));
                return;
            case TBorrowExpr::NodeId:
                Print(static_cast<TBorrowExpr&>(node));
                return;
            case TDestroyExpr::NodeId:
                Print(static_cast<TDestroyExpr&>(node));
                return;
            case TReplaceExpr::NodeId:
                Print(static_cast<TReplaceExpr&>(node));
                return;
            case TCleanupExitExpr::NodeId:
                Print(static_cast<TCleanupExitExpr&>(node));
                return;
            case TGlobalCleanupExpr::NodeId:
                Print(static_cast<TGlobalCleanupExpr&>(node));
                return;
            case TVectorExpr::NodeId:
                Print(static_cast<TVectorExpr&>(node));
                return;
            case TBreakStmt::NodeId:
                Print(static_cast<TBreakStmt&>(node));
                return;
            case TContinueStmt::NodeId:
                Print(static_cast<TContinueStmt&>(node));
                return;
            default:
                PrintOtherwise(node);
                return;
        }
    }

    void Print(TIdentExpr& node) {
        Printer.PrintIdentifier(Printer.NameOf(node, node.Name));
    }

    void Print(TAssignExpr& node) {
        *Out << "(= ";
        Printer.PrintIdentifier(Printer.NameOf(node, node.Name));
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Value, true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TArrayAssignExpr& node) {
        Printer.PrintArrayAssign(node, Frame.Level);
    }

    void Print(TNumberExpr& node) {
        Printer.PrintNumber(node);
    }

    void Print(TStringLiteralExpr& node) {
        Printer.PrintString(node.Value, '"');
    }

    void Print(TUnaryExpr& node) {
        *Out << '(' << node.Operator.ToString() << ' ';
        Printer.PrintExpr(node.Operand, true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TBinaryExpr& node) {
        *Out << '(' << node.Operator.ToString() << ' ';
        Printer.PrintExpr(node.Left(), true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Right(), true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TBlockExpr& node) {
        auto hasResolvedUse = [&]() {
            for (const auto& stmt : node.Stmts) {
                if (auto use = TMaybeNode<TUseExpr>(stmt); use && use.Cast()->Resolved) {
                    return true;
                }
            }
            return false;
        };
        if (Frame.Level == 0 || hasResolvedUse()) {
            const int childLevel = Frame.Level + 1;
            std::unordered_set<std::string> resolvedUses;
            for (const auto& stmt : node.Stmts) {
                if (auto use = TMaybeNode<TUseExpr>(stmt); use && use.Cast()->Resolved) {
                    resolvedUses.insert(use.Cast()->ModuleName);
                }
            }
            auto visibleTopLevel = [&](const TExprPtr& stmt) {
                if (!Printer.Options.HideResolvedOrigins) {
                    return true;
                }
                return !stmt->Origin || !resolvedUses.contains(*stmt->Origin);
            };

            std::unordered_set<std::string> hiddenTypeNames;
            for (const auto& stmt : node.Stmts) {
                if (visibleTopLevel(stmt)) {
                    continue;
                }
                if (auto type = TMaybeNode<TTypeDeclStmt>(stmt)) {
                    auto named = TMaybeType<TNamedType>(type.Cast()->Type);
                    hiddenTypeNames.insert(named.Cast()->Name);
                }
            }

            TNamedTypeMap collected;
            for (const auto& stmt : node.Stmts) {
                if (!visibleTopLevel(stmt)) {
                    continue;
                }
                CollectTypesFromExpr(stmt, collected);
            }
            for (const auto& [name, _] : collected) {
                Printer.Options.ShortNamedTypes.insert(name);
            }
            *Out << "(block";
            // Pass 1: use statements
            for (const auto& stmt : node.Stmts) {
                if (!visibleTopLevel(stmt)) {
                    continue;
                }
                auto use = TMaybeNode<TUseExpr>(stmt);
                if (!use) {
                    continue;
                }
                if (!Printer.Options.HideResolvedOrigins && use.Cast()->Resolved) {
                    continue;
                }
                Printer.Separator(childLevel);
                Printer.PrintExpr(stmt, true, childLevel);
            }
            std::unordered_set<std::string> explicitTypeNames;
            // Pass 2: explicit local type declarations, preserving their generic params.
            for (const auto& stmt : node.Stmts) {
                if (!visibleTopLevel(stmt)) {
                    continue;
                }
                auto type = TMaybeNode<TTypeDeclStmt>(stmt);
                if (!type) {
                    continue;
                }
                auto named = TMaybeType<TNamedType>(type.Cast()->Type);
                if (named) {
                    explicitTypeNames.insert(named.Cast()->Name);
                }
                Printer.Separator(childLevel);
                Printer.PrintExpr(stmt, true, childLevel);
            }
            // Pass 2b: type declarations inferred from resolved named types.
            for (const auto& [name, namedType] : collected) {
                if (hiddenTypeNames.contains(name) || explicitTypeNames.contains(name)) {
                    continue;
                }
                if (namedType->Reference().has_value()) continue;
                Printer.Separator(childLevel);
                *Out << "(type ";
                Printer.PrintIdentifier(name);
                Printer.Space();
                Printer.PrintType(namedType->UnderlyingType(), childLevel);
                *Out << ')';
            }
            // Pass 3: everything else
            for (const auto& stmt : node.Stmts) {
                if (!visibleTopLevel(stmt)) {
                    continue;
                }
                if (TMaybeNode<TTypeDeclStmt>(stmt)) {
                    continue;
                }
                if (TMaybeNode<TUseExpr>(stmt)) {
                    continue;
                }
                Printer.Separator(childLevel);
                Printer.PrintExpr(stmt, true, childLevel);
            }
            *Out << ')';
        } else {
            Printer.PrintExprList("block", node.Stmts, Frame.Level);
        }
    }

    void Print(TTypeDeclStmt& node) {
        auto named = TMaybeType<TNamedType>(node.Type);
        *Out << "(type ";
        Printer.PrintIdentifier(named.Cast()->Name);
        auto shortNames = Printer.PushGenericTypeParamShortNames(node.GenericParams);
        Printer.PrintGenericParams(node.GenericParams, Frame.Level + 1);
        Printer.Space();
        Printer.PrintType(named.Cast()->UnderlyingType(), Frame.Level + 1);
        *Out << ')';
        Printer.PopShortNamedTypes(shortNames);
    }

    void Print(TIfExpr& node) {
        Printer.PrintIfLike("if", node.Cond(), node.Then(), node.Else(), Frame.Level);
    }


    void Print(TWhileStmtExpr& node) {
        Printer.PrintWhile(node, Frame.Level);
    }

    void Print(TRepeatStmtExpr& node) {
        Printer.PrintRepeat(node, Frame.Level);
    }

    void Print(TForStmtExpr& node) {
        Printer.PrintFor(node, Frame.Level);
    }

    void Print(TTimesStmtExpr& node) {
        Printer.PrintTimes(node, Frame.Level);
    }

    void Print(TBreakStmt& /*node*/) {
        *Out << "break";
    }

    void Print(TContinueStmt& /*node*/) {
        *Out << "continue";
    }

    void Print(TReturnExpr& node) {
        if (!node.Value) {
            *Out << "(return)";
            return;
        }
        *Out << "(return";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Value, true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TVarStmt& node) {
        Printer.PrintVar(node, Frame.Level);
    }

    void Print(TVarsBlockExpr& node) {
        Printer.PrintExprList("vars", node.Vars, Frame.Level);
    }

    void Print(TFunDecl& node) {
        Printer.PrintFun(node, Frame.Level);
    }

    void Print(TCallExpr& node) {
        Printer.PrintCall(node, Frame.Level);
    }

    void Print(TAwaitExpr& node) {
        *Out << "(await";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Operand, true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TInputExpr& node) {
        Printer.PrintExprList("input", node.Args, Frame.Level);
    }

    void Print(TOutputExpr& node) {
        Printer.PrintOutput(node, Frame.Level);
    }

    void Print(TCastExpr& node) {
        *Out << "(cast";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Operand, true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintType(node.Type, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TBitcastExpr& node) {
        *Out << "(bitcast";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Operand, true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintType(node.Type, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TIndexExpr& node) {
        *Out << "(index";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Collection(), true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Index(), true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TMultiIndexExpr& node) {
        Printer.PrintMultiIndex(node, Frame.Level);
    }

    void Print(TSliceExpr& node) {
        Printer.PrintSlice(node, Frame.Level);
    }

    void Print(TUseExpr& node) {
        *Out << "(use ";
        Printer.PrintString(node.ModuleName, '"');
        *Out << ')';
    }

    void Print(TAssertStmt& node) {
        *Out << "(assert";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Expr, true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TFieldAccessExpr& node) {
        *Out << "(field";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Object, true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintIdentifier(node.FieldName);
        *Out << ')';
    }

    void Print(TStructConstructExpr& node) {
        Printer.PrintStructConstruct(node, Frame.Level);
    }

    void Print(TFieldAssignExpr& node) {
        *Out << "(field_assign";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Object(), true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintIdentifier(node.FieldName);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Value(), true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TRetainExpr& node) {
        PrintLifetimeUnary("retain", node.Value);
    }

    void Print(TOwnLiteralExpr& node) {
        PrintLifetimeUnary("own-literal", node.Value);
    }

    void Print(TMoveExpr& node) {
        PrintLifetimeUnary("move", node.Value);
    }

    void Print(TBorrowExpr& node) {
        PrintLifetimeUnary("borrow", node.Value);
    }

    void Print(TDestroyExpr& node) {
        *Out << "(destroy";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Value(), true, Frame.Level + 1);
        if (node.Aux()) {
            Printer.Separator(Frame.Level + 1);
            Printer.PrintExpr(node.Aux(), true, Frame.Level + 1);
        }
        *Out << ')';
    }

    void Print(TReplaceExpr& node) {
        *Out << "(replace";
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Target(), true, Frame.Level + 1);
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(node.Value(), true, Frame.Level + 1);
        *Out << ')';
    }

    void Print(TCleanupExitExpr& node) {
        *Out << "(cleanup-exit";
        Printer.Separator(Frame.Level + 1);
        *Out << '(' << CleanupExitKindName(node.ExitKind);
        if (node.Value()) {
            Printer.Separator(Frame.Level + 2);
            Printer.PrintExpr(node.Value(), true, Frame.Level + 2);
        }
        *Out << ')';
        PrintCleanups(node.Cleanups());
        *Out << ')';
    }

    void Print(TGlobalCleanupExpr& node) {
        *Out << "(cleanup-global";
        PrintCleanups(node.Cleanups);
        *Out << ')';
    }

    void Print(TVectorExpr& node) {
        Printer.PrintExprList("vec", node.Elements, Frame.Level);
    }

    void PrintOtherwise(TExpr& node) {
        auto it = Printer.Options.NodePrinters.find(node.Kind);
        if (it != Printer.Options.NodePrinters.end()) {
            it->second(node, Printer, Frame);
            return;
        }
        throw std::runtime_error("unsupported AST node for core print: " + node.Kind.ToString());
    }

    void PrintLifetimeUnary(std::string_view head, const TExprPtr& value) {
        *Out << '(' << head;
        Printer.Separator(Frame.Level + 1);
        Printer.PrintExpr(value, true, Frame.Level + 1);
        *Out << ')';
    }

    void PrintCleanups(std::span<const TExprPtr> cleanups) {
        for (const auto& cleanup : cleanups) {
            Printer.Separator(Frame.Level + 1);
            Printer.PrintExpr(cleanup, true, Frame.Level + 1);
        }
    }

    std::ostream* Out;
    TPrinter& Printer;
    TPrintFrame Frame;
};

} // namespace NImpl

void TPrinter::PrintExpr(const TExprPtr& expr, bool allowTypeWrap, int level) {
    if (!expr) {
        *Out << "nil";
        return;
    }

    if (allowTypeWrap && ShouldWrapType(expr)) {
        if (Options.Pretty && !ForceMultiline(expr) && FitsOneLine(expr, allowTypeWrap, level)) {
            PrintCompact(expr, allowTypeWrap, level);
            return;
        }
        PrintTyped(expr, expr->Type, level);
        return;
    }

    if (Options.Pretty && !ForceMultiline(expr) && FitsOneLine(expr, allowTypeWrap, level)) {
        PrintCompact(expr, allowTypeWrap, level);
        return;
    }

    NImpl::TPrintExpr printer(Out, *this, TPrintFrame{allowTypeWrap, level});
    printer.Print(*expr);
}

void PrintAst(std::ostream& out, const TExprPtr& expr, const TPrintOptions& options) {
    TPrinter(out, options).PrintExpr(expr);
}

std::string PrintAst(const TExprPtr& expr, const TPrintOptions& options) {
    std::ostringstream out;
    PrintAst(out, expr, options);
    return out.str();
}

void PrintType(std::ostream& out, const TTypePtr& type, const TPrintOptions& options) {
    TPrinter(out, options).PrintType(type);
}

std::string PrintType(const TTypePtr& type, const TPrintOptions& options) {
    std::ostringstream out;
    PrintType(out, type, options);
    return out.str();
}

} // namespace NCore

std::ostream& operator<<(std::ostream& out, const TExprPtr& expr) {
    NCore::PrintAst(out, expr, NCore::TPrintOptions{.TypeMode = NCore::ETypePrintMode::Required});
    return out;
}

} // namespace NAst
} // namespace NQumir

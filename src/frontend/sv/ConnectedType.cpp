// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/sv/ConnectedType.h"

#include "slang/ast/ASTContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/Scope.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/Type.h"
#include "slang/syntax/AllSyntax.h"

#include <span>
#include <string_view>

namespace enzan::frontend::sv {

namespace ast = slang::ast;
namespace syntax = slang::syntax;

namespace {

/// True when `expression` takes its type from what it is connected to, so that it has none to give:
/// `'{a, b}`, `{<<8{a}}`, or one of them in parentheses or behind a condition.
bool takesType(const syntax::ExpressionSyntax& expression) {
    switch (expression.kind) {
    case syntax::SyntaxKind::ParenthesizedExpression:
        return takesType(*expression.as<syntax::ParenthesizedExpressionSyntax>().expression);
    case syntax::SyntaxKind::ConditionalExpression: {
        const auto& conditional = expression.as<syntax::ConditionalExpressionSyntax>();
        return takesType(*conditional.left) || takesType(*conditional.right);
    }
    case syntax::SyntaxKind::AssignmentPatternExpression:
        return expression.as<syntax::AssignmentPatternExpressionSyntax>().type == nullptr;
    case syntax::SyntaxKind::StreamingConcatenationExpression:
    case syntax::SyntaxKind::TaggedUnionExpression: return true;
    default: return false;
    }
}

/// The type of `expression` in `context`, or null when it has none of its own.
const ast::Type* typeOf(const syntax::PropertyExprSyntax& expression,
                        const ast::ASTContext& context) {
    const syntax::ExpressionSyntax* simple = context.requireSimpleExpr(expression);
    if (simple == nullptr || takesType(*simple)) return nullptr;
    const ast::Expression& bound = ast::Expression::bind(*simple, context);
    return bound.bad() ? nullptr : &*bound.type;
}

/// The type of what `name` names in `scope`, as `.name` connects a port to it, or null.
const ast::Type* typeOf(std::string_view name, const ast::Scope& scope) {
    const ast::Symbol* found = ast::Lookup::unqualified(scope, name);
    if (found == nullptr || !found->isValue()) return nullptr;
    return &found->as<ast::ValueSymbol>().getType();
}

} // namespace

const ast::Type* connectedType(const ast::InstanceSymbol& instance, std::size_t port) {
    const ast::Scope* scope = instance.getParentScope();
    const syntax::SyntaxNode* node = instance.getSyntax();
    // An instance of an array of them connects its part of what the array is connected to, which
    // slang takes apart by the port's type.
    if (scope == nullptr || scope->asSymbol().kind == ast::SymbolKind::InstanceArray
        || node == nullptr || node->kind != syntax::SyntaxKind::HierarchicalInstance)
        return nullptr;
    const std::span<const ast::Symbol* const> ports = instance.body.getPortList();
    if (port >= ports.size()) return nullptr;

    const ast::ASTContext context(*scope, ast::LookupLocation::after(instance));
    std::size_t place = 0;
    for (const syntax::PortConnectionSyntax* connection :
         node->as<syntax::HierarchicalInstanceSyntax>().connections) {
        if (connection->kind == syntax::SyntaxKind::OrderedPortConnection) {
            if (place == port)
                return typeOf(*connection->as<syntax::OrderedPortConnectionSyntax>().expr, context);
        } else if (connection->kind == syntax::SyntaxKind::NamedPortConnection) {
            const auto& named = connection->as<syntax::NamedPortConnectionSyntax>();
            if (named.name.valueText() == ports[port]->name) {
                if (named.expr != nullptr) return typeOf(*named.expr, context);
                return named.openParen ? nullptr : typeOf(named.name.valueText(), *scope);
            }
        }
        ++place;
    }
    return nullptr;
}

bool differsInShapeOnly(const ast::Type& formal, const ast::Type& actual) {
    const auto plain = [](const ast::Type& type) {
        return type.isFixedSize() && !type.isUnpackedUnion() && !type.isFloating();
    };
    return !formal.isAssignmentCompatible(actual) && plain(formal) && plain(actual)
           && formal.getBitstreamWidth() == actual.getBitstreamWidth();
}

} // namespace enzan::frontend::sv

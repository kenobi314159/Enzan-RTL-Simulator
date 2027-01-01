// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/sv/ProcessTranslator.h"

#include "eir/BitOps.h"
#include "eir/BitVector.h"
#include "eir/Instruction.h"
#include "eir/Udp.h"
#include "frontend/sv/DeadCode.h"
#include "frontend/sv/SvIntConversion.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Expression.h"
#include "slang/ast/Scope.h"
#include "slang/ast/SemanticFacts.h"
#include "slang/ast/Statement.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/Operator.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/LoopStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/Type.h"
#include "slang/numeric/SVInt.h"
#include "slang/numeric/Time.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace enzan::frontend::sv {

namespace ast = slang::ast;

namespace {

/// The value of `symbol` when it names a constant rather than state: a parameter, a specparam or
/// an enumeration's member. A specparam (IEEE 1800 section 6.20.5) is a constant only SDF
/// annotation could change, which Enzan does not do, so it is read as a parameter is.
const slang::ConstantValue* constantOf(const ast::ValueSymbol& symbol) {
    switch (symbol.kind) {
    case slang::ast::SymbolKind::Parameter: return &symbol.as<ast::ParameterSymbol>().getValue();
    case slang::ast::SymbolKind::Specparam: return &symbol.as<ast::SpecparamSymbol>().getValue();
    case slang::ast::SymbolKind::EnumValue: return &symbol.as<ast::EnumValueSymbol>().getValue();
    default: return nullptr;
    }
}

/// Ten to the `exponent`, which no difference between two time units Enzan counts takes past 64
/// bits.
std::uint64_t powerOfTen(int exponent) {
    std::uint64_t value = 1;
    for (int count = 0; count < exponent; ++count) value *= 10;
    return value;
}

/// `value` times ten to the `exponent`, or nothing when that does not fit 64 bits.
std::optional<std::uint64_t> scaledUp(std::uint64_t value, int exponent) {
    for (int count = 0; count < exponent; ++count) {
        if (value > std::numeric_limits<std::uint64_t>::max() / 10) return std::nullopt;
        value *= 10;
    }
    return value;
}

/// A power of ten of a second as slang's time value: -8 is `10ns`.
slang::TimeScaleValue timeValueOf(std::int8_t exponent) {
    const int unit = std::clamp((2 - exponent) / 3, 0, 5);
    const int magnitude = exponent + (3 * unit);
    slang::TimeScaleMagnitude scaled = slang::TimeScaleMagnitude::One;
    if (magnitude == 1) scaled = slang::TimeScaleMagnitude::Ten;
    if (magnitude >= 2) scaled = slang::TimeScaleMagnitude::Hundred;
    return {static_cast<slang::TimeUnit>(unit), scaled};
}

/// `count` of a unit ten to the `exponent` seconds, as a diagnostic shows it: `1500ps`.
std::string timeText(std::uint64_t count, std::int8_t exponent) {
    const slang::TimeScaleValue unit = timeValueOf(exponent);
    if (unit.magnitude == slang::TimeScaleMagnitude::One)
        return std::format("{}{}", count, slang::timeUnitToSuffix(unit.unit));
    return std::format("{}x{}", count, unit.toString());
}

/// Maps a slang edge to Enzan's.
std::optional<eir::EdgeKind> toEdgeKind(ast::EdgeKind edge) {
    switch (edge) {
    case ast::EdgeKind::None: return eir::EdgeKind::AnyChange;
    case ast::EdgeKind::PosEdge: return eir::EdgeKind::Posedge;
    case ast::EdgeKind::NegEdge: return eir::EdgeKind::Negedge;
    case ast::EdgeKind::BothEdges: return eir::EdgeKind::AnyChange;
    }
    return std::nullopt;
}

/// The string literal `expression` is, under any conversions slang wrapped it in, or null.
///
/// A literal passed where a `string` is expected arrives converted to one, and a system task
/// that reads its format or file name from a literal has to see through that.
const ast::StringLiteral* stringLiteralOf(const ast::Expression& expression) {
    const ast::Expression* current = &expression;
    while (current->kind == ast::ExpressionKind::Conversion)
        current = &current->as<ast::ConversionExpression>().operand();
    return current->kind == ast::ExpressionKind::StringLiteral ? &current->as<ast::StringLiteral>()
                                                               : nullptr;
}

/// True when evaluating `expression` can change something: an assignment, an increment or a
/// decrement, or a call, other than to a system function that only computes. An operand the
/// language may leave unevaluated must not be evaluated when this holds, since its effect
/// would show; one for which it does not can be, and is cheaper to.
bool hasSideEffects(const ast::Expression& expression) {
    bool found = false;
    expression.visit(
        ast::makeVisitor([&found](auto&, const ast::AssignmentExpression&) { found = true; },
                         [&found](auto& visitor, const ast::UnaryExpression& unary) {
                             switch (unary.op) {
                             case ast::UnaryOperator::Preincrement:
                             case ast::UnaryOperator::Predecrement:
                             case ast::UnaryOperator::Postincrement:
                             case ast::UnaryOperator::Postdecrement: found = true; break;
                             default: visitor.visitDefault(unary); break;
                             }
                         },
                         [&found](auto& visitor, const ast::CallExpression& call) {
                             static constexpr std::array PureFunctions{
                                 std::string_view("$bits"),       std::string_view("$clog2"),
                                 std::string_view("$signed"),     std::string_view("$unsigned"),
                                 std::string_view("$countones"),  std::string_view("$onehot"),
                                 std::string_view("$onehot0"),    std::string_view("$isunknown"),
                                 std::string_view("$time"),       std::string_view("$stime"),
                                 std::string_view("$realtime"),   std::string_view("$rtoi"),
                                 std::string_view("$itor"),       std::string_view("$realtobits"),
                                 std::string_view("$bitstoreal"), std::string_view("$ln"),
                                 std::string_view("$log10"),      std::string_view("$exp"),
                                 std::string_view("$sqrt"),       std::string_view("$floor"),
                                 std::string_view("$ceil"),       std::string_view("$sin"),
                                 std::string_view("$cos"),        std::string_view("$tan"),
                                 std::string_view("$asin"),       std::string_view("$acos"),
                                 std::string_view("$atan"),       std::string_view("$sinh"),
                                 std::string_view("$cosh"),       std::string_view("$tanh"),
                                 std::string_view("$asinh"),      std::string_view("$acosh"),
                                 std::string_view("$atanh"),      std::string_view("$pow"),
                                 std::string_view("$atan2"),      std::string_view("$hypot")};
                             if (!call.isSystemCall()
                                 || std::ranges::find(PureFunctions, call.getSubroutineName())
                                        == PureFunctions.end()) {
                                 found = true;
                                 return;
                             }
                             visitor.visitDefault(call);
                         }));
    return found;
}

} // namespace

std::string kindName(std::string_view kind) {
    std::string words;
    for (const char character : kind) {
        if (std::isupper(static_cast<unsigned char>(character)) != 0) {
            if (!words.empty()) words += ' ';
            words += static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        } else {
            words += character;
        }
    }
    return words;
}

std::int8_t timeExponentOf(const slang::TimeScaleValue& value) noexcept {
    int exponent = -3 * static_cast<int>(value.unit);
    if (value.magnitude == slang::TimeScaleMagnitude::Ten) exponent += 1;
    if (value.magnitude == slang::TimeScaleMagnitude::Hundred) exponent += 2;
    return static_cast<std::int8_t>(exponent);
}

const ast::SubroutineSymbol* staticSubroutineOf(const ast::ValueSymbol& symbol) {
    if (symbol.kind != slang::ast::SymbolKind::Variable) return nullptr;
    const auto& variable = symbol.as<ast::VariableSymbol>();
    if (variable.lifetime != ast::VariableLifetime::Static) return nullptr;

    for (const ast::Scope* scope = variable.getParentScope(); scope != nullptr;) {
        const ast::Symbol& parent = scope->asSymbol();
        if (parent.kind == slang::ast::SymbolKind::StatementBlock) {
            scope = parent.getParentScope();
            continue;
        }
        if (parent.kind != slang::ast::SymbolKind::Subroutine) return nullptr;
        const auto& subroutine = parent.as<ast::SubroutineSymbol>();
        return subroutine.returnValVar == &variable ? nullptr : &subroutine;
    }
    return nullptr;
}

std::vector<std::uint32_t> realOffsets(ModuleContext& module, const ast::Type& type) {
    const ast::Type& canonical = type.getCanonicalType();
    if (canonical.isFloating()) return {0};

    // An array's are its element's, once for each element; a struct's its fields', the first
    // field highest.
    std::vector<std::uint32_t> offsets;
    if (canonical.kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
        const auto& array = canonical.as<ast::FixedSizeUnpackedArrayType>();
        const std::vector<std::uint32_t> inElement = realOffsets(module, array.elementType);
        const std::optional<eir::Type> element = module.convertType(array.elementType);
        if (inElement.empty() || !element.has_value()) return {};
        for (std::uint32_t index = 0; index < array.range.width(); ++index) {
            for (const std::uint32_t offset : inElement)
                offsets.push_back(index * element->bitWidth() + offset);
        }
    } else if (canonical.kind == slang::ast::SymbolKind::UnpackedStructType) {
        const std::optional<eir::Type> whole = module.convertType(canonical);
        if (!whole.has_value()) return {};
        std::uint32_t low = whole->bitWidth();
        for (const ast::FieldSymbol* field : canonical.as<ast::UnpackedStructType>().fields) {
            const std::optional<eir::Type> member = module.convertType(field->getType());
            if (!member.has_value()) return {};
            low -= member->bitWidth();
            for (const std::uint32_t offset : realOffsets(module, field->getType()))
                offsets.push_back(low + offset);
        }
    }
    return offsets;
}

ProcessTranslator::ProcessTranslator(ModuleContext& owner, eir::ProcessKind kind, std::string name,
                                     SourceLocation location)
    : module(&owner) {
    process.kind = kind;
    process.name = std::move(name);
    process.location = location;
    newBlock("entry");
    current = 0;
}

// ---------------------------------------------------------------------------
// Emission helpers
// ---------------------------------------------------------------------------

std::uint32_t ProcessTranslator::newRegister(eir::Type type) {
    process.registerTypes.push_back(type);
    return static_cast<std::uint32_t>(process.registerTypes.size() - 1);
}

std::uint32_t ProcessTranslator::newBlock(std::string label) {
    eir::BasicBlock block;
    block.label = std::move(label);
    process.blocks.push_back(std::move(block));
    return static_cast<std::uint32_t>(process.blocks.size() - 1);
}

void ProcessTranslator::emit(const eir::Instruction& instruction) {
    // Every instruction is stamped with the statement being translated, which is the whole of
    // what source stepping and a line breakpoint need. Doing it here rather than at each of
    // the hundred call sites is the only way it stays true: a single emission that forgot
    // would be a line the debugger can never stop on, and nothing about the simulation would
    // look wrong.
    eir::Instruction stamped = instruction;
    stamped.location = currentStatement;
    process.blocks[current].instructions.push_back(stamped);
}

std::uint32_t ProcessTranslator::addConstant(const eir::BitVector& value) {
    process.constants.push_back(value);
    return static_cast<std::uint32_t>(process.constants.size() - 1);
}

std::uint32_t ProcessTranslator::addString(std::string text) {
    process.strings.push_back(std::move(text));
    return static_cast<std::uint32_t>(process.strings.size() - 1);
}

void ProcessTranslator::selectBlock(std::uint32_t block) {
    current = block;
}

bool ProcessTranslator::currentBlockTerminated() const {
    const eir::BasicBlock& block = process.blocks[current];
    return !block.instructions.empty() && eir::isTerminator(block.instructions.back().opcode);
}

void ProcessTranslator::noteRead(std::uint32_t objectIndex) {
    reads.push_back(objectIndex);
}

bool ProcessTranslator::noteWrite(std::uint32_t objectIndex, std::int64_t lowBit,
                                  std::int64_t width) {
    const std::int64_t objectWidth = module->definition().objects[objectIndex].type.bitWidth();
    const std::int64_t low = std::max<std::int64_t>(lowBit, 0);
    const std::int64_t end = std::min(lowBit + width, objectWidth);
    if (end <= low) return false;

    writes.push_back(eir::WriteExtent{.objectIndex = objectIndex,
                                      .lowBit = static_cast<std::uint32_t>(low),
                                      .width = static_cast<std::uint32_t>(end - low)});
    return true;
}

void ProcessTranslator::noteWholeWrite(std::uint32_t objectIndex) {
    writes.push_back(eir::WriteExtent::whole(
        objectIndex, module->definition().objects[objectIndex].type.bitWidth()));
}

std::pair<std::int64_t, std::int64_t>
ProcessTranslator::reachOfSelect(const ast::Expression& index, std::int32_t rangeLow,
                                 std::uint32_t elementBits, std::uint32_t width, bool downward,
                                 std::uint32_t objectWidth) {
    const std::uint32_t indexBits = index.type->getBitWidth();
    if (indexBits == 0 || indexBits >= 32) return {0, objectWidth};

    const bool isSigned = index.type->isSigned();
    const std::int64_t lowest = isSigned ? -(std::int64_t{1} << (indexBits - 1)) : 0;
    const std::int64_t highest =
        isSigned ? (std::int64_t{1} << (indexBits - 1)) - 1 : (std::int64_t{1} << indexBits) - 1;

    // Element positions are clamped to one past either end of the object before they are
    // scaled, which keeps the product inside 64 bits for any element width and changes
    // nothing that survives the clamp to the object afterwards.
    const std::int64_t elements = objectWidth / std::max<std::uint32_t>(elementBits, 1);
    const auto bitOf = [&](std::int64_t position) {
        const std::int64_t clamped =
            std::clamp<std::int64_t>(position - rangeLow, -elements - 1, elements + 1);
        const std::int64_t bit = clamped * elementBits;
        return downward ? bit - static_cast<std::int64_t>(width) + 1 : bit;
    };

    const std::int64_t low = bitOf(lowest);
    return {low, bitOf(highest) + width - low};
}

ProcessTranslator::Value ProcessTranslator::coerce(const Value& value, eir::Type type) {
    // Between a real and an integer, a conversion, which rounds a real halfway away from zero
    // (IEEE 1800 section 6.12.2).
    if (value.type.isReal() != type.isReal()) {
        const std::uint32_t result = newRegister(type);
        eir::Instruction instruction = eir::Instruction::make(
            eir::Opcode::Convert, eir::Operand::reg(result), eir::Operand::reg(value.reg));
        instruction.isSigned = value.type.isSigned();
        emit(instruction);
        return {.reg = result, .type = type};
    }
    if (value.type.isReal() || value.type.bitWidth() == type.bitWidth())
        return {.reg = value.reg, .type = type};

    const std::uint32_t result = newRegister(type);
    eir::Instruction instruction = eir::Instruction::make(
        type.bitWidth() < value.type.bitWidth() ? eir::Opcode::Truncate : eir::Opcode::Extend,
        eir::Operand::reg(result), eir::Operand::reg(value.reg));
    instruction.isSigned = value.type.isSigned();
    emit(instruction);
    return {.reg = result, .type = type};
}

ProcessTranslator::Value ProcessTranslator::coerceState(const Value& value, eir::Type type) {
    if (type.isFourState() || type.isReal()) return value;

    // Assigning an unknown value into a two-state object turns X and Z into zero, which
    // IEEE 1800 requires. Emitted unconditionally for a two-state target rather than only
    // when the source might be unknown, because proving it cannot be is the optimiser's
    // job and there is no optimiser yet.
    const std::uint32_t result = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::CoerceTwoState, eir::Operand::reg(result),
                                eir::Operand::reg(value.reg)));
    return {.reg = result, .type = type};
}

ProcessTranslator::Value ProcessTranslator::realConstant(double value) {
    const std::uint32_t result = newRegister(eir::Type::real());
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(
                                    std::bit_cast<std::uint64_t>(value), 64)))));
    return {.reg = result, .type = eir::Type::real()};
}

ProcessTranslator::Value ProcessTranslator::truthOf(const Value& value) {
    if (!value.type.isReal()) return value;
    const Value zero = realConstant(0.0);
    const std::uint32_t result = newRegister(eir::Type::logic());
    emit(eir::Instruction::make(eir::Opcode::NotEqual, eir::Operand::reg(result),
                                eir::Operand::reg(value.reg), eir::Operand::reg(zero.reg)));
    return {.reg = result, .type = eir::Type::logic()};
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateCondition(const ast::Expression& condition) {
    const std::optional<Value> value = translateExpression(condition);
    if (!value.has_value()) return std::nullopt;
    return truthOf(*value);
}

void ProcessTranslator::setSensitivity(std::vector<eir::SensitivityEntry> sensitivity) {
    process.sensitivity = std::move(sensitivity);
    for (const eir::SensitivityEntry& entry : process.sensitivity) noteRead(entry.objectIndex);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::foldThroughReals(const ast::Expression& expression, const eir::Type& type) {
    ast::EvalContext context(module->evaluationScope());
    const slang::ConstantValue value = expression.eval(context);
    if (!value.isInteger()) return std::nullopt;
    const std::optional<eir::BitVector> bits = module->constantBits(value, *expression.type);
    if (!bits.has_value()) return std::nullopt;

    const std::uint32_t index = addConstant(*bits);
    const std::uint32_t result = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(index)));
    return Value{.reg = result, .type = type};
}

std::optional<std::uint64_t> ProcessTranslator::constantDelay(const ast::Expression& amount,
                                                              bool& constant) {
    const slang::TimeScale scale = timeScaleHere();
    const std::int8_t unit = timeExponentOf(scale.base);
    const std::int8_t precision = timeExponentOf(scale.precision);
    const std::int8_t run = module->runTimeUnit();

    ast::EvalContext context(module->evaluationScope());
    const slang::ConstantValue value = amount.eval(context);
    constant = value.isInteger() || value.isReal();
    if (!constant) return std::nullopt;

    // The delay as a count of the scope's precision, which the language rounds it to.
    std::optional<std::uint64_t> counts;
    bool negative = false;
    if (value.isInteger()) {
        const slang::SVInt& integer = value.integer();
        if (integer.hasUnknown()) {
            counts = 0;
        } else if (integer.isSigned() && integer.isNegative()) {
            negative = true;
        } else if (const std::optional<std::uint64_t> whole = integer.as<std::uint64_t>()) {
            counts = scaledUp(*whole, unit - precision);
        }
    } else {
        const double real = value.real();
        negative = real < 0;
        const long double inPrecision =
            std::round(static_cast<long double>(real)
                       * static_cast<long double>(powerOfTen(unit - precision)));
        if (!negative && inPrecision < 0x1p64L) counts = static_cast<std::uint64_t>(inPrecision);
    }
    if (negative) {
        module->reportUnsupported(amount.sourceRange.start(), "a negative delay");
        failed = true;
        return std::nullopt;
    }

    // Then as a count of the run's unit, which a coarser one rounds to the nearest, a half
    // up, as a simulator run at a coarser precision rounds.
    std::optional<std::uint64_t> ticks;
    if (counts.has_value() && precision >= run) {
        ticks = scaledUp(*counts, precision - run);
    } else if (counts.has_value()) {
        const std::uint64_t divisor = powerOfTen(run - precision);
        const std::uint64_t remainder = *counts % divisor;
        const std::uint64_t rounded =
            (*counts / divisor) + (remainder >= divisor - remainder ? 1 : 0);
        if (remainder != 0) {
            module->reportRoundedDelay(amount.sourceRange.start(), timeText(*counts, precision),
                                       timeText(rounded, run));
        }
        ticks = rounded;
    }
    if (!ticks.has_value()) {
        module->reportUnsupported(amount.sourceRange.start(),
                                  "a delay longer than a run can count in its time unit");
        failed = true;
        return std::nullopt;
    }
    return ticks;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateDelay(const ast::Expression& amount) {
    bool constant = false;
    const std::optional<std::uint64_t> ticks = constantDelay(amount, constant);
    if (constant) {
        if (!ticks.has_value()) return std::nullopt;
        const eir::Type type = eir::Type::bits(64, false, false);
        const std::uint32_t index = addConstant(eir::BitVector::fromUInt64(*ticks, 64));
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(index)));
        return Value{.reg = result, .type = type};
    }

    const slang::TimeScale scale = timeScaleHere();
    const std::int8_t unit = timeExponentOf(scale.base);
    const std::int8_t precision = timeExponentOf(scale.precision);
    const std::int8_t run = module->runTimeUnit();

    // Known only as the process runs: a count of the scope's unit, so a whole number of its
    // precision, scaled to the run's.
    std::optional<Value> counted = translateExpression(amount);
    if (!counted.has_value()) return counted;

    // A real counts the scope's unit too, but in fractions of it: rounded to a whole number of
    // the scope's precision, which is then the count to scale.
    if (counted->type.isReal()) {
        const Value factor = realConstant(static_cast<double>(powerOfTen(unit - precision)));
        const std::uint32_t scaled = newRegister(eir::Type::real());
        emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(scaled),
                                    eir::Operand::reg(counted->reg),
                                    eir::Operand::reg(factor.reg)));
        counted = coerce(Value{.reg = scaled, .type = eir::Type::real()},
                         eir::Type::bits(64, false, false));
        if (precision > run) {
            return offsetArithmetic(
                eir::Opcode::Multiply, *counted,
                offsetConstant(static_cast<std::int64_t>(powerOfTen(precision - run))));
        }
        if (precision < run) {
            const std::uint64_t divisor = powerOfTen(run - precision);
            const Value rounded = offsetArithmetic(
                eir::Opcode::Add, *counted, offsetConstant(static_cast<std::int64_t>(divisor / 2)));
            return offsetArithmetic(eir::Opcode::Divide, rounded,
                                    offsetConstant(static_cast<std::int64_t>(divisor)));
        }
        return counted;
    }
    if (unit == run) return counted;
    const Value wide = coerce(*counted, eir::Type::bits(64, false, counted->type.isFourState()));
    if (unit > run) {
        return offsetArithmetic(eir::Opcode::Multiply, wide,
                                offsetConstant(static_cast<std::int64_t>(powerOfTen(unit - run))));
    }
    const std::uint64_t divisor = powerOfTen(run - unit);
    const Value rounded = offsetArithmetic(eir::Opcode::Add, wide,
                                           offsetConstant(static_cast<std::int64_t>(divisor / 2)));
    return offsetArithmetic(eir::Opcode::Divide, rounded,
                            offsetConstant(static_cast<std::int64_t>(divisor)));
}

slang::TimeScale ProcessTranslator::timeScaleHere() const {
    const ast::Scope* scope = nullptr;
    if (!inlineFrames.empty())
        scope = inlineFrames.back().subroutine;
    else if (const auto* body = module->evaluationScope().as_if<ast::InstanceBodySymbol>())
        scope = body;
    if (scope != nullptr) {
        if (std::optional<slang::TimeScale> found = scope->getTimeScale()) return *found;
    }

    // Only a run's unit slang has no name for leaves a scope without one: the run's own.
    const slang::TimeScaleValue run = timeValueOf(module->runTimeUnit());
    return {run, run};
}

std::uint32_t ProcessTranslator::addSysCall(eir::SysTaskCall call) {
    call.timeUnit = timeExponentOf(timeScaleHere().base);
    process.sysCalls.push_back(std::move(call));
    return static_cast<std::uint32_t>(process.sysCalls.size() - 1);
}

std::optional<eir::SensitivityEntry>
ProcessTranslator::eventEntry(const ast::Expression& expression, ast::EdgeKind edge) {
    const std::optional<eir::EdgeKind> kind = toEdgeKind(edge);
    if (!kind.has_value()) return std::nullopt;

    const ast::Expression* reference = &expression;
    while (reference->kind == ast::ExpressionKind::Conversion)
        reference = &reference->as<ast::ConversionExpression>().operand();

    switch (reference->kind) {
    case ast::ExpressionKind::NamedValue:
    case ast::ExpressionKind::HierarchicalValue: {
        const ast::ValueSymbol& symbol = reference->as<ast::ValueExpressionBase>().symbol;
        if (localFor(symbol) != nullptr) return std::nullopt;
        const std::optional<std::uint32_t> objectIndex = module->objectFor(symbol);
        if (!objectIndex.has_value()) return std::nullopt;
        noteRead(*objectIndex);
        return eir::SensitivityEntry{.objectIndex = *objectIndex, .edge = *kind};
    }

    case ast::ExpressionKind::ElementSelect:
    case ast::ExpressionKind::RangeSelect:
    case ast::ExpressionKind::MemberAccess: {
        // A constant select places its window without emitting anything, which is what lets a
        // block header's event control be read before the body exists.
        const std::optional<Location> location = locate(*reference);
        if (!location.has_value() || !location->inObject() || location->outOfRange
            || !location->constantLow.has_value())
            return std::nullopt;
        noteRead(location->objectIndex);
        return eir::SensitivityEntry{.objectIndex = location->objectIndex,
                                     .edge = *kind,
                                     .lowBit = static_cast<std::uint32_t>(*location->constantLow),
                                     .width = location->type.bitWidth()};
    }

    default: return std::nullopt;
    }
}

std::optional<eir::SensitivityEntry>
ProcessTranslator::eventValueEntry(const ast::Expression& expression, ast::EdgeKind edge) {
    // An event on an expression is a change of its value, or an edge of it (IEEE 1800 section
    // 9.4.2), so it is an event on an object a continuous assignment keeps at that value, which
    // changes exactly when the value does. The assignment is the module's, so it cannot read the
    // process's own variables, and evaluating it again must change nothing.
    const std::optional<eir::EdgeKind> kind = toEdgeKind(edge);
    if (!kind.has_value() || hasSideEffects(expression)) return std::nullopt;
    bool readsLocal = false;
    expression.visit(ast::makeVisitor([&](auto&, const ast::NamedValueExpression& named) {
        if (localFor(named.symbol) != nullptr) readsLocal = true;
    }));
    if (readsLocal) return std::nullopt;

    const std::optional<std::uint32_t> held = module->addEventValue(expression);
    if (!held.has_value()) {
        failed = true;
        return std::nullopt;
    }
    noteRead(*held);
    return eir::SensitivityEntry{.objectIndex = *held, .edge = *kind};
}

eir::Process ProcessTranslator::take() {
    std::ranges::sort(reads);
    reads.erase(std::ranges::unique(reads).begin(), reads.end());
    eir::normaliseWriteSet(writes);

    std::ranges::sort(overrides);
    overrides.erase(std::ranges::unique(overrides).begin(), overrides.end());

    process.readSet = reads;
    process.writeSet = writes;
    process.overrideSet = overrides;
    return std::move(process);
}

// ---------------------------------------------------------------------------
// Entry points
// ---------------------------------------------------------------------------

bool ProcessTranslator::translateBody(const ast::Statement& body) {
    if (!translateStatement(body)) return false;

    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));

    return !failed;
}

bool ProcessTranslator::translateExpressionInto(std::uint32_t objectIndex,
                                                const ast::Expression& expression,
                                                const ast::TimingControl* delay) {
    if (delay != nullptr && !setContinuousDelay(*delay)) return false;
    const std::optional<Value> value = translateExpression(expression);
    if (!value.has_value()) return false;

    const eir::Type objectType = module->definition().objects[objectIndex].type;
    const Value widened = coerce(*value, objectType);
    const Value stored = coerceState(widened, objectType);

    noteWholeWrite(objectIndex);
    if (!emitWholeStore(objectIndex, stored.reg, false)) return false;

    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));

    return !failed;
}

bool ProcessTranslator::translateObjectInto(const ast::Expression& target,
                                            std::uint32_t objectIndex) {
    const eir::Type objectType = module->definition().objects[objectIndex].type;
    const std::uint32_t source = newRegister(objectType);

    noteRead(objectIndex);
    emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(source),
                                eir::Operand::object(objectIndex)));

    if (!assignTo(target, Value{.reg = source, .type = objectType}, false)) return false;

    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));

    return !failed;
}

bool ProcessTranslator::translateOverride(std::uint32_t objectIndex, const ast::Expression& value) {
    const std::optional<Value> translated = translateExpression(value);
    if (!translated.has_value()) return false;

    const eir::Type objectType = module->definition().objects[objectIndex].type;
    const Value stored = coerceState(coerce(*translated, objectType), objectType);
    overrides.push_back(objectIndex);
    emit(eir::Instruction::make(eir::Opcode::Override, {}, eir::Operand::object(objectIndex),
                                eir::Operand::reg(stored.reg)));
    emit(eir::Instruction::make(eir::Opcode::Return));
    return !failed;
}

void ProcessTranslator::inferSensitivityFromReads() {
    std::ranges::sort(reads);
    reads.erase(std::ranges::unique(reads).begin(), reads.end());

    process.sensitivity.clear();
    process.sensitivity.reserve(reads.size());
    for (const std::uint32_t objectIndex : reads) {
        if (module->definition().objects[objectIndex].subroutineStatic) continue;
        process.sensitivity.push_back(
            eir::SensitivityEntry{.objectIndex = objectIndex, .edge = eir::EdgeKind::AnyChange});
    }
}

bool ProcessTranslator::setContinuousDelay(const ast::TimingControl& delay) {
    // One delay, or a rise, fall and turn-off triple, which delays each value by its own.
    std::array<const ast::Expression*, 3> amounts{};
    if (delay.kind == ast::TimingControlKind::Delay) {
        amounts[0] = &delay.as<ast::DelayControl>().expr;
    } else if (delay.kind == ast::TimingControlKind::Delay3) {
        const auto& triple = delay.as<ast::Delay3Control>();
        amounts = {&triple.expr1, triple.expr2, triple.expr3};
    }
    if (amounts[0] == nullptr) {
        module->reportUnsupported(delay.sourceRange.start(), "this kind of delay");
        return false;
    }
    if (amounts[1] == nullptr) {
        const std::optional<Value> ticks = translateDelay(*amounts[0]);
        if (!ticks.has_value()) return false;
        storeDelay = ticks->reg;
        return true;
    }

    std::array<std::uint64_t, 3> ticks{};
    for (std::size_t index = 0; index < 3; ++index) {
        if (amounts[index] == nullptr) continue;
        bool constant = false;
        const std::optional<std::uint64_t> counted = constantDelay(*amounts[index], constant);
        if (!constant) {
            module->reportUnsupported(amounts[index]->sourceRange.start(),
                                      "separate rise, fall and turn-off delays known only as the "
                                      "design runs");
            failed = true;
        }
        if (!counted.has_value()) return false;
        ticks[index] = *counted;
    }
    // Two give the turn-off delay as the shorter of them.
    if (amounts[2] == nullptr) ticks[2] = std::min(ticks[0], ticks[1]);

    const std::uint32_t rise = newRegister(eir::Type::bits(64, false, false));
    emit(eir::Instruction::make(
        eir::Opcode::LoadConstant, eir::Operand::reg(rise),
        eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(ticks[0], 64)))));
    storeDelay = rise;
    if (ticks[1] != ticks[0] || ticks[2] != ticks[0]) transitionDelays = ticks;
    return true;
}

std::optional<std::uint32_t> ProcessTranslator::storeDelayFor(std::uint32_t stored,
                                                              std::uint32_t width) {
    if (!transitionDelays.has_value()) return storeDelay;
    const eir::Type time = eir::Type::bits(64, false, false);
    const auto ticks = [&](std::uint64_t value) {
        const std::uint32_t result = newRegister(time);
        emit(eir::Instruction::make(
            eir::Opcode::LoadConstant, eir::Operand::reg(result),
            eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(value, 64)))));
        return result;
    };
    const auto is = [&](eir::Logic level) {
        std::uint32_t levelRegister = 0;
        if (width == 1) {
            levelRegister = constantRegister(level);
        } else {
            levelRegister = newRegister(eir::Type::bits(width, false, true));
            emit(eir::Instruction::make(
                eir::Opcode::LoadConstant, eir::Operand::reg(levelRegister),
                eir::Operand::constant(addConstant(eir::BitVector::filled(width, level)))));
        }
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::CaseEqual, eir::Operand::reg(result),
                                    eir::Operand::reg(stored), eir::Operand::reg(levelRegister)));
        return result;
    };
    const auto select = [&](std::uint32_t condition, std::uint32_t whenTrue,
                            std::uint32_t whenFalse) {
        const std::uint32_t result = newRegister(time);
        emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(result),
                                    eir::Operand::reg(condition), eir::Operand::reg(whenTrue),
                                    eir::Operand::reg(whenFalse)));
        return result;
    };
    const auto [rise, fall, turnOff] = *transitionDelays;
    if (width > 1) {
        return select(is(eir::Logic::HighZ), ticks(turnOff),
                      select(is(eir::Logic::Zero), ticks(fall), ticks(rise)));
    }
    const std::uint32_t toUnknown = ticks(std::min({rise, fall, turnOff}));
    return select(is(eir::Logic::One), ticks(rise),
                  select(is(eir::Logic::Zero), ticks(fall),
                         select(is(eir::Logic::HighZ), ticks(turnOff), toUnknown)));
}

bool ProcessTranslator::translateContinuousAssignment(const ast::Expression& assignment,
                                                      const ast::TimingControl* delay) {
    if (delay != nullptr && !setContinuousDelay(*delay)) return false;

    if (!translateExpression(assignment).has_value() && failed) return false;

    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));

    return !failed;
}

bool ProcessTranslator::translateGate(const ast::PrimitiveInstanceSymbol& gate) {
    const ast::TimingControl* delay = gate.getDelay();
    if (delay != nullptr && !setContinuousDelay(*delay)) return false;

    // slang binds an output as the target of an assignment it builds, and an input converted to
    // one bit of `logic`; an unconnected terminal is null.
    std::vector<const ast::Expression*> terminals;
    for (const ast::Expression* connection : gate.getPortConnections()) {
        if (connection != nullptr && connection->kind == ast::ExpressionKind::Assignment)
            connection = &connection->as<ast::AssignmentExpression>().left();
        terminals.push_back(connection);
    }
    const auto input = [&](const ast::Expression* terminal) -> std::optional<Value> {
        if (terminal == nullptr)
            return Value{.reg = constantRegister(eir::Logic::HighZ), .type = eir::Type::logic()};
        const std::optional<Value> value = translateExpression(*terminal);
        if (!value.has_value()) return std::nullopt;
        return coerce(*value, eir::Type::logic());
    };
    const auto apply = [&](eir::Opcode opcode, std::uint32_t left,
                           std::optional<std::uint32_t> right) {
        const std::uint32_t result = newRegister(eir::Type::logic());
        if (right.has_value()) {
            emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(left),
                                        eir::Operand::reg(*right)));
        } else {
            emit(
                eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(left)));
        }
        return result;
    };
    // What a buffer drives of its input: the input, with `z` read as `x`.
    const auto buffered = [&](std::uint32_t value) {
        return apply(eir::Opcode::Xor, value, constantRegister(eir::Logic::Zero));
    };

    const std::string_view name = gate.primitiveType.name;
    std::vector<const ast::Expression*> outputs;
    std::uint32_t driven = 0;
    if (name == "and" || name == "or" || name == "xor" || name == "nand" || name == "nor"
        || name == "xnor") {
        eir::Opcode opcode = eir::Opcode::Xor;
        if (name == "and" || name == "nand") opcode = eir::Opcode::And;
        if (name == "or" || name == "nor") opcode = eir::Opcode::Or;
        outputs = {terminals.front()};
        for (std::size_t index = 1; index < terminals.size(); ++index) {
            const std::optional<Value> value = input(terminals[index]);
            if (!value.has_value()) return false;
            driven = index == 1 ? buffered(value->reg) : apply(opcode, driven, value->reg);
        }
        if (name == "nand" || name == "nor" || name == "xnor")
            driven = apply(eir::Opcode::Not, driven, std::nullopt);
    } else if (name == "buf" || name == "not") {
        outputs.assign(terminals.begin(), terminals.end() - 1);
        const std::optional<Value> value = input(terminals.back());
        if (!value.has_value()) return false;
        driven = name == "buf" ? buffered(value->reg)
                               : apply(eir::Opcode::Not, value->reg, std::nullopt);
    } else if (name == "bufif0" || name == "bufif1" || name == "notif0" || name == "notif1") {
        outputs = {terminals[0]};
        const std::optional<Value> data = input(terminals[1]);
        if (!data.has_value()) return false;
        const std::optional<Value> control = input(terminals[2]);
        if (!control.has_value()) return false;
        const std::uint32_t passed = name.starts_with("buf")
                                         ? buffered(data->reg)
                                         : apply(eir::Opcode::Not, data->reg, std::nullopt);
        const std::uint32_t released = constantRegister(eir::Logic::HighZ);
        const bool onOne = name.ends_with('1');
        driven = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(driven),
                                    eir::Operand::reg(control->reg),
                                    eir::Operand::reg(onOne ? passed : released),
                                    eir::Operand::reg(onOne ? released : passed)));
    } else if (name == "pullup" || name == "pulldown") {
        outputs = terminals;
        driven = constantRegister(name == "pullup" ? eir::Logic::One : eir::Logic::Zero);
    } else if (name == "nmos" || name == "pmos" || name == "cmos") {
        // A switch passes its input, `z` included, while its control holds it on, and drives
        // `z` while it holds it off. An unknown control merges the two, which is `z` for a `z`
        // input and `x` for any other: the standard's `L` and `H` are no values four states hold.
        // `cmos` is on while either half is, its n-control 1 or its p-control 0.
        outputs = {terminals[0]};
        const std::optional<Value> data = input(terminals[1]);
        if (!data.has_value()) return false;
        const std::optional<Value> control = input(terminals[2]);
        if (!control.has_value()) return false;
        std::uint32_t on = control->reg;
        if (name == "cmos") {
            const std::optional<Value> pControl = input(terminals[3]);
            if (!pControl.has_value()) return false;
            on = apply(eir::Opcode::Or, on, apply(eir::Opcode::Not, pControl->reg, std::nullopt));
        }
        const std::uint32_t released = constantRegister(eir::Logic::HighZ);
        const bool onOne = name != "pmos";
        driven = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(driven),
                                    eir::Operand::reg(on),
                                    eir::Operand::reg(onOne ? data->reg : released),
                                    eir::Operand::reg(onOne ? released : data->reg)));
    } else {
        module->reportUnsupported(gate.location, std::format("the switch '{}'", name));
        return false;
    }

    for (const ast::Expression* output : outputs) {
        if (output == nullptr) continue;
        if (!assignTo(*output, Value{.reg = driven, .type = eir::Type::logic()}, false))
            return false;
    }
    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));
    return !failed;
}

bool ProcessTranslator::translatePrimitive(const ast::PrimitiveInstanceSymbol& instance,
                                           std::optional<std::uint32_t> held) {
    const ast::PrimitiveSymbol& primitive = instance.primitiveType;
    const ast::TimingControl* delay = instance.getDelay();
    if (delay != nullptr && !setContinuousDelay(*delay)) return false;

    std::vector<const ast::Expression*> terminals;
    for (const ast::Expression* connection : instance.getPortConnections()) {
        if (connection != nullptr && connection->kind == ast::ExpressionKind::Assignment)
            connection = &connection->as<ast::AssignmentExpression>().left();
        terminals.push_back(connection);
    }
    const auto inputs = static_cast<std::uint32_t>(terminals.size() - 1);
    if (terminals.size() < 2 || inputs > eir::udp::MaxInputs) {
        module->reportUnsupported(
            instance.location,
            std::format("the user-defined primitive '{}', of {} inputs, more than {}",
                        primitive.name, inputs, eir::udp::MaxInputs));
        failed = true;
        return false;
    }

    // slang gives each row's input fields as one string, an edge in parentheses taking four
    // characters and every other symbol one.
    std::vector<eir::udp::Row> rows;
    rows.reserve(primitive.table.size());
    for (const ast::PrimitiveSymbol::TableEntry& entry : primitive.table) {
        eir::udp::Row row;
        for (std::size_t at = 0; at < entry.inputs.size();) {
            const std::size_t length = entry.inputs[at] == '(' ? 4 : 1;
            const std::optional<eir::udp::Field> field =
                eir::udp::fieldOf(entry.inputs.substr(at, length));
            if (!field.has_value()) {
                module->reportUnsupported(instance.location,
                                          std::format("the table symbol '{}' of '{}'",
                                                      entry.inputs.substr(at, length),
                                                      primitive.name));
                failed = true;
                return false;
            }
            row.inputs.push_back(*field);
            at += length;
        }
        const std::optional<eir::udp::Field> state =
            held.has_value() ? eir::udp::fieldOf(std::string_view(&entry.state, 1))
                             : eir::udp::anyState();
        const std::optional<eir::udp::Output> output = eir::udp::outputOf(entry.output);
        if (!state.has_value() || !output.has_value() || row.inputs.size() != inputs) {
            module->reportUnsupported(instance.location,
                                      std::format("a row of the table of '{}'", primitive.name));
            failed = true;
            return false;
        }
        row.state = *state;
        row.output = *output;
        rows.push_back(std::move(row));
    }
    const std::uint32_t table = addConstant(eir::udp::encode(rows, inputs));

    // The inputs, the first the most significant bit, as a concatenation of them would be.
    const eir::Type inputsType = eir::Type::bits(inputs, false, true);
    const auto splice = [&](std::uint32_t into, std::uint32_t value, std::uint32_t offset) {
        const std::uint32_t at = newRegister(eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(
            eir::Opcode::LoadConstant, eir::Operand::reg(at),
            eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(offset, 32)))));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(into),
                                    eir::Operand::reg(value), eir::Operand::reg(at)));
    };
    const auto zeroOf = [&](eir::Type type) {
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(addConstant(eir::BitVector::filled(
                                        type.bitWidth(), eir::Logic::Zero)))));
        return result;
    };
    const std::uint32_t packed = zeroOf(inputsType);
    for (std::uint32_t input = 0; input < inputs; ++input) {
        std::uint32_t value = constantRegister(eir::Logic::HighZ);
        if (const ast::Expression* terminal = terminals[input + 1]) {
            const std::optional<Value> translated = translateExpression(*terminal);
            if (!translated.has_value()) return false;
            value = coerce(*translated, eir::Type::logic()).reg;
        }
        splice(packed, value, inputs - 1 - input);
    }

    const std::uint32_t output = newRegister(eir::Type::logic());
    if (!held.has_value()) {
        emit(eir::Instruction::make(eir::Opcode::UdpCombinational, eir::Operand::reg(output),
                                    eir::Operand::reg(packed), eir::Operand::constant(table)));
    } else {
        const eir::Type heldType = eir::Type::bits(inputs + 1, false, true);
        const std::uint32_t before = newRegister(heldType);
        noteRead(*held);
        emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(before),
                                    eir::Operand::object(*held)));
        emit(eir::Instruction::make(eir::Opcode::UdpSequential, eir::Operand::reg(output),
                                    eir::Operand::reg(packed), eir::Operand::reg(before),
                                    eir::Operand::constant(table)));

        // What it has now taken, at once, whatever delay its output has.
        const std::uint32_t after = zeroOf(heldType);
        splice(after, packed, 1);
        splice(after, output, 0);
        noteWholeWrite(*held);
        emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(*held),
                                    eir::Operand::reg(after)));
    }

    if (terminals.front() != nullptr
        && !assignTo(*terminals.front(), Value{.reg = output, .type = eir::Type::logic()}, false))
        return false;
    if (!currentBlockTerminated()) emit(eir::Instruction::make(eir::Opcode::Return));
    return !failed;
}

bool ProcessTranslator::translateModulePaths(const OutputPaths& paths) {
    const eir::Type time = eir::Type::bits(64, false, false);
    const eir::Type bit = eir::Type::logic();
    const std::uint32_t outputWidth = module->definition().objects[paths.output].type.bitWidth();

    const auto constant = [&](const eir::BitVector& value, eir::Type type) {
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(addConstant(value))));
        return result;
    };
    const auto timeConstant = [&](std::uint64_t value) {
        return constant(eir::BitVector::fromUInt64(value, 64), time);
    };
    const auto apply = [&](eir::Opcode opcode, eir::Type type, std::uint32_t a, std::uint32_t b) {
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(a),
                                    eir::Operand::reg(b)));
        return result;
    };
    const auto select = [&](std::uint32_t condition, std::uint32_t whenTrue,
                            std::uint32_t whenFalse, eir::Type type) {
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(result),
                                    eir::Operand::reg(condition), eir::Operand::reg(whenTrue),
                                    eir::Operand::reg(whenFalse)));
        return result;
    };
    // A window of an object, at a bit offset known now.
    const auto window = [&](std::uint32_t objectIndex, std::uint32_t lowBit, std::uint32_t width) {
        noteRead(objectIndex);
        const eir::Type type = eir::Type::bits(width, false, true);
        const std::uint32_t result = newRegister(type);
        if (lowBit == 0 && width == module->definition().objects[objectIndex].type.bitWidth()) {
            emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(result),
                                        eir::Operand::object(objectIndex)));
            return result;
        }
        const std::uint32_t at =
            constant(eir::BitVector::fromUInt64(lowBit, 32), eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(eir::Opcode::ReadObjectPart, eir::Operand::reg(result),
                                    eir::Operand::object(objectIndex), eir::Operand::reg(at)));
        return result;
    };
    const auto splice = [&](std::uint32_t into, std::uint32_t value, std::uint32_t offset) {
        const std::uint32_t at =
            constant(eir::BitVector::fromUInt64(offset, 32), eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(into),
                                    eir::Operand::reg(value), eir::Operand::reg(at)));
    };
    const auto is = [&](std::uint32_t value, eir::Logic level) {
        eir::BitVector expected(1);
        expected.mutableRef().set(0, level);
        return apply(eir::Opcode::CaseEqual, bit, value, constant(expected, bit));
    };
    const auto minimum = [&](std::uint32_t a, std::uint32_t b) {
        return select(apply(eir::Opcode::LessThan, bit, a, b), a, b, time);
    };

    // Bits no path reaches, beside bits that paths do, take what the body gives them at once.
    if (paths.sources.empty()) {
        const std::uint32_t value = window(paths.internal, paths.lowBit, paths.width);
        if (paths.lowBit == 0 && paths.width == outputWidth) {
            noteWholeWrite(paths.output);
            emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(paths.output),
                                        eir::Operand::reg(value)));
        } else {
            noteWrite(paths.output, paths.lowBit, paths.width);
            const std::uint32_t at = constant(eir::BitVector::fromUInt64(paths.lowBit, 32),
                                              eir::Type::bits(32, false, false));
            emit(eir::Instruction::make(eir::Opcode::StorePart, {},
                                        eir::Operand::object(paths.output),
                                        eir::Operand::reg(value), eir::Operand::reg(at)));
        }
        emit(eir::Instruction::make(eir::Opcode::Return));
        return true;
    }

    // Each source's change, now, against its value as last taken: the time it last changed is
    // now when it changed as its edge asks, and is kept otherwise.
    const std::uint32_t now = newRegister(time);
    emit(eir::Instruction::make(eir::Opcode::ReadTime, eir::Operand::reg(now)));
    std::uint32_t seenWidth = 0;
    for (const OutputPaths::Source& source : paths.sources) seenWidth += source.width;
    const std::uint32_t seen = constant(eir::BitVector::filled(seenWidth, eir::Logic::Zero),
                                        eir::Type::bits(seenWidth, false, true));
    const auto timesWidth = static_cast<std::uint32_t>(64 * paths.sources.size());
    const std::uint32_t times = constant(eir::BitVector::filled(timesWidth, eir::Logic::Zero),
                                         eir::Type::bits(timesWidth, false, false));
    std::vector<std::uint32_t> changedAt;
    std::uint32_t offset = 0;
    for (std::size_t index = 0; index < paths.sources.size(); ++index) {
        const OutputPaths::Source& source = paths.sources[index];
        const std::uint32_t present = window(source.objectIndex, source.lowBit, source.width);
        const std::uint32_t before = window(paths.sourcesSeen, offset, source.width);
        std::uint32_t counted = apply(eir::Opcode::CaseNotEqual, bit, present, before);
        if (source.edge != ast::EdgeKind::None) {
            // An edge of a vector is one of its least significant bit (section 9.4.2).
            const auto lowest = [&](std::uint32_t value) {
                if (source.width == 1) return value;
                const std::uint32_t result = newRegister(bit);
                emit(eir::Instruction::make(eir::Opcode::Truncate, eir::Operand::reg(result),
                                            eir::Operand::reg(value)));
                return result;
            };
            const std::uint32_t was = lowest(before);
            const std::uint32_t becomes = lowest(present);
            const std::uint32_t moved = apply(eir::Opcode::CaseNotEqual, bit, becomes, was);
            const auto edgeTo = [&](eir::Logic from, eir::Logic to) {
                // From `from` to anything else, or from anything else to `to`.
                const std::uint32_t leaves =
                    apply(eir::Opcode::LogicalAnd, bit, is(was, from), moved);
                const std::uint32_t arrives =
                    apply(eir::Opcode::LogicalAnd, bit, is(becomes, to), moved);
                return apply(eir::Opcode::LogicalOr, bit, leaves, arrives);
            };
            const std::uint32_t rises = edgeTo(eir::Logic::Zero, eir::Logic::One);
            const std::uint32_t falls = edgeTo(eir::Logic::One, eir::Logic::Zero);
            switch (source.edge) {
            case ast::EdgeKind::PosEdge: counted = rises; break;
            case ast::EdgeKind::NegEdge: counted = falls; break;
            case ast::EdgeKind::BothEdges:
            case ast::EdgeKind::None:
                counted = apply(eir::Opcode::LogicalOr, bit, rises, falls);
                break;
            }
        }
        const std::uint32_t previous =
            window(paths.changedAt, static_cast<std::uint32_t>(64 * index), 64);
        const std::uint32_t last = select(counted, now, previous, time);
        splice(seen, present, offset);
        splice(times, last, static_cast<std::uint32_t>(64 * index));
        changedAt.push_back(last);
        offset += source.width;
    }
    noteWholeWrite(paths.sourcesSeen);
    emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(paths.sourcesSeen),
                                eir::Operand::reg(seen)));
    noteWholeWrite(paths.changedAt);
    emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(paths.changedAt),
                                eir::Operand::reg(times)));

    // Only a change of what the body gives the output is scheduled: an input changing alone
    // must not put back a change still on its way.
    const std::uint32_t value = window(paths.internal, paths.lowBit, paths.width);
    const std::uint32_t old = window(paths.scheduled, 0, paths.width);
    const std::uint32_t schedule = newBlock("path-schedule");
    const std::uint32_t done = newBlock("path-done");
    emit(
        eir::Instruction::make(eir::Opcode::BranchIf, {},
                               eir::Operand::reg(apply(eir::Opcode::CaseNotEqual, bit, value, old)),
                               eir::Operand::block(schedule), eir::Operand::block(done)));
    selectBlock(schedule);
    noteWholeWrite(paths.scheduled);
    emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(paths.scheduled),
                                eir::Operand::reg(value)));

    // Each path's delay for the transition the output makes (section 30.5.2): the six the
    // standard names, and the six to and from x that it derives from them.
    std::uint32_t best = timeConstant(0);
    std::uint32_t delay = timeConstant(0);
    std::uint32_t found = constantRegister(eir::Logic::Zero);
    for (const OutputPaths::Path& path : paths.paths) {
        std::array<std::uint64_t, 6> six{};
        for (std::size_t index = 0; index < six.size(); ++index) {
            bool isConstant = false;
            const std::optional<std::uint64_t> ticks =
                constantDelay(*path.delays[index], isConstant);
            if (!isConstant || !ticks.has_value()) {
                if (!failed) {
                    module->reportUnsupported(path.delays[index]->sourceRange.start(),
                                              "a module path delay that is not a constant");
                    failed = true;
                }
                return false;
            }
            six[index] = *ticks;
        }
        const auto [d01, d10, d0z, dz1, d1z, dz0] = six;
        // From, to, delay: 0, 1, z and x as they are written.
        const std::array<std::tuple<eir::Logic, eir::Logic, std::uint64_t>, 12> transitions{{
            {eir::Logic::Zero, eir::Logic::One, d01},
            {eir::Logic::One, eir::Logic::Zero, d10},
            {eir::Logic::Zero, eir::Logic::HighZ, d0z},
            {eir::Logic::HighZ, eir::Logic::One, dz1},
            {eir::Logic::One, eir::Logic::HighZ, d1z},
            {eir::Logic::HighZ, eir::Logic::Zero, dz0},
            {eir::Logic::Zero, eir::Logic::Unknown, std::min(d01, d0z)},
            {eir::Logic::One, eir::Logic::Unknown, std::min(d10, d1z)},
            {eir::Logic::HighZ, eir::Logic::Unknown, std::min(dz1, dz0)},
            {eir::Logic::Unknown, eir::Logic::Zero, std::max(d10, dz0)},
            {eir::Logic::Unknown, eir::Logic::One, std::max(d01, dz1)},
            {eir::Logic::Unknown, eir::Logic::HighZ, std::max(d1z, d0z)},
        }};
        const bool uniform = std::ranges::all_of(
            transitions, [&](const auto& transition) { return std::get<2>(transition) == d01; });
        std::uint32_t pathDelay = timeConstant(d01);
        if (!uniform) {
            // A vector's bits may make different transitions at once, which one delay of the
            // bits cannot follow.
            if (paths.width != 1) {
                module->reportUnsupported(
                    path.delays[0]->sourceRange.start(),
                    std::format("delays that differ by transition on a module path to the vector "
                                "'{}'",
                                module->definition().objects[paths.output].name));
                failed = true;
                return false;
            }
            for (const auto& [from, to, ticks] : transitions) {
                const std::uint32_t taken =
                    apply(eir::Opcode::LogicalAnd, bit, is(old, from), is(value, to));
                pathDelay = select(taken, timeConstant(ticks), pathDelay, time);
            }
        }

        std::uint32_t enabled = constantRegister(eir::Logic::One);
        if (path.condition != nullptr) {
            const std::optional<Value> condition = translateCondition(*path.condition);
            if (!condition.has_value()) return false;
            std::uint32_t truth = condition->reg;
            if (condition->type.bitWidth() != 1) {
                truth = newRegister(bit);
                emit(eir::Instruction::make(eir::Opcode::ReduceOr, eir::Operand::reg(truth),
                                            eir::Operand::reg(condition->reg)));
            }
            enabled = is(truth, eir::Logic::One);
        }

        // The most recent change decides, and of changes at one time, the shortest delay.
        const std::uint32_t when = changedAt[path.source];
        const std::uint32_t newer =
            apply(eir::Opcode::LogicalAnd, bit, enabled,
                  apply(eir::Opcode::LogicalOr, bit, is(found, eir::Logic::Zero),
                        apply(eir::Opcode::LessThan, bit, best, when)));
        const std::uint32_t same =
            apply(eir::Opcode::LogicalAnd, bit, apply(eir::Opcode::LogicalAnd, bit, enabled, found),
                  apply(eir::Opcode::Equal, bit, when, best));
        delay =
            select(newer, pathDelay, select(same, minimum(pathDelay, delay), delay, time), time);
        best = select(newer, when, best, time);
        found = apply(eir::Opcode::LogicalOr, bit, found, enabled);
    }

    // No earlier than now: a change that comes after its path's delay has run out is the
    // larger of the two delays, as the standard has it of a path and the logic behind it.
    const std::uint32_t until = apply(eir::Opcode::Add, time, best, delay);
    const std::uint32_t later =
        apply(eir::Opcode::LogicalAnd, bit, found, apply(eir::Opcode::LessThan, bit, now, until));
    const std::uint32_t wait =
        select(later, apply(eir::Opcode::Subtract, time, until, now), timeConstant(0), time);
    if (paths.lowBit == 0 && paths.width == outputWidth) {
        noteWholeWrite(paths.output);
        emit(eir::Instruction::make(
            paths.transport ? eir::Opcode::StoreTransport : eir::Opcode::StoreDelayed, {},
            eir::Operand::object(paths.output), eir::Operand::reg(value), eir::Operand::reg(wait)));
    } else {
        // The offset in the low 64 bits, the delay in the 64 above.
        noteWrite(paths.output, paths.lowBit, paths.width);
        const std::uint32_t both = constant(eir::BitVector::filled(128, eir::Logic::Zero),
                                            eir::Type::bits(128, false, false));
        splice(both, timeConstant(paths.lowBit), 0);
        splice(both, wait, 64);
        emit(eir::Instruction::make(
            paths.transport ? eir::Opcode::StorePartTransport : eir::Opcode::StorePartDelayed, {},
            eir::Operand::object(paths.output), eir::Operand::reg(value), eir::Operand::reg(both)));
    }
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(done)));
    selectBlock(done);
    emit(eir::Instruction::make(eir::Opcode::Return));
    return !failed;
}

std::uint32_t ProcessTranslator::constantRegister(eir::Logic value) {
    const std::uint32_t result = newRegister(eir::Type::logic());
    emit(eir::Instruction::make(
        eir::Opcode::LoadConstant, eir::Operand::reg(result),
        eir::Operand::constant(addConstant(eir::BitVector::filled(1, value)))));
    return result;
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

bool ProcessTranslator::translateStatement(const ast::Statement& statement) {
    if (failed) return false;

    // Set on the way in and left, rather than saved and restored. A statement's own
    // instructions are emitted between here and the next statement, and an enclosing
    // construct that emits again afterwards — a loop's back edge, a conditional's join — is
    // better attributed to the last statement that ran than to the line of the `for` above
    // it, which is where a reader would not expect to stop.
    const SourceLocation location = module->convertLocation(statement.sourceRange.start());
    if (location.valid()) currentStatement = location;

    switch (statement.kind) {
    case ast::StatementKind::Empty: return true;

    case ast::StatementKind::VariableDeclaration: {
        // A declaration's storage is created on demand when something references it, and an
        // initialiser on a static procedural variable is its time-zero value. An automatic
        // variable's initialiser runs where it is declared, every time: into its register for a
        // local of an inlined subroutine, and by a store for one that is state.
        const ast::VariableSymbol& variable = statement.as<ast::VariableDeclStatement>().symbol;
        const Value* local = localFor(variable);
        const ast::Expression* initializer = variable.getInitializer();
        if (initializer == nullptr) return true;

        if (local == nullptr) {
            if (variable.lifetime != ast::VariableLifetime::Automatic) return true;
            const std::optional<std::uint32_t> objectIndex = module->objectFor(variable);
            if (!objectIndex.has_value()) {
                failed = true;
                return false;
            }
            const std::optional<Value> value = translateExpression(*initializer);
            if (!value.has_value()) return false;
            const eir::Type objectType = module->definition().objects[*objectIndex].type;
            const Value stored = coerceState(coerce(*value, objectType), objectType);
            noteWholeWrite(*objectIndex);
            emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(*objectIndex),
                                        eir::Operand::reg(stored.reg)));
            return true;
        }

        const Value target = *local;
        const std::optional<Value> value = translateExpression(*initializer);
        if (!value.has_value()) return false;
        const Value stored = coerceState(coerce(*value, target.type), target.type);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(target.reg),
                                    eir::Operand::reg(stored.reg)));
        return true;
    }

    case ast::StatementKind::Return: return translateReturn(statement);

    case ast::StatementKind::ImmediateAssertion: return translateImmediateAssertion(statement);

    // One in a procedure takes its clock from the procedure's event control and is started
    // where the procedure reaches it (IEEE 1800 section 16.14.6); only one declared in the
    // module is translated.
    case ast::StatementKind::ConcurrentAssertion:
        module->reportUnsupported(statement.sourceRange.start(),
                                  "a concurrent assertion inside a procedure");
        failed = true;
        return false;

    case ast::StatementKind::ProceduralAssign: return translateProceduralAssign(statement);

    case ast::StatementKind::ProceduralDeassign: return translateProceduralDeassign(statement);

    case ast::StatementKind::EventTrigger: return translateEventTrigger(statement);

    case ast::StatementKind::List:
    case ast::StatementKind::Block: return translateBlock(statement);

    case ast::StatementKind::ExpressionStatement:
        return translateExpressionStatement(statement.as<ast::ExpressionStatement>().expr);

    case ast::StatementKind::Conditional: return translateConditional(statement);

    case ast::StatementKind::Case: return translateCase(statement);

    case ast::StatementKind::ForLoop: return translateForLoop(statement);

    case ast::StatementKind::WhileLoop: return translateWhileLoop(statement, true);

    case ast::StatementKind::DoWhileLoop: return translateWhileLoop(statement, false);

    case ast::StatementKind::RepeatLoop: return translateRepeatLoop(statement);

    case ast::StatementKind::ForeverLoop: return translateForeverLoop(statement);

    case ast::StatementKind::Timed: return translateTimed(statement);

    case ast::StatementKind::Wait: return translateWait(statement);

    case ast::StatementKind::ForeachLoop: return translateForeachLoop(statement);
    case ast::StatementKind::Break: return translateLoopJump(statement, true);
    case ast::StatementKind::Continue: return translateLoopJump(statement, false);
    case ast::StatementKind::Disable: return translateDisable(statement);

    // slang marks a statement invalid when anything in it is, a dead branch included. One in
    // a design that reached translation holds only errors dead code excused, so what it wraps
    // is translated, and the dead branch is skipped there.
    case ast::StatementKind::Invalid:
        if (const ast::Statement* child = statement.as<ast::InvalidStatement>().child)
            return translateStatement(*child);
        [[fallthrough]];
    default:
        module->reportUnsupported(statement.sourceRange.start(),
                                  "a " + kindName(toString(statement.kind)) + " statement");
        failed = true;
        return false;
    }
}

bool ProcessTranslator::translateWait(const ast::Statement& statement) {
    const auto& wait = statement.as<ast::WaitStatement>();

    const std::uint32_t test = newBlock("wait-test");
    const std::uint32_t blocked = newBlock("wait-blocked");
    const std::uint32_t resume = newBlock("wait-done");
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(test)));

    // What the condition reads is what can make it true, so those are what it waits on.
    selectBlock(test);
    const std::size_t readsBefore = reads.size();
    const std::optional<Value> condition = translateCondition(wait.cond);
    if (!condition.has_value()) return false;
    std::vector<std::uint32_t> watched(reads.begin() + static_cast<std::ptrdiff_t>(readsBefore),
                                       reads.end());
    std::ranges::sort(watched);
    const auto duplicates = std::ranges::unique(watched);
    watched.erase(duplicates.begin(), duplicates.end());
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                eir::Operand::block(resume), eir::Operand::block(blocked)));

    // A condition that reads nothing never changes, so a false one waits for ever, which is
    // what ending the process amounts to.
    selectBlock(blocked);
    if (watched.empty()) {
        emit(eir::Instruction::make(eir::Opcode::Return));
    } else {
        std::vector<eir::SensitivityEntry> entries;
        entries.reserve(watched.size());
        for (const std::uint32_t objectIndex : watched)
            entries.push_back(eir::SensitivityEntry{.objectIndex = objectIndex});
        const auto list = static_cast<std::uint32_t>(process.eventLists.size());
        process.eventLists.push_back(std::move(entries));
        emit(eir::Instruction::make(eir::Opcode::WaitEvents, {}, eir::Operand::immediate(list),
                                    eir::Operand::block(test)));
    }

    selectBlock(resume);
    return translateStatement(wait.stmt);
}

bool ProcessTranslator::translateReturn(const ast::Statement& statement) {
    if (inlineFrames.empty()) {
        module->reportUnsupported(statement.sourceRange.start(),
                                  "a `return` outside a function or task");
        failed = true;
        return false;
    }
    const InlineFrame& frame = inlineFrames.back();
    const ast::Expression* expression = statement.as<ast::ReturnStatement>().expr;

    if (expression != nullptr && frame.returnVariable != nullptr) {
        const Value* returned = localFor(*frame.returnVariable);
        if (returned == nullptr) {
            failed = true;
            return false;
        }
        const Value target = *returned;
        const std::optional<Value> value = translateExpression(*expression);
        if (!value.has_value()) return false;
        const Value stored = coerceState(coerce(*value, target.type), target.type);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(target.reg),
                                    eir::Operand::reg(stored.reg)));
    }

    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(frame.exitBlock)));

    // Anything after a `return` is unreachable but still has to be emitted somewhere.
    selectBlock(newBlock("after-return"));
    return true;
}

bool ProcessTranslator::translateBlock(const ast::Statement& statement) {
    if (statement.kind == ast::StatementKind::Block) {
        // A fork runs its statements at once, each a process of its own, which one process
        // running them in turn would not.
        const auto& block = statement.as<ast::BlockStatement>();
        if (block.blockKind != ast::StatementBlockKind::Sequential) {
            module->reportUnsupported(statement.sourceRange.start(), "a `fork` block");
            failed = true;
            return false;
        }
        if (block.blockSymbol == nullptr || block.blockSymbol->name.empty())
            return translateStatement(block.body);

        // A named block is one a `disable` in it can end, going on after it.
        namedBlocks.push_back(
            NamedBlock{.symbol = block.blockSymbol, .inlineDepth = inlineFrames.size()});
        const bool translated = translateStatement(block.body);
        const std::optional<std::uint32_t> exitBlock = namedBlocks.back().exitBlock;
        namedBlocks.pop_back();
        if (!translated) return false;
        if (exitBlock.has_value()) {
            const eir::Operand exit = eir::Operand::block(*exitBlock);
            if (!currentBlockTerminated())
                emit(eir::Instruction::make(eir::Opcode::Jump, {}, exit));
            selectBlock(*exitBlock);
        }
        return true;
    }

    for (const ast::Statement* child : statement.as<ast::StatementList>().list) {
        if (!translateStatement(*child)) return false;

        // Anything after a terminator in the same block is unreachable; a `return` or a
        // `break` inside a list would leave the rest dead.
        if (currentBlockTerminated()) break;
    }
    return true;
}

bool ProcessTranslator::translateConditional(const ast::Statement& statement) {
    const auto& conditional = statement.as<ast::ConditionalStatement>();

    if (conditional.conditions.size() != 1 || conditional.conditions[0].pattern != nullptr) {
        module->reportUnsupported(statement.sourceRange.start(),
                                  "pattern matching and multi-condition `if`");
        failed = true;
        return false;
    }

    // A condition fixed by the parameters takes one branch for ever, and only that one is
    // translated: the other may hold a construct the parameters make degenerate, which is
    // excused there and has nothing to translate it into (see DeadCode).
    if (const std::optional<ConstantTruth> truth =
            constantTruth(*conditional.conditions[0].expr, module->evaluationScope())) {
        const ast::Statement* const live =
            *truth == ConstantTruth::True ? &conditional.ifTrue : conditional.ifFalse;
        return live == nullptr || translateStatement(*live);
    }

    const std::optional<Value> condition = translateCondition(*conditional.conditions[0].expr);
    if (!condition.has_value()) return false;

    const std::uint32_t thenBlock = newBlock("if-then");
    const std::uint32_t elseBlock = newBlock("if-else");
    const std::uint32_t joinBlock = newBlock("if-join");

    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                eir::Operand::block(thenBlock), eir::Operand::block(elseBlock)));

    selectBlock(thenBlock);
    if (!translateStatement(conditional.ifTrue)) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));

    selectBlock(elseBlock);
    if (conditional.ifFalse != nullptr && !translateStatement(*conditional.ifFalse)) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));

    selectBlock(joinBlock);
    return true;
}

bool ProcessTranslator::translateProceduralAssign(const ast::Statement& statement) {
    const auto& procedural = statement.as<ast::ProceduralAssignStatement>();
    const auto& assignment = procedural.assignment.as<ast::AssignmentExpression>();
    const std::optional<std::uint32_t> target =
        overrideTarget(assignment.left(), procedural.isForce ? "force" : "assign");
    if (!target.has_value()) return false;

    // Its value is written now, by the statement, so that what follows it sees the target
    // assigned; the override's process writes it again whenever it changes.
    const std::optional<Value> value = translateExpression(assignment.right());
    if (!value.has_value()) return false;
    const eir::Type objectType = module->definition().objects[*target].type;
    const Value stored = coerceState(coerce(*value, objectType), objectType);

    const std::optional<std::uint32_t> holder = module->addOverrideProcess(
        *target, assignment.right(), procedural.isForce, statement.sourceRange.start());
    if (!holder.has_value()) {
        failed = true;
        return false;
    }
    emit(eir::Instruction::make(procedural.isForce ? eir::Opcode::Force : eir::Opcode::Assign, {},
                                eir::Operand::object(*target), eir::Operand::reg(stored.reg),
                                eir::Operand::immediate(*holder)));
    return true;
}

bool ProcessTranslator::translateEventTrigger(const ast::Statement& statement) {
    const auto& trigger = statement.as<ast::EventTriggerStatement>();
    const ast::Expression& target = trigger.target;
    const bool named = target.kind == ast::ExpressionKind::NamedValue
                       || target.kind == ast::ExpressionKind::HierarchicalValue;
    if (trigger.timing != nullptr || !named) {
        module->reportUnsupported(statement.sourceRange.start(),
                                  trigger.timing != nullptr ? "a delayed event trigger"
                                                            : "triggering this kind of event");
        failed = true;
        return false;
    }
    const std::optional<std::uint32_t> event =
        module->objectFor(target.as<ast::ValueExpressionBase>().symbol);
    if (!event.has_value()) {
        failed = true;
        return false;
    }
    const eir::Type bit = eir::Type::bits(1, false, false);
    const std::uint32_t before = newRegister(bit);
    noteRead(*event);
    emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(before),
                                eir::Operand::object(*event)));
    const std::uint32_t after = newRegister(bit);
    emit(eir::Instruction::make(eir::Opcode::Not, eir::Operand::reg(after),
                                eir::Operand::reg(before)));
    noteWholeWrite(*event);
    emit(eir::Instruction::make(trigger.isNonBlocking ? eir::Opcode::StoreNonBlocking
                                                      : eir::Opcode::Store,
                                {}, eir::Operand::object(*event), eir::Operand::reg(after)));
    return true;
}

bool ProcessTranslator::translateProceduralDeassign(const ast::Statement& statement) {
    const auto& procedural = statement.as<ast::ProceduralDeassignStatement>();
    const std::optional<std::uint32_t> target =
        overrideTarget(procedural.lvalue, procedural.isRelease ? "release" : "deassign");
    if (!target.has_value()) return false;
    emit(eir::Instruction::make(procedural.isRelease ? eir::Opcode::Release : eir::Opcode::Deassign,
                                {}, eir::Operand::object(*target)));
    return true;
}

std::optional<std::uint32_t> ProcessTranslator::overrideTarget(const ast::Expression& target,
                                                               std::string_view statement) {
    const bool named = target.kind == ast::ExpressionKind::NamedValue
                       || target.kind == ast::ExpressionKind::HierarchicalValue;
    if (!named || localFor(target.as<ast::ValueExpressionBase>().symbol) != nullptr) {
        module->reportUnsupported(
            target.sourceRange.start(),
            std::format("`{}` of anything but a whole variable or net", statement));
        failed = true;
        return std::nullopt;
    }
    const std::optional<std::uint32_t> objectIndex =
        module->objectFor(target.as<ast::ValueExpressionBase>().symbol);
    if (!objectIndex.has_value()) {
        failed = true;
        return std::nullopt;
    }
    overrides.push_back(*objectIndex);
    return objectIndex;
}

bool ProcessTranslator::translateImmediateAssertion(const ast::Statement& statement) {
    const auto& assertion = statement.as<ast::ImmediateAssertionStatement>();

    // A deferred assertion reports in the Observed or Postponed region and only for the last
    // evaluation in a time slot, which is what filters out a glitch; evaluating it on the spot
    // would report the glitches it exists to ignore.
    if (assertion.isDeferred || assertion.isFinal) {
        module->reportUnsupported(statement.sourceRange.start(), "a deferred assertion");
        failed = true;
        return false;
    }
    const bool cover = assertion.assertionKind == ast::AssertionKind::CoverProperty;
    if (!cover && assertion.assertionKind != ast::AssertionKind::Assert
        && assertion.assertionKind != ast::AssertionKind::Assume) {
        module->reportUnsupported(statement.sourceRange.start(), "this kind of assertion");
        failed = true;
        return false;
    }

    const std::optional<Value> condition = translateCondition(assertion.cond);
    if (!condition.has_value()) return false;

    // An assertion holds when its expression is true; 0, X and Z all fail it (IEEE 1800
    // section 16.3), which is what the branch's treatment of an unknown condition gives.
    const std::uint32_t passBlock = newBlock("assert-pass");
    const std::uint32_t failBlock = newBlock("assert-fail");
    const std::uint32_t joinBlock = newBlock("assert-join");
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                eir::Operand::block(passBlock), eir::Operand::block(failBlock)));

    selectBlock(passBlock);
    if (assertion.ifTrue != nullptr && !translateStatement(*assertion.ifTrue)) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));

    selectBlock(failBlock);
    if (assertion.ifFalse != nullptr) {
        if (!translateStatement(*assertion.ifFalse)) return false;
    } else if (!cover) {
        // With no action of its own, a failing assertion is an `$error` (IEEE 1800 section 16.3).
        eir::SysTaskCall report;
        report.kind = eir::SysTaskKind::Error;
        report.formatIndex = addString(std::string(
            assertion.assertionKind == ast::AssertionKind::Assume ? "assumption failed"
                                                                  : "assertion failed"));
        report.location = module->convertLocation(statement.sourceRange.start());
        const std::uint32_t index = addSysCall(std::move(report));
        emit(eir::Instruction::make(eir::Opcode::SysTask, {}, eir::Operand::sysCall(index)));
    }
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));

    selectBlock(joinBlock);
    return true;
}

bool ProcessTranslator::translateCase(const ast::Statement& statement) {
    const auto& caseStatement = statement.as<ast::CaseStatement>();

    // How an item is compared with the selector (IEEE 1800 section 12.5): exactly for `case`,
    // with Z, or X and Z, on either side as a don't-care for `casez` and `casex`, and as
    // `inside` compares for `case ... inside`.
    eir::Opcode matchOpcode = eir::Opcode::CaseEqual;
    switch (caseStatement.condition) {
    case ast::CaseStatementCondition::Normal: matchOpcode = eir::Opcode::CaseEqual; break;
    case ast::CaseStatementCondition::WildcardJustZ: matchOpcode = eir::Opcode::CaseZMatch; break;
    case ast::CaseStatementCondition::WildcardXOrZ: matchOpcode = eir::Opcode::CaseXMatch; break;
    case ast::CaseStatementCondition::Inside: break;
    }
    const bool inside = caseStatement.condition == ast::CaseStatementCondition::Inside;

    const std::optional<Value> selector = translateExpression(caseStatement.expr);
    if (!selector.has_value()) return false;

    const std::uint32_t joinBlock = newBlock("case-join");

    // Each group gets a test chain and a body; the chain falls through to the next group's
    // test, and the last one falls through to the default.
    std::vector<std::uint32_t> bodyBlocks;
    bodyBlocks.reserve(caseStatement.items.size());
    for (std::size_t index = 0; index < caseStatement.items.size(); ++index)
        bodyBlocks.push_back(newBlock("case-body"));

    const std::uint32_t defaultBlock = newBlock("case-default");

    for (std::size_t index = 0; index < caseStatement.items.size(); ++index) {
        const ast::CaseStatement::ItemGroup& group = caseStatement.items[index];
        for (const ast::Expression* item : group.expressions) {
            // An item of a plain `case` matches by `===`, not `==`: `2'bx1` matches a selector
            // of `2'bx1`, and an unknown selector matches no item that differs from it. An X
            // from `case ... inside` takes the branch no more than an `if` would.
            std::optional<Value> matchedValue;
            if (inside) {
                matchedValue = insideItem(*selector, *item);
            } else {
                const std::optional<Value> itemValue = translateExpression(*item);
                if (itemValue.has_value())
                    matchedValue = compare(matchOpcode, *selector, *itemValue);
            }
            if (!matchedValue.has_value()) return false;
            const std::uint32_t matched = matchedValue->reg;

            const std::uint32_t nextTest = newBlock("case-test");
            emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(matched),
                                        eir::Operand::block(bodyBlocks[index]),
                                        eir::Operand::block(nextTest)));
            selectBlock(nextTest);
        }
    }

    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(defaultBlock)));

    for (std::size_t index = 0; index < caseStatement.items.size(); ++index) {
        selectBlock(bodyBlocks[index]);
        if (!translateStatement(*caseStatement.items[index].stmt)) return false;
        if (!currentBlockTerminated())
            emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));
    }

    selectBlock(defaultBlock);
    if (caseStatement.defaultCase != nullptr && !translateStatement(*caseStatement.defaultCase))
        return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(joinBlock)));

    selectBlock(joinBlock);
    return true;
}

bool ProcessTranslator::translateForLoop(const ast::Statement& statement) {
    const auto& loop = statement.as<ast::ForLoopStatement>();

    for (const ast::Expression* initializer : loop.initializers) {
        if (!translateExpression(*initializer).has_value() && failed) return false;
    }

    // A variable declared in the header, `for (int i = 0; ...)`, is automatic and starts again
    // every time the loop does. Its initialiser is therefore an assignment at the loop's entry,
    // not only a value at time zero: without one an inner loop runs once, on the first pass of
    // the loop around it, and finds its variable already at its limit on every later pass.
    for (const ast::VariableSymbol* variable : loop.loopVars) {
        const ast::Expression* initializer = variable->getInitializer();
        if (initializer == nullptr) continue;

        // Inside an inlined subroutine the variable is a local, bound to a register.
        if (const Value* local = localFor(*variable)) {
            // Copied first: a call in the initialiser rebinds the locals on its way out.
            const Value target = *local;
            const std::optional<Value> value = translateExpression(*initializer);
            if (!value.has_value()) return false;
            const Value stored = coerceState(coerce(*value, target.type), target.type);
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(target.reg),
                                        eir::Operand::reg(stored.reg)));
            continue;
        }

        const std::optional<std::uint32_t> objectIndex = module->objectFor(*variable);
        if (!objectIndex.has_value()) {
            failed = true;
            return false;
        }
        const std::optional<Value> value = translateExpression(*initializer);
        if (!value.has_value()) return false;

        const eir::Type objectType = module->definition().objects[*objectIndex].type;
        const Value stored = coerceState(coerce(*value, objectType), objectType);
        noteWholeWrite(*objectIndex);
        emit(eir::Instruction::make(eir::Opcode::Store, {}, eir::Operand::object(*objectIndex),
                                    eir::Operand::reg(stored.reg)));
    }

    const std::uint32_t testBlock = newBlock("for-test");
    const std::uint32_t bodyBlock = newBlock("for-body");
    const std::uint32_t stepBlock = newBlock("for-step");
    const std::uint32_t exitBlock = newBlock("for-exit");

    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

    selectBlock(testBlock);
    if (loop.stopExpr != nullptr) {
        const std::optional<Value> condition = translateCondition(*loop.stopExpr);
        if (!condition.has_value()) return false;
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                    eir::Operand::block(bodyBlock),
                                    eir::Operand::block(exitBlock)));
    } else {
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(bodyBlock)));
    }

    selectBlock(bodyBlock);
    loopTargets.push_back(LoopTargets{.continueBlock = stepBlock, .breakBlock = exitBlock});
    const bool translated = translateStatement(loop.body);
    loopTargets.pop_back();
    if (!translated) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(stepBlock)));

    selectBlock(stepBlock);
    for (const ast::Expression* step : loop.steps) {
        if (!translateExpression(*step).has_value() && failed) return false;
    }
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

    selectBlock(exitBlock);
    return true;
}

bool ProcessTranslator::translateWhileLoop(const ast::Statement& statement, bool testFirst) {
    const ast::Expression* condition = nullptr;
    const ast::Statement* body = nullptr;

    if (testFirst) {
        const auto& loop = statement.as<ast::WhileLoopStatement>();
        condition = &loop.cond;
        body = &loop.body;
    } else {
        const auto& loop = statement.as<ast::DoWhileLoopStatement>();
        condition = &loop.cond;
        body = &loop.body;
    }

    const std::uint32_t testBlock = newBlock("while-test");
    const std::uint32_t bodyBlock = newBlock("while-body");
    const std::uint32_t exitBlock = newBlock("while-exit");

    // The only difference between `while` and `do ... while` is where control enters.
    emit(eir::Instruction::make(eir::Opcode::Jump, {},
                                eir::Operand::block(testFirst ? testBlock : bodyBlock)));

    selectBlock(testBlock);
    const std::optional<Value> test = translateCondition(*condition);
    if (!test.has_value()) return false;
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(test->reg),
                                eir::Operand::block(bodyBlock), eir::Operand::block(exitBlock)));

    selectBlock(bodyBlock);
    loopTargets.push_back(LoopTargets{.continueBlock = testBlock, .breakBlock = exitBlock});
    const bool translated = translateStatement(*body);
    loopTargets.pop_back();
    if (!translated) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

    selectBlock(exitBlock);
    return true;
}

bool ProcessTranslator::translateRepeatLoop(const ast::Statement& statement) {
    const auto& loop = statement.as<ast::RepeatLoopStatement>();

    const std::optional<Value> count = translateExpression(loop.count);
    if (!count.has_value()) return false;

    // A counter register initialised from the count and decremented each iteration. The
    // count is evaluated once, before the loop, which is what IEEE 1800 requires: changing
    // the expression inside the body does not change the number of iterations.
    const eir::Type counterType = eir::Type::bits(count->type.bitWidth(), false, true);
    const std::uint32_t counter = newRegister(counterType);
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(counter),
                                eir::Operand::reg(count->reg)));

    const std::uint32_t one = addConstant(eir::BitVector::fromUInt64(1, counterType.bitWidth()));
    const std::uint32_t oneRegister = newRegister(counterType);
    const std::uint32_t zero =
        addConstant(eir::BitVector::filled(counterType.bitWidth(), eir::Logic::Zero));
    const std::uint32_t zeroRegister = newRegister(counterType);

    const std::uint32_t testBlock = newBlock("repeat-test");
    const std::uint32_t bodyBlock = newBlock("repeat-body");
    const std::uint32_t stepBlock = newBlock("repeat-step");
    const std::uint32_t exitBlock = newBlock("repeat-exit");

    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(oneRegister),
                                eir::Operand::constant(one)));
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(zeroRegister),
                                eir::Operand::constant(zero)));
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

    selectBlock(testBlock);
    const std::uint32_t remaining = newRegister(eir::Type::logic());
    emit(eir::Instruction::make(eir::Opcode::NotEqual, eir::Operand::reg(remaining),
                                eir::Operand::reg(counter), eir::Operand::reg(zeroRegister)));
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(remaining),
                                eir::Operand::block(bodyBlock), eir::Operand::block(exitBlock)));

    selectBlock(bodyBlock);
    loopTargets.push_back(LoopTargets{.continueBlock = stepBlock, .breakBlock = exitBlock});
    const bool translated = translateStatement(loop.body);
    loopTargets.pop_back();
    if (!translated) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(stepBlock)));

    selectBlock(stepBlock);
    const std::uint32_t decremented = newRegister(counterType);
    emit(eir::Instruction::make(eir::Opcode::Subtract, eir::Operand::reg(decremented),
                                eir::Operand::reg(counter), eir::Operand::reg(oneRegister)));
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(counter),
                                eir::Operand::reg(decremented)));
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

    selectBlock(exitBlock);
    return true;
}

bool ProcessTranslator::translateForeverLoop(const ast::Statement& statement) {
    const auto& loop = statement.as<ast::ForeverLoopStatement>();

    const std::uint32_t bodyBlock = newBlock("forever-body");
    const std::uint32_t exitBlock = newBlock("forever-exit");
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(bodyBlock)));

    selectBlock(bodyBlock);
    loopTargets.push_back(LoopTargets{.continueBlock = bodyBlock, .breakBlock = exitBlock});
    const bool translated = translateStatement(loop.body);
    loopTargets.pop_back();
    if (!translated) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(bodyBlock)));

    // Only a `break` reaches what follows a `forever`.
    selectBlock(exitBlock);
    return true;
}

bool ProcessTranslator::translateForeachLoop(const ast::Statement& statement) {
    const auto& loop = statement.as<ast::ForeachLoopStatement>();

    // The dimensions it names; a skipped one, `foreach (a[, j])`, takes no loop.
    std::vector<std::pair<const ast::IteratorSymbol*, slang::ConstantRange>> dimensions;
    for (const ast::ForeachLoopStatement::LoopDim& dimension : loop.loopDims) {
        if (dimension.loopVar == nullptr) continue;
        if (!dimension.range.has_value()) {
            module->reportUnsupported(statement.sourceRange.start(),
                                      "`foreach` over a dimension of no fixed size");
            failed = true;
            return false;
        }
        dimensions.emplace_back(dimension.loopVar, *dimension.range);
    }

    // `break` leaves the whole statement, however many dimensions it runs over.
    const std::uint32_t exitBlock = newBlock("foreach-exit");

    // One counting loop per dimension, outermost first, each restarting the one inside it.
    std::vector<std::uint32_t> stepBlocks;
    for (const auto& [loopVariable, range] : dimensions) {
        const std::optional<eir::Type> type = module->convertType(loopVariable->getType());
        if (!type.has_value()) {
            failed = true;
            return false;
        }
        const std::uint32_t iterator = newRegister(*type);
        locals[loopVariable] = Value{.reg = iterator, .type = *type};

        const std::int64_t left = range.left;
        const std::int64_t right = range.right;
        const auto load = [&](std::int64_t value) {
            const std::uint32_t result = newRegister(*type);
            emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                        eir::Operand::constant(addConstant(
                                            eir::BitVector::fromInt64(value, type->bitWidth())))));
            return Value{.reg = result, .type = *type};
        };

        const Value start = load(left);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(iterator),
                                    eir::Operand::reg(start.reg)));

        const std::uint32_t testBlock = newBlock("foreach-test");
        const std::uint32_t bodyBlock = newBlock("foreach-body");
        const std::uint32_t stepBlock = newBlock("foreach-step");
        const std::uint32_t outer = stepBlocks.empty() ? exitBlock : stepBlocks.back();
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

        // From the left bound to the right, counting up or down as they lie.
        selectBlock(testBlock);
        const Value bound = load(right);
        const Value inside = compare(eir::Opcode::LessEqual,
                                     left <= right ? Value{.reg = iterator, .type = *type} : bound,
                                     left <= right ? bound : Value{.reg = iterator, .type = *type});
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(inside.reg),
                                    eir::Operand::block(bodyBlock), eir::Operand::block(outer)));

        selectBlock(stepBlock);
        const Value step = load(left <= right ? 1 : -1);
        const std::uint32_t next = newRegister(*type);
        emit(eir::Instruction::make(eir::Opcode::Add, eir::Operand::reg(next),
                                    eir::Operand::reg(iterator), eir::Operand::reg(step.reg)));
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(iterator),
                                    eir::Operand::reg(next)));
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(testBlock)));

        stepBlocks.push_back(stepBlock);
        selectBlock(bodyBlock);
    }

    const std::uint32_t innermost = stepBlocks.empty() ? exitBlock : stepBlocks.back();
    loopTargets.push_back(LoopTargets{.continueBlock = innermost, .breakBlock = exitBlock});
    const bool translated = translateStatement(loop.body);
    loopTargets.pop_back();
    if (!translated) return false;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(innermost)));

    selectBlock(exitBlock);
    return true;
}

bool ProcessTranslator::translateLoopJump(const ast::Statement& statement, bool isBreak) {
    // slang refuses either outside a loop; one inside a subroutine called from a loop is
    // outside it too, since a subroutine is no part of the loop that calls it.
    if (loopTargets.empty()) {
        module->reportUnsupported(statement.sourceRange.start(),
                                  isBreak ? "`break` outside a loop" : "`continue` outside a loop");
        failed = true;
        return false;
    }
    const LoopTargets& targets = loopTargets.back();
    emit(eir::Instruction::make(
        eir::Opcode::Jump, {},
        eir::Operand::block(isBreak ? targets.breakBlock : targets.continueBlock)));

    // Anything after it is unreachable but still has to be emitted somewhere.
    selectBlock(newBlock(isBreak ? "after-break" : "after-continue"));
    return true;
}

bool ProcessTranslator::translateDisable(const ast::Statement& statement) {
    // The block ends and what follows it runs: the next iteration where the block is a loop's
    // body, past the loop where it holds one (IEEE 1800 section 9.6.2). Any other target, a
    // block of another process, of the caller of the subroutine the statement is in, or a task,
    // ends whatever is running it at the time, which the translation of one body cannot see.
    const ast::Expression& target = statement.as<ast::DisableStatement>().target;
    const ast::Symbol* symbol = nullptr;
    if (target.kind == ast::ExpressionKind::ArbitrarySymbol)
        symbol = target.as<ast::ArbitrarySymbolExpression>().symbol.get();
    for (std::size_t index = namedBlocks.size(); index-- > 0;) {
        NamedBlock& block = namedBlocks[index];
        if (block.symbol != symbol) continue;
        if (block.inlineDepth != inlineFrames.size()) break;
        if (!block.exitBlock.has_value()) block.exitBlock = newBlock("after-disabled");
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(*block.exitBlock)));

        // Anything after it is unreachable but still has to be emitted somewhere.
        selectBlock(newBlock("after-disable"));
        return true;
    }
    module->reportUnsupported(
        statement.sourceRange.start(),
        std::format("a `disable` of '{}', which is not a block of the code it is in",
                    symbol != nullptr ? std::string_view(symbol->name) : std::string_view("?")));
    failed = true;
    return false;
}

bool ProcessTranslator::translateTimed(const ast::Statement& statement) {
    const auto& timed = statement.as<ast::TimedStatement>();

    if (!translateTimingControl(timed.timing)) return false;

    return translateStatement(timed.stmt);
}

bool ProcessTranslator::translateTimingControl(const ast::TimingControl& timing) {
    switch (timing.kind) {
    case ast::TimingControlKind::Delay: {
        const auto& delay = timing.as<ast::DelayControl>();
        const std::optional<Value> amount = translateDelay(delay.expr);
        if (!amount.has_value()) return false;

        const std::uint32_t resume = newBlock("after-delay");
        emit(eir::Instruction::make(eir::Opcode::WaitTime, {}, eir::Operand::reg(amount->reg),
                                    eir::Operand::block(resume)));
        selectBlock(resume);
        return true;
    }

    case ast::TimingControlKind::SignalEvent:
    case ast::TimingControlKind::EventList: {
        // One entry or several; a list resumes on whichever happens first.
        std::vector<eir::SensitivityEntry> entries;
        const auto add = [&](const ast::TimingControl& one) {
            if (one.kind != ast::TimingControlKind::SignalEvent) {
                module->reportUnsupported(one.sourceRange.start(),
                                          "a " + kindName(toString(one.kind))
                                              + " in an event list");
                return false;
            }
            const auto& event = one.as<ast::SignalEventControl>();
            if (event.iffCondition != nullptr) {
                module->reportUnsupported(one.sourceRange.start(), "`iff` on an event control");
                return false;
            }
            std::optional<eir::SensitivityEntry> entry = eventEntry(event.expr, event.edge);
            if (!entry.has_value() && !failed) entry = eventValueEntry(event.expr, event.edge);
            if (!entry.has_value()) {
                if (!failed) {
                    module->reportUnsupported(one.sourceRange.start(),
                                              "an event control on an expression that reads a "
                                              "variable of the process's own or changes something");
                }
                return false;
            }
            entries.push_back(*entry);
            return true;
        };
        const bool collected =
            timing.kind == ast::TimingControlKind::SignalEvent
                ? add(timing)
                : std::ranges::all_of(timing.as<ast::EventListControl>().events,
                                      [&add](const ast::TimingControl* one) { return add(*one); });
        if (!collected) {
            failed = true;
            return false;
        }

        const std::uint32_t resume = newBlock("after-edge");
        if (entries.size() == 1 && entries.front().width == 0) {
            emit(eir::Instruction::make(
                eir::Opcode::WaitEdge, {}, eir::Operand::object(entries.front().objectIndex),
                eir::Operand::immediate(static_cast<std::uint32_t>(entries.front().edge)),
                eir::Operand::block(resume)));
        } else {
            const auto list = static_cast<std::uint32_t>(process.eventLists.size());
            process.eventLists.push_back(std::move(entries));
            emit(eir::Instruction::make(eir::Opcode::WaitEvents, {}, eir::Operand::immediate(list),
                                        eir::Operand::block(resume)));
        }
        selectBlock(resume);
        return true;
    }

    default:
        module->reportUnsupported(timing.sourceRange.start(),
                                  "a " + kindName(toString(timing.kind)) + " timing control");
        failed = true;
        return false;
    }
}

bool ProcessTranslator::translateExpressionStatement(const ast::Expression& expression) {
    if (expression.kind == ast::ExpressionKind::Call
        && expression.as<ast::CallExpression>().isSystemCall() && expression.type->isVoid()) {
        return translateSystemTask(expression);
    }
    if (expression.kind == ast::ExpressionKind::Call
        && !expression.as<ast::CallExpression>().isSystemCall()) {
        return inlineCall(expression.as<ast::CallExpression>(), expression).has_value();
    }

    return translateExpression(expression).has_value() || !failed;
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateExpression(const ast::Expression& expression) {
    if (failed) return std::nullopt;

    // An event's bit is how its triggers reach what waits on it, not a value it has: what an
    // expression of one would read, `.triggered` among them, is something else. An assignment of
    // one, whose type is the event's, makes two events one (IEEE 1800 section 15.5.5).
    if (expression.type->isEvent()) {
        module->reportUnsupported(expression.sourceRange.start(),
                                  expression.kind == ast::ExpressionKind::Assignment
                                      ? "an assignment to an event"
                                      : "an event used as a value");
        failed = true;
        return std::nullopt;
    }

    const std::optional<eir::Type> type = module->convertType(*expression.type);

    // Where an integral value comes out of a real computation of constants, it is folded, which
    // gives what slang's own evaluation of it gives.
    const auto realOperand = [](const ast::Expression& operand) {
        return operand.type->isFloating();
    };
    const bool fromReals = (expression.kind == ast::ExpressionKind::Conversion
                            && realOperand(expression.as<ast::ConversionExpression>().operand()))
                           || (expression.kind == ast::ExpressionKind::BinaryOp
                               && (realOperand(expression.as<ast::BinaryExpression>().left())
                                   || realOperand(expression.as<ast::BinaryExpression>().right())));
    if (fromReals && type.has_value()) {
        if (std::optional<Value> folded = foldThroughReals(expression, *type)) return folded;
    }

    // As for a statement: an invalid expression that wraps one holds a dead arm.
    if (expression.kind == ast::ExpressionKind::Invalid) {
        if (const ast::Expression* child = expression.as<ast::InvalidExpression>().child)
            return translateExpression(*child);
    }

    switch (expression.kind) {
    case ast::ExpressionKind::IntegerLiteral: {
        if (!type.has_value()) break;
        const std::uint32_t constant =
            addConstant(toBitVector(expression.as<ast::IntegerLiteral>().getValue()));
        const std::uint32_t result = newRegister(*type);
        eir::Instruction instruction = eir::Instruction::make(
            eir::Opcode::LoadConstant, eir::Operand::reg(result), eir::Operand::constant(constant));
        instruction.isSigned = type->isSigned();
        emit(instruction);
        return Value{.reg = result, .type = *type};
    }

    case ast::ExpressionKind::RealLiteral:
        return realConstant(expression.as<ast::RealLiteral>().getValue());

    case ast::ExpressionKind::UnbasedUnsizedIntegerLiteral: {
        if (!type.has_value()) break;
        const std::uint32_t constant =
            addConstant(toBitVector(expression.as<ast::UnbasedUnsizedIntegerLiteral>().getValue()));
        const std::uint32_t result = newRegister(*type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(constant)));
        return Value{.reg = result, .type = *type};
    }

    case ast::ExpressionKind::StringLiteral: {
        const eir::BitVector packed = toBitVector(expression.as<ast::StringLiteral>().getValue());
        const eir::Type stringType = eir::Type::bits(packed.width(), false, false);
        const std::uint32_t constant = addConstant(packed);
        const std::uint32_t result = newRegister(stringType);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(constant)));
        return Value{.reg = result, .type = stringType};
    }

    case ast::ExpressionKind::NamedValue:
    case ast::ExpressionKind::HierarchicalValue: {
        const ast::ValueSymbol& symbol = expression.as<ast::ValueExpressionBase>().symbol;

        // A local of a subroutine being inlined lives in a register.
        if (const Value* local = localFor(symbol)) return copyOf(*local);

        // A parameter, a specparam or an enumeration's value is a constant, not state: reading
        // it must not create an object, because an object would be a per-instance slot for a
        // value that never changes.
        if (const slang::ConstantValue* value = constantOf(symbol)) {
            if (!type.has_value()) break;
            const std::optional<eir::BitVector> bits =
                module->constantBits(*value, *expression.type);
            if (!bits.has_value()) break;
            const std::uint32_t constant = addConstant(*bits);
            const std::uint32_t result = newRegister(*type);
            emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                        eir::Operand::constant(constant)));
            return Value{.reg = result, .type = *type};
        }

        // objectFor has said why there is no object, and saying the read is unsupported too
        // would only bury that.
        const std::optional<std::uint32_t> objectIndex = module->objectFor(symbol);
        if (!objectIndex.has_value()) {
            failed = true;
            return std::nullopt;
        }

        const eir::Type objectType = module->definition().objects[*objectIndex].type;
        const std::optional<std::uint32_t> read = readable(*objectIndex);
        if (!read.has_value()) {
            failed = true;
            return std::nullopt;
        }
        noteRead(*read);
        const std::uint32_t result = newRegister(objectType);
        emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(result),
                                    eir::Operand::object(*read)));
        return Value{.reg = result, .type = objectType};
    }

    case ast::ExpressionKind::LValueReference:
        // Stands for the current value of the assignment target in a compound
        // assignment. It appears only inside one, where the value has been read and
        // bound; reaching it elsewhere is a defect in this translator rather than in the
        // user's source.
        if (lvalueReference.has_value()) return lvalueReference;
        break;

    case ast::ExpressionKind::UnaryOp: return translateUnary(expression);

    case ast::ExpressionKind::BinaryOp: return translateBinary(expression);

    case ast::ExpressionKind::ConditionalOp: return translateConditionalExpression(expression);

    case ast::ExpressionKind::Assignment: return translateAssignment(expression);

    case ast::ExpressionKind::Concatenation: return translateConcatenation(expression);

    case ast::ExpressionKind::Replication: return translateReplication(expression);

    case ast::ExpressionKind::Streaming: return translateStreaming(expression);

    case ast::ExpressionKind::ElementSelect:
    case ast::ExpressionKind::RangeSelect:
    case ast::ExpressionKind::MemberAccess: {
        const std::optional<Location> location = locate(expression);
        if (!location.has_value()) return std::nullopt;
        return readLocation(*location);
    }

    case ast::ExpressionKind::Call: return translateCall(expression);

    case ast::ExpressionKind::Inside: return translateInside(expression);

    case ast::ExpressionKind::SimpleAssignmentPattern:
    case ast::ExpressionKind::StructuredAssignmentPattern:
    case ast::ExpressionKind::ReplicatedAssignmentPattern:
        return translateAssignmentPattern(expression);

    case ast::ExpressionKind::Conversion: {
        // slang inserts a conversion wherever the language's width and signedness rules
        // change a value, so honouring it is what makes the widths downstream correct.
        const auto& conversion = expression.as<ast::ConversionExpression>();
        std::optional<Value> operand = translateExpression(conversion.operand());
        if (!operand.has_value() || !type.has_value()) break;
        // An operand takes the type of the expression it is in, signedness first, so a signed one
        // in an unsigned expression is extended with zeros (IEEE 1800 section 11.8.2). Only the
        // whole right-hand side of an assignment, or what is cast, is extended by its own sign.
        if (conversion.conversionKind == ast::ConversionKind::Propagated && !type->isReal()
            && !operand->type.isReal()) {
            operand = coerce(*operand, eir::Type::bits(operand->type.bitWidth(), type->isSigned(),
                                                       operand->type.isFourState()));
        }
        // A stream fills a wider target from its most significant end (IEEE 1800 section
        // 11.4.14), where any other value is extended on the left.
        if (conversion.operand().kind == ast::ExpressionKind::Streaming)
            return coerce(leftJustified(*operand, *type), *type);
        return coerce(*operand, *type);
    }

    default: break;
    }

    // A conversion fails for its type, which says more than the kind of expression.
    if (!failed) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            expression.kind == ast::ExpressionKind::Conversion
                ? std::format("a conversion to {}", expression.type->toString())
                : "a " + kindName(toString(expression.kind)) + " expression");
        failed = true;
    }
    return std::nullopt;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateStreaming(const ast::Expression& expression) {
    const auto& streaming = expression.as<ast::StreamingConcatenationExpression>();
    const auto refuse = [&](const ast::Expression& where, std::string_view what) {
        module->reportUnsupported(where.sourceRange.start(), what);
        failed = true;
        return std::nullopt;
    };
    if (!streaming.isFixedSize())
        return refuse(expression, "a streaming concatenation of something of no fixed size");
    const std::uint64_t width = streaming.getBitstreamWidth();
    if (width == 0 || width > std::numeric_limits<std::uint32_t>::max())
        return refuse(expression, std::format("a stream of {} bits", width));

    const eir::Type streamType = eir::Type::bits(static_cast<std::uint32_t>(width), false, true);
    const std::uint32_t result = newRegister(streamType);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(addConstant(eir::BitVector::filled(
                                    static_cast<std::uint32_t>(width), eir::Logic::Zero)))));

    // An aggregate is the vector of its bits, its first element or field the highest, which is
    // the order a stream takes them in.
    auto offset = static_cast<std::uint32_t>(width);
    for (const ast::StreamingConcatenationExpression::StreamExpression& stream :
         streaming.streams()) {
        if (stream.withExpr != nullptr)
            return refuse(*stream.withExpr, "a streaming concatenation with a `with` clause");
        const std::optional<Value> value = translateExpression(*stream.operand);
        if (!value.has_value()) return std::nullopt;
        if (value->type.isReal())
            return refuse(*stream.operand, "a real in a streaming concatenation");
        const std::uint32_t bits = value->type.bitWidth();
        if (bits > offset)
            return refuse(expression, "a streaming concatenation whose operands exceed its width");
        offset -= bits;
        const Value raw = coerce(*value, eir::Type::bits(bits, false, true));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                    eir::Operand::reg(raw.reg),
                                    eir::Operand::reg(offsetConstant(offset).reg)));
    }

    const Value stream{.reg = result, .type = streamType};
    return streaming.getSliceSize() == 0
               ? stream
               : reverseSlices(stream, streaming.getSliceSize(), /*fromTop=*/false);
}

ProcessTranslator::Value ProcessTranslator::bitsOf(const Value& value, std::uint32_t offset,
                                                   eir::Type type) {
    const std::uint32_t part = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(part),
                                eir::Operand::reg(value.reg),
                                eir::Operand::reg(offsetConstant(offset).reg)));
    return Value{.reg = part, .type = type};
}

ProcessTranslator::Value ProcessTranslator::reverseSlices(const Value& stream,
                                                          std::uint64_t sliceSize, bool fromTop) {
    const std::uint32_t width = stream.type.bitWidth();
    if (sliceSize >= width) return stream;

    // Each slice moves to where its mirror is: the one `taken` bits from one end is put as far
    // from the other. Packing slices from the least significant end, so that a short slice is the
    // stream's leftmost bits and ends last; unpacking from the most significant end, which undoes
    // that (IEEE 1800 section 11.4.14.2).
    const auto size = static_cast<std::uint32_t>(sliceSize);
    const std::uint32_t result = newRegister(stream.type);
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result),
                                eir::Operand::reg(stream.reg)));
    for (std::uint32_t taken = 0; taken < width; taken += size) {
        const std::uint32_t length = std::min(size, width - taken);
        const std::uint32_t from = fromTop ? width - taken - length : taken;
        const std::uint32_t to = fromTop ? taken : width - taken - length;
        const Value slice =
            bitsOf(stream, from, eir::Type::bits(length, false, stream.type.isFourState()));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                    eir::Operand::reg(slice.reg),
                                    eir::Operand::reg(offsetConstant(to).reg)));
    }
    return Value{.reg = result, .type = stream.type};
}

ProcessTranslator::Value ProcessTranslator::leftJustified(const Value& stream, eir::Type type) {
    const std::uint32_t width = stream.type.bitWidth();
    if (type.bitWidth() <= width) return stream;
    const eir::Type wide = eir::Type::bits(type.bitWidth(), false, stream.type.isFourState());
    const std::uint32_t result = newRegister(wide);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(addConstant(
                                    eir::BitVector::filled(wide.bitWidth(), eir::Logic::Zero)))));
    emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                eir::Operand::reg(stream.reg),
                                eir::Operand::reg(offsetConstant(type.bitWidth() - width).reg)));
    return Value{.reg = result, .type = wide};
}

ProcessTranslator::Value ProcessTranslator::compare(eir::Opcode opcode, const Value& left,
                                                    const Value& right) {
    // A real against anything compares as reals.
    if (left.type.isReal() || right.type.isReal()) {
        const Value a = coerce(left, eir::Type::real());
        const Value b = coerce(right, eir::Type::real());
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg),
                                    eir::Operand::reg(b.reg)));
        return Value{.reg = result, .type = eir::Type::logic()};
    }
    // Comparison operands keep their own width, extended to whichever is wider, because the
    // result is one bit and the comparison itself decides the signedness.
    const bool isSigned = left.type.isSigned() && right.type.isSigned();
    const std::uint32_t width = std::max(left.type.bitWidth(), right.type.bitWidth());
    const eir::Type operandType = eir::Type::bits(width, isSigned, true);

    const Value a = coerce(left, operandType);
    const Value b = coerce(right, operandType);
    const std::uint32_t result = newRegister(eir::Type::logic());
    eir::Instruction instruction = eir::Instruction::make(
        opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg), eir::Operand::reg(b.reg));
    instruction.isSigned = isSigned;
    emit(instruction);
    return Value{.reg = result, .type = eir::Type::logic()};
}

ProcessTranslator::Value
ProcessTranslator::compareAggregates(eir::Opcode opcode, const Value& left, const Value& right,
                                     const std::vector<std::uint32_t>& reals) {
    const bool caseEquality =
        opcode == eir::Opcode::CaseEqual || opcode == eir::Opcode::CaseNotEqual;
    const bool negated = opcode == eir::Opcode::NotEqual || opcode == eir::Opcode::CaseNotEqual;
    const auto loadConstant = [this](const eir::BitVector& bits, eir::Type type) {
        const std::uint32_t reg = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(reg),
                                    eir::Operand::constant(addConstant(bits))));
        return reg;
    };
    const auto both = [this](const Value& one, const Value& other) {
        const std::uint32_t reg = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(reg),
                                    eir::Operand::reg(one.reg), eir::Operand::reg(other.reg)));
        return Value{.reg = reg, .type = eir::Type::logic()};
    };

    // Each real as a real.
    const auto realsEqual = [&](std::uint32_t offset) {
        const std::uint32_t at =
            loadConstant(eir::BitVector::fromUInt64(offset, 32), eir::Type::intType());
        const auto real = [&](const Value& value) {
            const std::uint32_t reg = newRegister(eir::Type::real());
            emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(reg),
                                        eir::Operand::reg(value.reg), eir::Operand::reg(at)));
            return Value{.reg = reg, .type = eir::Type::real()};
        };
        return compare(eir::Opcode::Equal, real(left), real(right));
    };
    Value result = realsEqual(reals.front());
    for (std::size_t index = 1; index < reals.size(); ++index)
        result = both(result, realsEqual(reals[index]));

    // The bits that are no real's, compared as bits with the reals masked out of both.
    const std::uint32_t width = left.type.bitWidth();
    if (reals.size() * 64 < width) {
        eir::BitVector mask = eir::BitVector::filled(width, eir::Logic::One);
        for (const std::uint32_t offset : reals) {
            eir::bitops::assignPartAt(mask.mutableRef(),
                                      eir::BitVector::filled(64, eir::Logic::Zero).ref(), offset);
        }
        const std::uint32_t maskRegister = loadConstant(mask, left.type);
        const auto masked = [&](const Value& value) {
            const std::uint32_t reg = newRegister(left.type);
            emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(reg),
                                        eir::Operand::reg(value.reg),
                                        eir::Operand::reg(maskRegister)));
            return Value{.reg = reg, .type = left.type};
        };
        result = both(result, compare(caseEquality ? eir::Opcode::CaseEqual : eir::Opcode::Equal,
                                      masked(left), masked(right)));
    }

    if (!negated) return result;
    const std::uint32_t inverted = newRegister(eir::Type::logic());
    emit(eir::Instruction::make(eir::Opcode::Not, eir::Operand::reg(inverted),
                                eir::Operand::reg(result.reg)));
    return Value{.reg = inverted, .type = eir::Type::logic()};
}

std::optional<ProcessTranslator::Value> ProcessTranslator::insideItem(const Value& value,
                                                                      const ast::Expression& item) {
    if (item.kind == ast::ExpressionKind::ValueRange) {
        const auto& range = item.as<ast::ValueRangeExpression>();
        if (range.rangeKind != ast::ValueRangeKind::Simple) {
            module->reportUnsupported(item.sourceRange.start(), "a tolerance range");
            failed = true;
            return std::nullopt;
        }
        const std::optional<Value> low = translateExpression(range.left());
        if (!low.has_value()) return std::nullopt;
        const std::optional<Value> high = translateExpression(range.right());
        if (!high.has_value()) return std::nullopt;

        // `low <= value && value <= high`, four-state, so that an unknown bound or value
        // gives X rather than a guess.
        const Value aboveLow = compare(eir::Opcode::LessEqual, *low, value);
        const Value belowHigh = compare(eir::Opcode::LessEqual, value, *high);
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(result),
                                    eir::Operand::reg(aboveLow.reg),
                                    eir::Operand::reg(belowHigh.reg)));
        return Value{.reg = result, .type = eir::Type::logic()};
    }

    const std::optional<Value> itemValue = translateExpression(item);
    if (!itemValue.has_value()) return std::nullopt;
    return compare(eir::Opcode::WildcardEqual, value, *itemValue);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateInside(const ast::Expression& expression) {
    const auto& inside = expression.as<ast::InsideExpression>();

    const std::optional<Value> value = translateExpression(inside.left());
    if (!value.has_value()) return std::nullopt;

    // The items are combined with a four-state OR: 1 if any matches, otherwise X if any could,
    // otherwise 0, which is the result IEEE 1800 section 11.4.13 defines.
    std::optional<Value> result;
    for (const ast::Expression* item : inside.rangeList()) {
        const std::optional<Value> matched = insideItem(*value, *item);
        if (!matched.has_value()) return std::nullopt;
        if (!result.has_value()) {
            result = matched;
            continue;
        }
        const std::uint32_t combined = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::Or, eir::Operand::reg(combined),
                                    eir::Operand::reg(result->reg),
                                    eir::Operand::reg(matched->reg)));
        result = Value{.reg = combined, .type = eir::Type::logic()};
    }
    return result;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateBinary(const ast::Expression& expression) {
    const auto& binary = expression.as<ast::BinaryExpression>();

    const std::optional<Value> left = translateExpression(binary.left());
    if (!left.has_value()) return std::nullopt;
    if ((binary.op == ast::BinaryOperator::LogicalAnd
         || binary.op == ast::BinaryOperator::LogicalOr)
        && hasSideEffects(binary.right()))
        return translateShortCircuit(expression, *left);
    const std::optional<Value> right = translateExpression(binary.right());
    if (!right.has_value()) return std::nullopt;

    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("an operation of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const auto arithmetic = [&](eir::Opcode opcode) -> std::optional<Value> {
        const Value a = coerce(*left, *resultType);
        const Value b = coerce(*right, *resultType);
        const std::uint32_t result = newRegister(*resultType);
        eir::Instruction instruction = eir::Instruction::make(
            opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg), eir::Operand::reg(b.reg));
        instruction.isSigned = resultType->isSigned();
        emit(instruction);
        return Value{.reg = result, .type = *resultType};
    };

    const auto comparison = [&](eir::Opcode opcode, bool swapOperands) -> std::optional<Value> {
        return compare(opcode, swapOperands ? *right : *left, swapOperands ? *left : *right);
    };

    const auto shift = [&](eir::Opcode opcode) -> std::optional<Value> {
        // The shift amount is self-determined: its width has nothing to do with the value
        // being shifted, which is why the bytecode carries a width per operand.
        const Value a = coerce(*left, *resultType);
        const std::uint32_t result = newRegister(*resultType);
        emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg),
                                    eir::Operand::reg(right->reg)));
        return Value{.reg = result, .type = *resultType};
    };

    const auto logical = [&](eir::Opcode opcode) -> std::optional<Value> {
        const Value a = truthOf(*left);
        const Value b = truthOf(*right);
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg),
                                    eir::Operand::reg(b.reg)));
        return Value{.reg = result, .type = eir::Type::logic()};
    };

    // Unpacked arrays and structs holding reals compare element by element.
    const auto aggregates = [&](eir::Opcode opcode) -> std::optional<Value> {
        const ast::Type& operand = *binary.left().type;
        if (operand.isFloating()) return comparison(opcode, false);
        const std::vector<std::uint32_t> reals = realOffsets(*module, operand);
        if (reals.empty()) return comparison(opcode, false);
        return compareAggregates(opcode, *left, *right, reals);
    };

    switch (binary.op) {
    case ast::BinaryOperator::Add: return arithmetic(eir::Opcode::Add);
    case ast::BinaryOperator::Subtract: return arithmetic(eir::Opcode::Subtract);
    case ast::BinaryOperator::Multiply: return arithmetic(eir::Opcode::Multiply);
    case ast::BinaryOperator::Divide: return arithmetic(eir::Opcode::Divide);
    case ast::BinaryOperator::Mod: return arithmetic(eir::Opcode::Modulo);
    case ast::BinaryOperator::BinaryAnd: return arithmetic(eir::Opcode::And);
    case ast::BinaryOperator::BinaryOr: return arithmetic(eir::Opcode::Or);
    case ast::BinaryOperator::BinaryXor: return arithmetic(eir::Opcode::Xor);
    case ast::BinaryOperator::BinaryXnor: return arithmetic(eir::Opcode::Xnor);

    case ast::BinaryOperator::Equality: return aggregates(eir::Opcode::Equal);
    case ast::BinaryOperator::Inequality: return aggregates(eir::Opcode::NotEqual);
    case ast::BinaryOperator::CaseEquality: return aggregates(eir::Opcode::CaseEqual);
    case ast::BinaryOperator::CaseInequality: return aggregates(eir::Opcode::CaseNotEqual);
    case ast::BinaryOperator::WildcardEquality:
        return comparison(eir::Opcode::WildcardEqual, false);
    case ast::BinaryOperator::WildcardInequality:
        return comparison(eir::Opcode::WildcardNotEqual, false);
    case ast::BinaryOperator::LessThan: return comparison(eir::Opcode::LessThan, false);
    case ast::BinaryOperator::LessThanEqual: return comparison(eir::Opcode::LessEqual, false);

    // `a > b` is `b < a`: one comparison opcode each way is enough, and swapping here
    // keeps the value engine's surface smaller.
    case ast::BinaryOperator::GreaterThan: return comparison(eir::Opcode::LessThan, true);
    case ast::BinaryOperator::GreaterThanEqual: return comparison(eir::Opcode::LessEqual, true);

    case ast::BinaryOperator::LogicalAnd: return logical(eir::Opcode::LogicalAnd);
    case ast::BinaryOperator::LogicalOr: return logical(eir::Opcode::LogicalOr);

    case ast::BinaryOperator::LogicalShiftLeft:
    case ast::BinaryOperator::ArithmeticShiftLeft:
        // `<<<` and `<<` differ only in how the standard describes them; both shift
        // zeroes in from the right.
        return shift(eir::Opcode::ShiftLeft);
    case ast::BinaryOperator::LogicalShiftRight: return shift(eir::Opcode::ShiftRightLogical);

    case ast::BinaryOperator::Power: {
        // The exponent is self-determined, as a shift amount is, and its signedness decides
        // what a negative integral one means, so it travels as an immediate. A real exponent
        // uses the double operation of its own instead.
        if (right->type.isReal()) {
            const Value base = coerce(*left, eir::Type::real());
            const Value exponent = coerce(*right, eir::Type::real());
            const std::uint32_t result = newRegister(eir::Type::real());
            emit(eir::Instruction::make(eir::Opcode::RealPower, eir::Operand::reg(result),
                                        eir::Operand::reg(base.reg),
                                        eir::Operand::reg(exponent.reg)));
            return Value{.reg = result, .type = eir::Type::real()};
        }
        const Value base = coerce(*left, *resultType);
        const std::uint32_t result = newRegister(*resultType);
        eir::Instruction instruction =
            eir::Instruction::make(eir::Opcode::Power, eir::Operand::reg(result),
                                   eir::Operand::reg(base.reg), eir::Operand::reg(right->reg),
                                   eir::Operand::immediate(right->type.isSigned() ? 1U : 0U));
        instruction.isSigned = resultType->isSigned();
        emit(instruction);
        return Value{.reg = result, .type = *resultType};
    }
    case ast::BinaryOperator::ArithmeticShiftRight:
        return shift(left->type.isSigned() ? eir::Opcode::ShiftRightArithmetic
                                           : eir::Opcode::ShiftRightLogical);

    default: break;
    }

    module->reportUnsupported(expression.sourceRange.start(), std::string("the `")
                                                                  + std::string(toString(binary.op))
                                                                  + "` operator");
    failed = true;
    return std::nullopt;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateUnary(const ast::Expression& expression) {
    const auto& unary = expression.as<ast::UnaryExpression>();

    // The increment and decrement operators read and write their operand, so they are
    // handled before the operand is translated as a plain value.
    switch (unary.op) {
    case ast::UnaryOperator::Preincrement:
    case ast::UnaryOperator::Predecrement:
    case ast::UnaryOperator::Postincrement:
    case ast::UnaryOperator::Postdecrement: {
        const std::optional<Value> before = translateExpression(unary.operand());
        if (!before.has_value()) return std::nullopt;

        const bool increment = unary.op == ast::UnaryOperator::Preincrement
                               || unary.op == ast::UnaryOperator::Postincrement;
        const std::uint32_t one =
            addConstant(eir::BitVector::fromUInt64(1, before->type.bitWidth()));
        const std::uint32_t oneRegister = newRegister(before->type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(oneRegister),
                                    eir::Operand::constant(one)));

        const std::uint32_t updated = newRegister(before->type);
        emit(eir::Instruction::make(increment ? eir::Opcode::Add : eir::Opcode::Subtract,
                                    eir::Operand::reg(updated), eir::Operand::reg(before->reg),
                                    eir::Operand::reg(oneRegister)));

        const Value result{.reg = updated, .type = before->type};
        if (!assignTo(unary.operand(), result, false)) return std::nullopt;

        // `i++` yields the old value and `++i` the new one.
        const bool yieldsNew = unary.op == ast::UnaryOperator::Preincrement
                               || unary.op == ast::UnaryOperator::Predecrement;
        return yieldsNew ? result : *before;
    }

    default: break;
    }

    const std::optional<Value> operand = translateExpression(unary.operand());
    if (!operand.has_value()) return std::nullopt;

    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("an operation of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const auto elementwise = [&](eir::Opcode opcode) -> std::optional<Value> {
        const Value a = coerce(*operand, *resultType);
        const std::uint32_t result = newRegister(*resultType);
        emit(eir::Instruction::make(opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg)));
        return Value{.reg = result, .type = *resultType};
    };

    const auto reduction = [&](eir::Opcode opcode, bool invert) -> std::optional<Value> {
        const std::uint32_t reduced = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(opcode, eir::Operand::reg(reduced),
                                    eir::Operand::reg(operand->reg)));
        if (!invert) return Value{.reg = reduced, .type = eir::Type::logic()};

        const std::uint32_t inverted = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::Not, eir::Operand::reg(inverted),
                                    eir::Operand::reg(reduced)));
        return Value{.reg = inverted, .type = eir::Type::logic()};
    };

    switch (unary.op) {
    case ast::UnaryOperator::Plus: return coerce(*operand, *resultType);
    case ast::UnaryOperator::Minus: return elementwise(eir::Opcode::Negate);
    case ast::UnaryOperator::BitwiseNot: return elementwise(eir::Opcode::Not);

    case ast::UnaryOperator::BitwiseAnd: return reduction(eir::Opcode::ReduceAnd, false);
    case ast::UnaryOperator::BitwiseOr: return reduction(eir::Opcode::ReduceOr, false);
    case ast::UnaryOperator::BitwiseXor: return reduction(eir::Opcode::ReduceXor, false);
    case ast::UnaryOperator::BitwiseNand: return reduction(eir::Opcode::ReduceAnd, true);
    case ast::UnaryOperator::BitwiseNor: return reduction(eir::Opcode::ReduceOr, true);
    case ast::UnaryOperator::BitwiseXnor: return reduction(eir::Opcode::ReduceXor, true);

    case ast::UnaryOperator::LogicalNot: {
        const Value truth = truthOf(*operand);
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::LogicalNot, eir::Operand::reg(result),
                                    eir::Operand::reg(truth.reg)));
        return Value{.reg = result, .type = eir::Type::logic()};
    }

    default: break;
    }

    module->reportUnsupported(expression.sourceRange.start(), "this unary operator");
    failed = true;
    return std::nullopt;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateConditionalExpression(const ast::Expression& expression) {
    const auto& conditional = expression.as<ast::ConditionalExpression>();

    if (conditional.conditions.size() != 1 || conditional.conditions[0].pattern != nullptr) {
        module->reportUnsupported(expression.sourceRange.start(),
                                  "pattern matching in a conditional expression");
        failed = true;
        return std::nullopt;
    }

    const std::optional<eir::Type> knownType = module->convertType(*expression.type);

    // A condition fixed by the parameters selects one arm for ever, as for `if`. An unknown one
    // merges both, so it is evaluated as any other condition would be. A dead arm slang could
    // not bind leaves the whole `?:` without a type, and then the selected arm's is its own.
    if (const std::optional<ConstantTruth> truth =
            constantTruth(*conditional.conditions[0].expr, module->evaluationScope());
        truth.has_value() && *truth != ConstantTruth::Unknown) {
        const std::optional<Value> selected = translateExpression(
            *truth == ConstantTruth::True ? conditional.left() : conditional.right());
        if (!selected.has_value()) return std::nullopt;
        return coerce(*selected, knownType.value_or(selected->type));
    }

    const std::optional<Value> condition = translateCondition(*conditional.conditions[0].expr);
    if (!condition.has_value()) return std::nullopt;

    const std::optional<eir::Type> resultType = knownType;
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("a conditional expression of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }
    const std::uint32_t result = newRegister(*resultType);

    // Both arms, merged per bit as BitOps::conditional does: what an unknown condition gives.
    const auto merged = [&]() -> bool {
        const std::optional<Value> whenTrue = translateExpression(conditional.left());
        if (!whenTrue.has_value()) return false;
        const std::optional<Value> whenFalse = translateExpression(conditional.right());
        if (!whenFalse.has_value()) return false;
        const Value a = coerce(*whenTrue, *resultType);
        const Value b = coerce(*whenFalse, *resultType);
        emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(result),
                                    eir::Operand::reg(condition->reg), eir::Operand::reg(a.reg),
                                    eir::Operand::reg(b.reg)));
        return true;
    };

    // Evaluating both arms and selecting is the same as evaluating the one selected, and
    // cheaper than branching, unless an arm has an effect: then a known condition evaluates
    // only its own arm (IEEE 1800 section 11.4.11).
    if (!hasSideEffects(conditional.left()) && !hasSideEffects(conditional.right())) {
        if (!merged()) return std::nullopt;
        return Value{.reg = result, .type = *resultType};
    }

    const auto [whenTrue, whenFalse, unknown, join] = branchOnTruth(*condition);
    const auto arm = [&](std::uint32_t block, const ast::Expression& operand) {
        selectBlock(block);
        const std::optional<Value> value = translateExpression(operand);
        if (!value.has_value()) return false;
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result),
                                    eir::Operand::reg(coerce(*value, *resultType).reg)));
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(join)));
        return true;
    };
    if (!arm(whenTrue, conditional.left()) || !arm(whenFalse, conditional.right()))
        return std::nullopt;
    selectBlock(unknown);
    if (!merged()) return std::nullopt;
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(join)));
    selectBlock(join);
    return Value{.reg = result, .type = *resultType};
}

std::array<std::uint32_t, 4> ProcessTranslator::branchOnTruth(const Value& condition) {
    const std::uint32_t whenTrue = newBlock("truth-true");
    const std::uint32_t whenNotTrue = newBlock("truth-not-true");
    const std::uint32_t whenFalse = newBlock("truth-false");
    const std::uint32_t unknown = newBlock("truth-unknown");
    const std::uint32_t join = newBlock("truth-join");

    // Known true is some bit 1; known false is every bit 0; anything else is unknown. A
    // branch takes an unknown condition as false, so each test is made two-state first.
    const eir::Type bit = eir::Type::logic();
    const auto known = [&](eir::Opcode reduce, eir::Logic value) {
        const std::uint32_t reduced = newRegister(bit);
        emit(eir::Instruction::make(reduce, eir::Operand::reg(reduced),
                                    eir::Operand::reg(condition.reg)));
        eir::BitVector expected(1);
        expected.mutableRef().set(0, value);
        const std::uint32_t constant = newRegister(bit);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(constant),
                                    eir::Operand::constant(addConstant(expected))));
        const std::uint32_t test = newRegister(bit);
        emit(eir::Instruction::make(eir::Opcode::CaseEqual, eir::Operand::reg(test),
                                    eir::Operand::reg(reduced), eir::Operand::reg(constant)));
        return test;
    };

    const std::uint32_t isTrue = known(eir::Opcode::ReduceOr, eir::Logic::One);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(isTrue),
                                eir::Operand::block(whenTrue), eir::Operand::block(whenNotTrue)));
    selectBlock(whenNotTrue);
    const std::uint32_t isFalse = known(eir::Opcode::ReduceOr, eir::Logic::Zero);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(isFalse),
                                eir::Operand::block(whenFalse), eir::Operand::block(unknown)));
    return {whenTrue, whenFalse, unknown, join};
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateShortCircuit(const ast::Expression& expression, const Value& left) {
    const auto& binary = expression.as<ast::BinaryExpression>();
    const bool isAnd = binary.op == ast::BinaryOperator::LogicalAnd;
    const eir::Type bit = eir::Type::logic();
    const std::uint32_t result = newRegister(bit);

    const auto [whenTrue, whenFalse, unknown, join] = branchOnTruth(left);

    // The left operand decides: false for `&&`, true for `||`.
    selectBlock(isAnd ? whenFalse : whenTrue);
    eir::BitVector decided(1);
    decided.mutableRef().set(0, isAnd ? eir::Logic::Zero : eir::Logic::One);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(addConstant(decided))));
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(join)));

    // Otherwise the right operand is evaluated, once, wherever the other two paths meet.
    const std::uint32_t evaluate = newBlock("short-circuit-right");
    selectBlock(isAnd ? whenTrue : whenFalse);
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(evaluate)));
    selectBlock(unknown);
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(evaluate)));

    selectBlock(evaluate);
    const std::optional<Value> right = translateExpression(binary.right());
    if (!right.has_value()) return std::nullopt;
    emit(eir::Instruction::make(isAnd ? eir::Opcode::LogicalAnd : eir::Opcode::LogicalOr,
                                eir::Operand::reg(result), eir::Operand::reg(left.reg),
                                eir::Operand::reg(right->reg)));
    emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(join)));

    selectBlock(join);
    return Value{.reg = result, .type = bit};
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateConcatenation(const ast::Expression& expression) {
    const auto& concatenation = expression.as<ast::ConcatenationExpression>();

    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("a concatenation of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const std::uint32_t zero =
        addConstant(eir::BitVector::filled(resultType->bitWidth(), eir::Logic::Zero));
    const std::uint32_t result = newRegister(*resultType);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(zero)));

    // Operands are written most significant first, which is the order they appear in.
    std::uint32_t offset = resultType->bitWidth();
    for (const ast::Expression* operand : concatenation.operands()) {
        // A replication with a count of zero contributes nothing, which IEEE 1800 section
        // 11.4.12.1 allows inside a larger concatenation; a parameterised width that comes to
        // zero is how one usually appears.
        if (operand->type->isVoid() || operand->type->getBitWidth() == 0) continue;

        const std::optional<Value> value = translateExpression(*operand);
        if (!value.has_value()) return std::nullopt;

        if (value->type.bitWidth() > offset) {
            module->reportUnsupported(
                expression.sourceRange.start(),
                std::format("a concatenation of {} bits whose operands are wider",
                            resultType->bitWidth()));
            failed = true;
            return std::nullopt;
        }
        offset -= value->type.bitWidth();

        const std::uint32_t offsetConstant = addConstant(eir::BitVector::fromUInt64(offset, 32));
        const std::uint32_t offsetRegister = newRegister(eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(offsetRegister),
                                    eir::Operand::constant(offsetConstant)));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                    eir::Operand::reg(value->reg),
                                    eir::Operand::reg(offsetRegister)));
    }

    return Value{.reg = result, .type = *resultType};
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateAssignmentPattern(const ast::Expression& expression) {
    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("an assignment pattern of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }

    // slang expands the positional, by-member and default forms into the elements in order, each
    // converted to the type it initialises; a replicated one keeps one copy of them and its count,
    // and each element is evaluated once, as a replication's operand is. In order, the first one
    // highest, is how the storage lays out an array or a struct, so the pattern is the
    // concatenation of its elements.
    const ast::AssignmentPatternExpressionBase* pattern = nullptr;
    std::int64_t copies = 1;
    switch (expression.kind) {
    case ast::ExpressionKind::SimpleAssignmentPattern:
        pattern = &expression.as<ast::SimpleAssignmentPatternExpression>();
        break;
    case ast::ExpressionKind::StructuredAssignmentPattern:
        pattern = &expression.as<ast::StructuredAssignmentPatternExpression>();
        break;
    default: {
        const auto& replicated = expression.as<ast::ReplicatedAssignmentPatternExpression>();
        pattern = &replicated;
        const std::optional<std::int64_t> count = constantValueOf(replicated.count());
        if (!count.has_value() || *count < 0) {
            module->reportUnsupported(expression.sourceRange.start(),
                                      "a replicated assignment pattern whose count is not a "
                                      "constant");
            failed = true;
            return std::nullopt;
        }
        copies = *count;
        break;
    }
    }
    const std::uint32_t zero =
        addConstant(eir::BitVector::filled(resultType->bitWidth(), eir::Logic::Zero));
    const std::uint32_t result = newRegister(*resultType);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(zero)));

    std::vector<Value> elements;
    for (const ast::Expression* element : pattern->elements()) {
        const std::optional<eir::Type> elementType = module->convertType(*element->type);
        if (!elementType.has_value()) {
            module->reportUnsupported(
                element->sourceRange.start(),
                std::format("an element of type {}", element->type->toString()));
            failed = true;
            return std::nullopt;
        }
        const std::optional<Value> value = translateExpression(*element);
        if (!value.has_value()) return std::nullopt;
        elements.push_back(coerceState(coerce(*value, *elementType), *elementType));
    }

    std::uint32_t offset = resultType->bitWidth();
    for (std::int64_t copy = 0; copy < copies; ++copy) {
        for (const Value& stored : elements) {
            if (stored.type.bitWidth() > offset) {
                module->reportUnsupported(
                    expression.sourceRange.start(),
                    std::format("an assignment pattern of {} bits whose elements are wider",
                                resultType->bitWidth()));
                failed = true;
                return std::nullopt;
            }
            offset -= stored.type.bitWidth();

            const Value at = offsetConstant(offset);
            emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                        eir::Operand::reg(stored.reg), eir::Operand::reg(at.reg)));
        }
    }

    return Value{.reg = result, .type = *resultType};
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateReplication(const ast::Expression& expression) {
    const auto& replication = expression.as<ast::ReplicationExpression>();

    const std::optional<std::int64_t> count = constantValueOf(replication.count());
    if (!count.has_value() || *count < 0) {
        module->reportUnsupported(expression.sourceRange.start(),
                                  "a replication whose count is not a constant");
        failed = true;
        return std::nullopt;
    }

    const std::optional<Value> inner = translateExpression(replication.concat());
    if (!inner.has_value()) return std::nullopt;

    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(
            expression.sourceRange.start(),
            std::format("a replication of type {}", expression.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const std::uint32_t zero =
        addConstant(eir::BitVector::filled(resultType->bitWidth(), eir::Logic::Zero));
    const std::uint32_t result = newRegister(*resultType);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(zero)));

    for (std::int64_t repetition = 0; repetition < *count; ++repetition) {
        const std::uint64_t offset =
            static_cast<std::uint64_t>(repetition) * inner->type.bitWidth();
        const std::uint32_t offsetConstant = addConstant(eir::BitVector::fromUInt64(offset, 32));
        const std::uint32_t offsetRegister = newRegister(eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(offsetRegister),
                                    eir::Operand::constant(offsetConstant)));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result),
                                    eir::Operand::reg(inner->reg),
                                    eir::Operand::reg(offsetRegister)));
    }

    return Value{.reg = result, .type = *resultType};
}

std::uint32_t ProcessTranslator::elementBitsOf(const ast::Type& type) {
    const slang::ConstantRange range = type.getFixedRange();
    const std::uint32_t elements = range.width();
    const std::uint32_t total = type.getBitWidth();

    // A ragged or zero-element integral type cannot occur, but dividing by zero here would
    // be far worse than a conservative answer.
    if (elements == 0 || total % elements != 0) return 1;

    return total / elements;
}

ProcessTranslator::Value ProcessTranslator::widenForOffsetArithmetic(const Value& index) {
    // Thirty-two bits addresses any object Enzan can hold, because a vector's width is a
    // 32-bit quantity to begin with. Signedness is preserved so that a negative index stays
    // negative: it then becomes a very large unsigned offset, the select reads out of range,
    // and the result is X — which is what IEEE 1800 requires for an out-of-range select.
    const std::uint32_t width = std::max(index.type.bitWidth(), 32U);
    if (index.type.bitWidth() == width) return index;

    return coerce(index, eir::Type::bits(width, index.type.isSigned(), true));
}

// ---------------------------------------------------------------------------
// Locations: selects and member accesses
// ---------------------------------------------------------------------------
//
// Every select and member access is a window of bits: an element of an array, a field of a
// struct, a bit or a part of a vector. An unpacked aggregate is stored flat, left element and
// first field highest, as a packed one is, so one rule places a window whatever it is a window
// of, and a chain of them — `mem[i].field[3:0]` — composes into one offset. A window in an
// object is read in place and written with a part store; a window in a value that is not an
// object, a parameter for instance, is selected from a register.

namespace {

/// The position from the least significant end, in elements, of `index` in a dimension
/// declared `range`: the right index is at position 0, whichever way the range runs.
std::int64_t positionOf(std::int64_t index, slang::ConstantRange range) {
    return range.left >= range.right ? index - range.right : range.right - index;
}

bool inRange(std::int64_t index, slang::ConstantRange range) {
    return index >= range.lower() && index <= range.upper();
}

} // namespace

ProcessTranslator::Value ProcessTranslator::offsetConstant(std::int64_t offset) {
    const eir::Type type = eir::Type::bits(64, true, false);
    const std::uint32_t constant = addConstant(eir::BitVector::fromInt64(offset, 64));
    const std::uint32_t result = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(constant)));
    return Value{.reg = result, .type = type};
}

ProcessTranslator::Value ProcessTranslator::lowOf(const Location& location) {
    if (location.low.has_value()) return *location.low;
    return offsetConstant(location.constantLow.value_or(0));
}

ProcessTranslator::Value ProcessTranslator::offsetArithmetic(eir::Opcode opcode, const Value& left,
                                                             const Value& right) {
    const std::uint32_t width = std::max(left.type.bitWidth(), right.type.bitWidth());
    const eir::Type type =
        eir::Type::bits(width, left.type.isSigned() && right.type.isSigned(), true);
    const Value a = coerce(left, type);
    const Value b = coerce(right, type);
    const std::uint32_t result = newRegister(type);
    eir::Instruction instruction = eir::Instruction::make(
        opcode, eir::Operand::reg(result), eir::Operand::reg(a.reg), eir::Operand::reg(b.reg));
    instruction.isSigned = type.isSigned();
    emit(instruction);
    return Value{.reg = result, .type = type};
}

ProcessTranslator::Value ProcessTranslator::positionValue(const Value& index,
                                                          slang::ConstantRange range,
                                                          std::uint32_t stride) {
    // Widened before any arithmetic: a 2-bit index into four bytes, scaled in two bits, wraps
    // to zero and every element aliases the first, which looks entirely plausible.
    const Value widened = widenForOffsetArithmetic(index);
    Value position = widened;
    if (range.left >= range.right) {
        if (range.right != 0)
            position =
                offsetArithmetic(eir::Opcode::Subtract, widened, offsetConstant(range.right));
    } else {
        position = offsetArithmetic(eir::Opcode::Subtract, offsetConstant(range.right), widened);
    }
    if (stride == 1) return position;
    return offsetArithmetic(eir::Opcode::Multiply, position, offsetConstant(stride));
}

ProcessTranslator::Value ProcessTranslator::checkedOffset(const Value& offset, const Value& index,
                                                          slang::ConstantRange range) {
    // `lower <= index && index <= upper`, compared as signed 64-bit numbers so that a declared
    // range below zero compares correctly whatever the index's own signedness.
    const Value wide =
        coerce(widenForOffsetArithmetic(index), eir::Type::bits(64, index.type.isSigned(), true));
    const Value signedIndex{.reg = wide.reg, .type = eir::Type::bits(64, true, true)};
    const Value aboveLower =
        compare(eir::Opcode::LessEqual, offsetConstant(range.lower()), signedIndex);
    const Value belowUpper =
        compare(eir::Opcode::LessEqual, signedIndex, offsetConstant(range.upper()));
    const std::uint32_t inside = newRegister(eir::Type::logic());
    emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(inside),
                                eir::Operand::reg(aboveLower.reg),
                                eir::Operand::reg(belowUpper.reg)));

    // Outside the dimension, the offset becomes X, which a read turns into X and a store into
    // nothing; without the check an index past an inner dimension would land in the next
    // element.
    const std::uint32_t unknown = addConstant(eir::BitVector(offset.type.bitWidth()));
    const std::uint32_t unknownRegister = newRegister(offset.type);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(unknownRegister),
                                eir::Operand::constant(unknown)));
    const std::uint32_t result = newRegister(offset.type);
    emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(result),
                                eir::Operand::reg(inside), eir::Operand::reg(offset.reg),
                                eir::Operand::reg(unknownRegister)));
    return Value{.reg = result, .type = offset.type};
}

ProcessTranslator::Location ProcessTranslator::narrowed(const Location& base,
                                                        std::optional<std::int64_t> constantLow,
                                                        std::optional<Value> low, eir::Type type) {
    Location result = base;
    result.type = type;
    result.whole = false;
    if (base.outOfRange) return result;

    if (base.constantLow.has_value() && constantLow.has_value()) {
        result.constantLow = *base.constantLow + *constantLow;
        result.low.reset();
        result.reachLow = *result.constantLow;
        result.reachWidth = type.bitWidth();
        return result;
    }

    const Value baseLow = lowOf(base);
    const Value localLow = low.has_value() ? *low : offsetConstant(constantLow.value_or(0));
    result.constantLow.reset();
    result.low = offsetArithmetic(eir::Opcode::Add, baseLow, localLow);
    // A window that moves is still inside the window it was taken from, which is therefore
    // everything a write through it could reach.
    return result;
}

std::optional<ProcessTranslator::Location>
ProcessTranslator::locate(const ast::Expression& expression) {
    switch (expression.kind) {
    case ast::ExpressionKind::NamedValue:
    case ast::ExpressionKind::HierarchicalValue: {
        const ast::ValueSymbol& symbol = expression.as<ast::ValueExpressionBase>().symbol;
        if (const Value* local = localFor(symbol)) {
            return Location{.root = *local,
                            .type = local->type,
                            .constantLow = 0,
                            .reachWidth = local->type.bitWidth(),
                            .rootIsLocal = true};
        }
        if (constantOf(symbol) != nullptr) break;

        const std::optional<std::uint32_t> objectIndex = module->objectFor(symbol);
        if (!objectIndex.has_value()) {
            failed = true;
            return std::nullopt;
        }
        const eir::Type type = module->definition().objects[*objectIndex].type;
        return Location{.objectIndex = *objectIndex,
                        .type = type,
                        .constantLow = 0,
                        .reachWidth = type.bitWidth()};
    }

    case ast::ExpressionKind::ElementSelect:
        return locateElement(expression.as<ast::ElementSelectExpression>());

    case ast::ExpressionKind::RangeSelect:
        return locateRange(expression.as<ast::RangeSelectExpression>());

    case ast::ExpressionKind::MemberAccess:
        return locateMember(expression.as<ast::MemberAccessExpression>());

    default: break;
    }

    // Any other value — a parameter, a call, a concatenation — is a window of a register.
    const std::optional<Value> value = translateExpression(expression);
    if (!value.has_value()) return std::nullopt;
    return Location{.root = *value,
                    .type = value->type,
                    .constantLow = 0,
                    .reachWidth = value->type.bitWidth()};
}

std::optional<ProcessTranslator::Location>
ProcessTranslator::locateElement(const ast::ElementSelectExpression& select) {
    const std::optional<Location> base = locate(select.value());
    if (!base.has_value()) return std::nullopt;

    const std::optional<eir::Type> elementType = module->convertType(*select.type);
    if (!elementType.has_value()) {
        module->reportUnsupported(select.sourceRange.start(),
                                  std::format("an element of type {}", select.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const ast::Type& baseType = *select.value().type;
    const slang::ConstantRange range = baseType.getFixedRange();
    const std::uint32_t stride =
        baseType.isUnpackedArray() ? elementType->bitWidth() : elementBitsOf(baseType);

    if (const std::optional<std::int64_t> index = constantValueOf(select.selector())) {
        if (!inRange(*index, range)) {
            Location outside = *base;
            outside.type = *elementType;
            outside.whole = false;
            outside.outOfRange = true;
            return outside;
        }
        return narrowed(*base, positionOf(*index, range) * static_cast<std::int64_t>(stride),
                        std::nullopt, *elementType);
    }

    const std::optional<Value> index = translateExpression(select.selector());
    if (!index.has_value()) return std::nullopt;

    // Straight into a whole object, an index past the dimension is past the object, which a
    // read and a store already handle; inside a window it would land in a neighbour.
    Value offset = positionValue(*index, range, stride);
    if (!base->whole) offset = checkedOffset(offset, *index, range);
    Location result = narrowed(*base, std::nullopt, offset, *elementType);

    if (base->whole && base->inObject() && range.left >= range.right) {
        std::tie(result.reachLow, result.reachWidth) =
            reachOfSelect(select.selector(), range.right, stride, elementType->bitWidth(), false,
                          base->type.bitWidth());
    }
    return result;
}

std::optional<ProcessTranslator::Location>
ProcessTranslator::locateRange(const ast::RangeSelectExpression& select) {
    const std::optional<Location> base = locate(select.value());
    if (!base.has_value()) return std::nullopt;

    const std::optional<eir::Type> partType = module->convertType(*select.type);
    if (!partType.has_value()) {
        module->reportUnsupported(select.sourceRange.start(),
                                  std::format("a part select of type {}", select.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const ast::Type& baseType = *select.value().type;
    const slang::ConstantRange range = baseType.getFixedRange();
    std::uint32_t stride = elementBitsOf(baseType);
    if (baseType.isUnpackedArray()) {
        const std::optional<eir::Type> element =
            module->convertType(*baseType.getArrayElementType());
        if (!element.has_value()) {
            module->reportUnsupported(
                select.sourceRange.start(),
                std::format("an element of type {}", baseType.getArrayElementType()->toString()));
            failed = true;
            return std::nullopt;
        }
        stride = element->bitWidth();
    }
    const auto count = static_cast<std::int64_t>(partType->bitWidth() / std::max(stride, 1U));
    const bool descending = range.left >= range.right;

    // The window's low bit is the position of whichever selected index sits lowest, which
    // depends on which way the dimension runs.
    const auto fromConstant = [&](std::int64_t lowIndex,
                                  std::int64_t highIndex) -> std::optional<Location> {
        const bool lowInside = inRange(lowIndex, range);
        const bool highInside = inRange(highIndex, range);
        if (!lowInside && !highInside) {
            Location outside = *base;
            outside.type = *partType;
            outside.whole = false;
            outside.outOfRange = true;
            return outside;
        }
        const std::int64_t bottom = descending ? lowIndex : highIndex;
        const std::int64_t position = positionOf(bottom, range) * static_cast<std::int64_t>(stride);
        if ((!lowInside || !highInside) && (!base->whole || position < 0)) {
            module->reportUnsupported(select.sourceRange.start(),
                                      "a part select that runs past its declared range here");
            failed = true;
            return std::nullopt;
        }
        return narrowed(*base, position, std::nullopt, *partType);
    };

    switch (select.getSelectionKind()) {
    case ast::RangeSelectionKind::Simple: {
        const std::optional<std::int64_t> left = constantValueOf(select.left());
        const std::optional<std::int64_t> right = constantValueOf(select.right());
        if (!left.has_value() || !right.has_value()) {
            // A simple range select must have constant bounds in the language; reaching
            // here means slang kept them symbolic in a way this frontend cannot fold.
            module->reportUnsupported(select.sourceRange.start(),
                                      "a part select whose bounds are not constant here");
            failed = true;
            return std::nullopt;
        }
        return fromConstant(std::min(*left, *right), std::max(*left, *right));
    }

    case ast::RangeSelectionKind::IndexedUp:
    case ast::RangeSelectionKind::IndexedDown: {
        const bool up = select.getSelectionKind() == ast::RangeSelectionKind::IndexedUp;
        if (const std::optional<std::int64_t> start = constantValueOf(select.left())) {
            const std::int64_t other = up ? *start + count - 1 : *start - count + 1;
            return fromConstant(std::min(*start, other), std::max(*start, other));
        }

        const std::optional<Value> start = translateExpression(select.left());
        if (!start.has_value()) return std::nullopt;

        // `[b +: n]` holds b to b+n-1 and `[b -: n]` holds b-n+1 to b; the one of those
        // sitting lowest in storage gives the offset.
        Value bottom = widenForOffsetArithmetic(*start);
        if (up != descending) {
            bottom = offsetArithmetic(up ? eir::Opcode::Add : eir::Opcode::Subtract, bottom,
                                      offsetConstant(count - 1));
        }
        Value offset = positionValue(bottom, range, stride);
        if (!base->whole) offset = checkedOffset(offset, bottom, range);
        Location result = narrowed(*base, std::nullopt, offset, *partType);

        if (base->whole && base->inObject() && descending) {
            std::tie(result.reachLow, result.reachWidth) =
                reachOfSelect(select.left(), range.right, stride, partType->bitWidth(), !up,
                              base->type.bitWidth());
        }
        return result;
    }
    }

    module->reportUnsupported(select.sourceRange.start(), "this part select form");
    failed = true;
    return std::nullopt;
}

std::optional<ProcessTranslator::Location>
ProcessTranslator::locateMember(const ast::MemberAccessExpression& access) {
    if (access.member.kind != slang::ast::SymbolKind::Field) {
        module->reportUnsupported(access.sourceRange.start(), "this kind of member access");
        failed = true;
        return std::nullopt;
    }
    const auto& field = access.member.as<ast::FieldSymbol>();

    const std::optional<eir::Type> fieldType = module->convertType(*access.type);
    if (!fieldType.has_value()) {
        module->reportUnsupported(
            access.sourceRange.start(),
            std::format("the member '{}' of type {}", field.name, access.type->toString()));
        failed = true;
        return std::nullopt;
    }

    const std::optional<Location> base = locate(access.value());
    if (!base.has_value()) return std::nullopt;

    // A packed struct's fields carry their offsets. An unpacked one is laid out as a packed one
    // would be, first field highest, so a field sits above every field declared after it.
    auto offset = static_cast<std::int64_t>(field.bitOffset);
    const ast::Type& structType = access.value().type->getCanonicalType();
    if (structType.isUnpackedStruct()) {
        offset = 0;
        for (const ast::FieldSymbol* other : structType.as<ast::UnpackedStructType>().fields) {
            if (other->fieldIndex <= field.fieldIndex) continue;
            const std::optional<eir::Type> otherType = module->convertType(other->getType());
            if (!otherType.has_value()) {
                module->reportUnsupported(access.sourceRange.start(),
                                          std::format("the member '{}' of type {}", other->name,
                                                      other->getType().toString()));
                failed = true;
                return std::nullopt;
            }
            offset += otherType->bitWidth();
        }
    }
    return narrowed(*base, offset, std::nullopt, *fieldType);
}

std::optional<ProcessTranslator::Value> ProcessTranslator::readLocation(const Location& location) {
    const eir::Type type = location.type;

    if (location.outOfRange) {
        // An out-of-range read is the type's default: X when four-state, zero when two-state.
        const std::uint32_t constant = addConstant(eir::BitVector::filled(
            type.bitWidth(), type.isFourState() ? eir::Logic::Unknown : eir::Logic::Zero));
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                    eir::Operand::constant(constant)));
        return Value{.reg = result, .type = type};
    }

    // The object read, or its sampled copy while an assertion's booleans are translated.
    std::uint32_t read = location.objectIndex;
    if (location.inObject()) {
        const std::optional<std::uint32_t> readableObject = readable(location.objectIndex);
        if (!readableObject.has_value()) {
            failed = true;
            return std::nullopt;
        }
        read = *readableObject;
    }

    if (location.whole) {
        if (!location.inObject())
            return location.rootIsLocal ? copyOf(location.root) : location.root;
        noteRead(read);
        const std::uint32_t result = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(result),
                                    eir::Operand::object(read)));
        return Value{.reg = result, .type = type};
    }

    const Value low = lowOf(location);
    const std::uint32_t result = newRegister(type);
    if (location.inObject()) {
        noteRead(read);
        emit(eir::Instruction::make(eir::Opcode::ReadObjectPart, eir::Operand::reg(result),
                                    eir::Operand::object(read), eir::Operand::reg(low.reg)));
    } else {
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(result),
                                    eir::Operand::reg(location.root.reg),
                                    eir::Operand::reg(low.reg)));
    }
    return Value{.reg = result, .type = type};
}

bool ProcessTranslator::writeLocation(const ast::Expression& target, const Location& location,
                                      const Value& value, bool nonBlocking) {
    if (!location.inObject() && location.rootIsLocal) {
        if (refuseDelayedWrite(target)) return false;
        // A window of a local is spliced into its register, which is all a local is.
        if (location.outOfRange) return true;
        const Value stored = coerceState(coerce(value, location.type), location.type);
        if (location.whole) {
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(location.root.reg),
                                        eir::Operand::reg(stored.reg)));
            return true;
        }
        const Value low = lowOf(location);
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(location.root.reg),
                                    eir::Operand::reg(stored.reg), eir::Operand::reg(low.reg)));
        return true;
    }

    if (!location.inObject()) {
        module->reportUnsupported(target.sourceRange.start(),
                                  "writing through anything but a plain signal reference");
        failed = true;
        return false;
    }

    // The language discards a write outside its dimension, so it drives nothing.
    if (location.outOfRange) return true;

    const Value stored = coerceState(coerce(value, location.type), location.type);

    if (location.whole) {
        noteWholeWrite(location.objectIndex);
        return emitWholeStore(location.objectIndex, stored.reg, nonBlocking);
    }

    // The bits written, for the driver this process is: exactly the window when it is
    // constant, and everything it could reach when it moves.
    const bool written =
        location.constantLow.has_value()
            ? noteWrite(location.objectIndex, *location.constantLow, location.type.bitWidth())
            : noteWrite(location.objectIndex, location.reachLow, location.reachWidth);
    if (!written) return true;

    const Value low = lowOf(location);
    if (storeDelay.has_value()) {
        const std::optional<std::uint32_t> delay =
            storeDelayFor(stored.reg, stored.type.bitWidth());
        if (!delay.has_value()) return false;
        emitDelayedPartStore(location.objectIndex, stored.reg, low, *delay, nonBlocking);
        return true;
    }
    emit(eir::Instruction::make(nonBlocking ? eir::Opcode::StorePartNonBlocking
                                            : eir::Opcode::StorePart,
                                {}, eir::Operand::object(location.objectIndex),
                                eir::Operand::reg(stored.reg), eir::Operand::reg(low.reg)));
    return true;
}

bool ProcessTranslator::emitWholeStore(std::uint32_t objectIndex, std::uint32_t reg,
                                       bool nonBlocking) {
    if (storeDelay.has_value()) {
        const eir::Type type = module->definition().objects[objectIndex].type;
        const std::optional<std::uint32_t> delay = storeDelayFor(reg, type.bitWidth());
        if (!delay.has_value()) return false;
        emit(eir::Instruction::make(
            nonBlocking ? eir::Opcode::StoreNonBlockingDelayed : eir::Opcode::StoreDelayed, {},
            eir::Operand::object(objectIndex), eir::Operand::reg(reg), eir::Operand::reg(*delay)));
        return true;
    }
    emit(eir::Instruction::make(nonBlocking ? eir::Opcode::StoreNonBlocking : eir::Opcode::Store,
                                {}, eir::Operand::object(objectIndex), eir::Operand::reg(reg)));
    return true;
}

void ProcessTranslator::emitDelayedPartStore(std::uint32_t objectIndex, std::uint32_t stored,
                                             const Value& low, std::uint32_t delay,
                                             bool nonBlocking) {
    // The offset and the delay in one operand, the offset in the low 64 bits.
    const eir::Type both = eir::Type::bits(128, false, true);
    const std::uint32_t packed = newRegister(both);
    emit(eir::Instruction::make(
        eir::Opcode::LoadConstant, eir::Operand::reg(packed),
        eir::Operand::constant(addConstant(eir::BitVector::filled(128, eir::Logic::Zero)))));
    const auto splice = [&](std::uint32_t splicedValue, std::uint64_t at) {
        const std::uint32_t offset = newRegister(eir::Type::bits(32, false, false));
        emit(eir::Instruction::make(
            eir::Opcode::LoadConstant, eir::Operand::reg(offset),
            eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(at, 32)))));
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(packed),
                                    eir::Operand::reg(splicedValue), eir::Operand::reg(offset)));
    };
    splice(coerce(low, eir::Type::bits(64, false, low.type.isFourState())).reg, 0);
    splice(delay, 64);
    emit(eir::Instruction::make(
        nonBlocking ? eir::Opcode::StorePartNonBlockingDelayed : eir::Opcode::StorePartDelayed, {},
        eir::Operand::object(objectIndex), eir::Operand::reg(stored), eir::Operand::reg(packed)));
}

bool ProcessTranslator::refuseDelayedWrite(const ast::Expression& target) {
    if (!storeDelay.has_value()) return false;
    module->reportUnsupported(target.sourceRange.start(), "a delayed write to a local variable");
    failed = true;
    return true;
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateFileOpen(const ast::CallExpression& call,
                                     const ast::Expression& expression) {
    // The name and the mode are each a string literal or a vector holding one, which the
    // runtime reads as characters.
    eir::SysTaskCall descriptor;
    descriptor.kind = eir::SysTaskKind::FileOpen;
    descriptor.location = module->convertLocation(expression.sourceRange.start());
    for (const ast::Expression* argument : call.arguments()) {
        // slang converts a literal to `string`, which has no storage here; its characters do.
        const ast::StringLiteral* literal = stringLiteralOf(*argument);
        const std::optional<Value> value =
            translateExpression(literal != nullptr ? *literal : *argument);
        if (!value.has_value()) return std::nullopt;
        descriptor.arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
    }

    // A call whose name or mode is a vector, which slang refuses and Enzan excuses (see
    // FileNameArguments), has slang's error type: `$fopen` gives an `int` all the same.
    const std::optional<eir::Type> resultType =
        expression.type->isError() ? std::optional<eir::Type>(eir::Type::bits(32, true, false))
                                   : module->convertType(*expression.type);
    if (!resultType.has_value()) {
        module->reportUnsupported(expression.sourceRange.start(), "this use of $fopen's result");
        failed = true;
        return std::nullopt;
    }
    const std::uint32_t index = addSysCall(std::move(descriptor));
    const eir::Type word = eir::Type::bits(32, false, false);
    const std::uint32_t result = newRegister(word);
    emit(eir::Instruction::make(eir::Opcode::SysFunction, eir::Operand::reg(result),
                                eir::Operand::sysCall(index)));
    return coerce(Value{.reg = result, .type = word}, *resultType);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateFileGetCharacter(const ast::CallExpression& call,
                                             const ast::Expression& expression) {
    // slang has checked that there is one argument, the descriptor.
    eir::SysTaskCall descriptor;
    descriptor.kind = eir::SysTaskKind::FileGetCharacter;
    descriptor.location = module->convertLocation(expression.sourceRange.start());
    const std::optional<Value> file = translateExpression(*call.arguments()[0]);
    if (!file.has_value()) return std::nullopt;
    descriptor.arguments.push_back(
        eir::SysTaskArgument{.value = eir::Operand::reg(file->reg), .type = file->type});

    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) return std::nullopt;
    const std::uint32_t index = addSysCall(std::move(descriptor));
    const eir::Type word = eir::Type::bits(32, true, false);
    const std::uint32_t result = newRegister(word);
    emit(eir::Instruction::make(eir::Opcode::SysFunction, eir::Operand::reg(result),
                                eir::Operand::sysCall(index)));
    return coerce(Value{.reg = result, .type = word}, *resultType);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateRandom(std::string_view name, const ast::CallExpression& call,
                                   const ast::Expression& expression) {
    eir::SysTaskCall descriptor;
    if (name == "$random") {
        descriptor.kind = eir::SysTaskKind::Random;
    } else if (name == "$urandom") {
        descriptor.kind = eir::SysTaskKind::URandom;
    } else {
        descriptor.kind = eir::SysTaskKind::URandomRange;
    }
    descriptor.location = module->convertLocation(expression.sourceRange.start());
    for (const ast::Expression* argument : call.arguments()) {
        const std::optional<Value> value = translateExpression(*argument);
        if (!value.has_value()) return std::nullopt;
        descriptor.arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
    }

    // `$random(seed)` also updates its seed, which is what makes the next call draw something
    // else: the runtime returns the new seed above the draw, and it is written back here.
    const bool isRandom = descriptor.kind == eir::SysTaskKind::Random;
    const bool seeded = isRandom && !call.arguments().empty();
    const eir::Type drawn = eir::Type::bits(seeded ? 64 : 32, false, false);
    const std::uint32_t index = addSysCall(std::move(descriptor));
    const std::uint32_t result = newRegister(drawn);
    emit(eir::Instruction::make(eir::Opcode::SysFunction, eir::Operand::reg(result),
                                eir::Operand::sysCall(index)));

    const eir::Type word = eir::Type::bits(32, isRandom, false);
    const std::optional<eir::Type> resultType = module->convertType(*expression.type);
    if (!resultType.has_value()) return std::nullopt;
    if (!seeded) return coerce(Value{.reg = result, .type = word}, *resultType);

    const auto part = [&](std::uint32_t low) {
        const std::uint32_t offset = newRegister(eir::Type::intType());
        emit(eir::Instruction::make(
            eir::Opcode::LoadConstant, eir::Operand::reg(offset),
            eir::Operand::constant(addConstant(eir::BitVector::fromUInt64(low, 32)))));
        const std::uint32_t piece = newRegister(word);
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(piece),
                                    eir::Operand::reg(result), eir::Operand::reg(offset)));
        return Value{.reg = piece, .type = word};
    };
    // slang converts the seed to `$random`'s 32-bit integer, so the variable is underneath.
    const ast::Expression* seedVariable = call.arguments()[0];
    while (seedVariable->kind == ast::ExpressionKind::Conversion)
        seedVariable = &seedVariable->as<ast::ConversionExpression>().operand();
    if (!assignTo(*seedVariable, part(32), false)) return std::nullopt;
    return coerce(part(0), *resultType);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateCall(const ast::Expression& expression) {
    const auto& call = expression.as<ast::CallExpression>();

    // Anything slang folded to a constant — `$bits`, `$clog2`, a constant function call —
    // is already an answer and needs no runtime support at all.
    if (const slang::ConstantValue* constant = expression.getConstant();
        constant != nullptr && constant->isInteger()) {
        const std::optional<eir::Type> type = module->convertType(*expression.type);
        if (type.has_value()) {
            const std::uint32_t index = addConstant(toBitVector(constant->integer()));
            const std::uint32_t result = newRegister(*type);
            emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                        eir::Operand::constant(index)));
            return Value{.reg = result, .type = *type};
        }
    }

    if (call.isSystemCall()) {
        const std::string_view name = call.getSubroutineName();
        if (name == "$past" || name == "$rose" || name == "$fell" || name == "$stable"
            || name == "$changed" || name == "$sampled")
            return translateSampledFunction(call, name);
        if (name == "$realtime") {
            // The run's ticks counted in the calling scope's unit, a fraction of it included.
            const eir::Type ticksType = eir::Type::bits(64, false, false);
            const std::uint32_t ticks = newRegister(ticksType);
            emit(eir::Instruction::make(eir::Opcode::ReadTime, eir::Operand::reg(ticks)));
            const Value time = coerce(Value{.reg = ticks, .type = ticksType}, eir::Type::real());
            const int coarser = timeExponentOf(timeScaleHere().base) - module->runTimeUnit();
            if (coarser == 0) return time;
            const Value factor =
                realConstant(static_cast<double>(powerOfTen(coarser > 0 ? coarser : -coarser)));
            const std::uint32_t result = newRegister(eir::Type::real());
            emit(eir::Instruction::make(coarser > 0 ? eir::Opcode::Divide : eir::Opcode::Multiply,
                                        eir::Operand::reg(result), eir::Operand::reg(time.reg),
                                        eir::Operand::reg(factor.reg)));
            return Value{.reg = result, .type = eir::Type::real()};
        }

        const auto unaryMath = [&]() -> std::optional<eir::RealUnaryFunction> {
            if (name == "$ln") return eir::RealUnaryFunction::Ln;
            if (name == "$log10") return eir::RealUnaryFunction::Log10;
            if (name == "$exp") return eir::RealUnaryFunction::Exp;
            if (name == "$sqrt") return eir::RealUnaryFunction::Sqrt;
            if (name == "$floor") return eir::RealUnaryFunction::Floor;
            if (name == "$ceil") return eir::RealUnaryFunction::Ceil;
            if (name == "$sin") return eir::RealUnaryFunction::Sin;
            if (name == "$cos") return eir::RealUnaryFunction::Cos;
            if (name == "$tan") return eir::RealUnaryFunction::Tan;
            if (name == "$asin") return eir::RealUnaryFunction::Asin;
            if (name == "$acos") return eir::RealUnaryFunction::Acos;
            if (name == "$atan") return eir::RealUnaryFunction::Atan;
            if (name == "$sinh") return eir::RealUnaryFunction::Sinh;
            if (name == "$cosh") return eir::RealUnaryFunction::Cosh;
            if (name == "$tanh") return eir::RealUnaryFunction::Tanh;
            if (name == "$asinh") return eir::RealUnaryFunction::Asinh;
            if (name == "$acosh") return eir::RealUnaryFunction::Acosh;
            if (name == "$atanh") return eir::RealUnaryFunction::Atanh;
            return std::nullopt;
        }();
        if (unaryMath.has_value() && call.arguments().size() == 1) {
            const std::optional<Value> argument = translateExpression(*call.arguments()[0]);
            if (!argument.has_value()) return std::nullopt;
            const Value real = coerce(*argument, eir::Type::real());
            const std::uint32_t result = newRegister(eir::Type::real());
            emit(eir::Instruction::make(
                eir::Opcode::RealUnaryMath, eir::Operand::reg(result), eir::Operand::reg(real.reg),
                eir::Operand::immediate(static_cast<std::uint32_t>(*unaryMath))));
            return Value{.reg = result, .type = eir::Type::real()};
        }

        const auto binaryMath = [&]() -> std::optional<eir::RealBinaryFunction> {
            if (name == "$pow") return eir::RealBinaryFunction::Pow;
            if (name == "$atan2") return eir::RealBinaryFunction::Atan2;
            if (name == "$hypot") return eir::RealBinaryFunction::Hypot;
            return std::nullopt;
        }();
        if (binaryMath.has_value() && call.arguments().size() == 2) {
            const std::optional<Value> left = translateExpression(*call.arguments()[0]);
            const std::optional<Value> right = translateExpression(*call.arguments()[1]);
            if (!left.has_value() || !right.has_value()) return std::nullopt;
            const Value a = coerce(*left, eir::Type::real());
            const Value b = coerce(*right, eir::Type::real());
            const std::uint32_t result = newRegister(eir::Type::real());
            emit(eir::Instruction::make(
                eir::Opcode::RealBinaryMath, eir::Operand::reg(result), eir::Operand::reg(a.reg),
                eir::Operand::reg(b.reg),
                eir::Operand::immediate(static_cast<std::uint32_t>(*binaryMath))));
            return Value{.reg = result, .type = eir::Type::real()};
        }

        // The conversions IEEE 1800 section 20.5 names: `$rtoi` drops the fraction where an
        // assignment would round it, `$itor` is the assignment's, and the other two move the
        // bits of the double unchanged.
        if ((name == "$rtoi" || name == "$itor" || name == "$realtobits" || name == "$bitstoreal")
            && call.arguments().size() == 1) {
            const std::optional<eir::Type> type = module->convertType(*expression.type);
            const std::optional<Value> argument = translateExpression(*call.arguments()[0]);
            if (!type.has_value() || !argument.has_value()) return std::nullopt;
            if (name == "$itor") return coerce(*argument, *type);
            const std::uint32_t result = newRegister(*type);
            if (name == "$rtoi") {
                const Value real = coerce(*argument, eir::Type::real());
                emit(eir::Instruction::make(eir::Opcode::Truncate, eir::Operand::reg(result),
                                            eir::Operand::reg(real.reg)));
                return Value{.reg = result, .type = *type};
            }
            const Value bits =
                coerce(*argument, name == "$realtobits" ? eir::Type::real()
                                                        : eir::Type::bits(64, false, false));
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result),
                                        eir::Operand::reg(bits.reg)));
            return Value{.reg = result, .type = *type};
        }

        if (name == "$time" || name == "$stime") {
            // The run's ticks, counted in the calling scope's unit and rounded to a whole one
            // (IEEE 1800 section 20.3.1).
            const std::optional<eir::Type> type = module->convertType(*expression.type);
            const eir::Type resultType = type.value_or(eir::Type::bits(64, false, false));
            const eir::Type ticksType = eir::Type::bits(64, false, false);
            const std::uint32_t ticks = newRegister(ticksType);
            emit(eir::Instruction::make(eir::Opcode::ReadTime, eir::Operand::reg(ticks)));
            const int coarser = timeExponentOf(timeScaleHere().base) - module->runTimeUnit();
            Value time{.reg = ticks, .type = ticksType};
            if (coarser > 0) {
                const std::uint64_t divisor = powerOfTen(coarser);
                time = offsetArithmetic(eir::Opcode::Add, time,
                                        offsetConstant(static_cast<std::int64_t>(divisor / 2)));
                time = offsetArithmetic(eir::Opcode::Divide, time,
                                        offsetConstant(static_cast<std::int64_t>(divisor)));
            } else if (coarser < 0) {
                time = offsetArithmetic(
                    eir::Opcode::Multiply, time,
                    offsetConstant(static_cast<std::int64_t>(powerOfTen(-coarser))));
            }
            return coerce(time, resultType);
        }

        // A cast in the form of a call: the bits are the argument's, and only the type that
        // reads them changes.
        if ((name == "$signed" || name == "$unsigned") && call.arguments().size() == 1) {
            const std::optional<eir::Type> type = module->convertType(*expression.type);
            const std::optional<Value> operand = translateExpression(*call.arguments()[0]);
            if (!operand.has_value() || !type.has_value()) return std::nullopt;
            return coerce(*operand, *type);
        }

        // slang folds `$bits` only where a constant is required, as in a declaration, but a
        // fixed-size argument's width is known regardless, as in a loop bound such as
        // `i < $bits(parity_t)`. The argument is not evaluated (IEEE 1800 section 20.6.2).
        if (name == "$bits" && call.arguments().size() == 1
            && call.arguments()[0]->type->isFixedSize()) {
            const std::optional<eir::Type> type = module->convertType(*expression.type);
            if (!type.has_value()) return std::nullopt;
            const std::uint32_t index = addConstant(eir::BitVector::fromUInt64(
                call.arguments()[0]->type->getBitstreamWidth(), type->bitWidth()));
            const std::uint32_t result = newRegister(*type);
            emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                        eir::Operand::constant(index)));
            return Value{.reg = result, .type = *type};
        }

        if (name == "$random" || name == "$urandom" || name == "$urandom_range")
            return translateRandom(name, call, expression);
        if (name == "$fopen") return translateFileOpen(call, expression);
        if (name == "$fgetc") return translateFileGetCharacter(call, expression);

        // `$clog2` of a variable, such as a loop index; slang has folded every constant one.
        if (name == "$clog2" && call.arguments().size() == 1) {
            const std::optional<Value> operand = translateExpression(*call.arguments()[0]);
            const std::optional<eir::Type> type = module->convertType(*expression.type);
            if (!operand.has_value() || !type.has_value()) return std::nullopt;
            const std::uint32_t result = newRegister(*type);
            emit(eir::Instruction::make(eir::Opcode::CeilLog2, eir::Operand::reg(result),
                                        eir::Operand::reg(operand->reg)));
            return Value{.reg = result, .type = *type};
        }

        if (name == "$isunknown" || name == "$countones" || name == "$onehot"
            || name == "$onehot0") {
            return translateBitCount(name, call, expression);
        }

        module->reportUnsupported(expression.sourceRange.start(),
                                  std::string("the system function ") + std::string(name));
        failed = true;
        return std::nullopt;
    }

    return inlineCall(call, expression);
}

const ProcessTranslator::Value* ProcessTranslator::localFor(const ast::ValueSymbol& symbol) const {
    const auto found = locals.find(&symbol);
    return found != locals.end() ? &found->second : nullptr;
}

ProcessTranslator::Value ProcessTranslator::copyOf(const Value& value) {
    const std::uint32_t result = newRegister(value.type);
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result),
                                eir::Operand::reg(value.reg)));
    return Value{.reg = result, .type = value.type};
}

ProcessTranslator::Value ProcessTranslator::defaultValue(eir::Type type) {
    const std::uint32_t constant = addConstant(eir::BitVector::filled(
        type.bitWidth(), type.isFourState() ? eir::Logic::Unknown : eir::Logic::Zero));
    const std::uint32_t result = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(result),
                                eir::Operand::constant(constant)));
    return Value{.reg = result, .type = type};
}

void ProcessTranslator::bindLocals(const ast::Scope& scope) {
    for (const ast::Symbol& member : scope.members()) {
        if (member.kind == slang::ast::SymbolKind::StatementBlock) {
            bindLocals(member.as<ast::StatementBlockSymbol>());
            continue;
        }
        if (member.kind != slang::ast::SymbolKind::Variable
            && member.kind != slang::ast::SymbolKind::FormalArgument)
            continue;

        const auto& variable = member.as<ast::VariableSymbol>();
        // A static variable is the module's storage, shared by every call, and is reached
        // through its object as any other is.
        if (staticSubroutineOf(variable) != nullptr) continue;

        const std::optional<eir::Type> type = module->convertType(variable.getType());
        if (!type.has_value()) {
            module->reportUnsupported(variable.location,
                                      std::format("the type of '{}'", variable.name));
            failed = true;
            return;
        }
        // Every call starts its automatic locals afresh, at their type's default; a declaration
        // with an initialiser sets it where the declaration is (see translateStatement).
        locals.insert_or_assign(&variable, defaultValue(*type));
    }
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::inlineCall(const ast::CallExpression& call, const ast::Expression& expression) {
    const ast::SubroutineSymbol& subroutine = *std::get<0>(call.subroutine);

    if (std::ranges::any_of(inlineFrames, [&subroutine](const InlineFrame& frame) {
            return frame.subroutine == &subroutine;
        })) {
        module->reportUnsupported(expression.sourceRange.start(),
                                  std::format("a recursive call of '{}'", subroutine.name));
        failed = true;
        return std::nullopt;
    }

    // The arguments are evaluated where the call is, before anything of the callee is bound,
    // so that an argument naming a variable the callee also declares means the caller's.
    const auto formals = subroutine.getArguments();
    const auto actuals = call.arguments();
    if (formals.size() != actuals.size()) {
        module->reportUnsupported(expression.sourceRange.start(), "this call's arguments");
        failed = true;
        return std::nullopt;
    }

    // An output's actual is the left side of an assignment slang builds for it.
    const auto targetOf = [](const ast::Expression* actual) -> const ast::Expression* {
        if (actual->kind == ast::ExpressionKind::Assignment)
            return &actual->as<ast::AssignmentExpression>().left();
        return actual;
    };

    std::vector<std::optional<Value>> inputs(formals.size());
    for (std::size_t index = 0; index < formals.size(); ++index) {
        const ast::ArgumentDirection direction = formals[index]->direction;
        if (direction == ast::ArgumentDirection::Ref) {
            module->reportUnsupported(actuals[index]->sourceRange.start(), "a `ref` argument");
            failed = true;
            return std::nullopt;
        }
        if (direction == ast::ArgumentDirection::Out) continue;

        const ast::Expression* source =
            direction == ast::ArgumentDirection::InOut ? targetOf(actuals[index]) : actuals[index];
        inputs[index] = translateExpression(*source);
        if (!inputs[index].has_value()) return std::nullopt;
    }

    // Bind the callee's variables, keeping whatever they shadow for after the call.
    const std::map<const ast::ValueSymbol*, Value> outer = locals;
    bindLocals(subroutine);
    if (failed) return std::nullopt;

    for (std::size_t index = 0; index < formals.size(); ++index) {
        const std::optional<Value>& input = inputs[index];
        if (!input.has_value()) continue;
        const Value& bound = locals.at(formals[index]);
        const Value converted = coerceState(coerce(*input, bound.type), bound.type);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(bound.reg),
                                    eir::Operand::reg(converted.reg)));
    }

    const std::uint32_t exitBlock = newBlock("return");
    inlineFrames.push_back(InlineFrame{.subroutine = &subroutine,
                                       .exitBlock = exitBlock,
                                       .returnVariable = subroutine.returnValVar});
    const bool translated = translateStatement(subroutine.getBody());
    inlineFrames.pop_back();
    if (!translated) return std::nullopt;
    if (!currentBlockTerminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(exitBlock)));
    selectBlock(exitBlock);

    // What the call returns and what it writes back are read before the callee's bindings
    // are dropped; the outputs are assigned with the caller's bindings back in place, since
    // their targets are the caller's.
    std::optional<Value> result;
    if (subroutine.returnValVar != nullptr) {
        if (const Value* returned = localFor(*subroutine.returnValVar)) result = copyOf(*returned);
    }
    std::vector<std::pair<std::size_t, Value>> outputs;
    for (std::size_t index = 0; index < formals.size(); ++index) {
        const ast::ArgumentDirection direction = formals[index]->direction;
        if (direction == ast::ArgumentDirection::Out || direction == ast::ArgumentDirection::InOut)
            outputs.emplace_back(index, copyOf(locals.at(formals[index])));
    }
    locals = outer;

    for (const auto& [index, value] : outputs) {
        if (!assignTo(*targetOf(actuals[index]), value, false)) return std::nullopt;
    }

    if (result.has_value()) return result;
    // A task or a void function produces nothing; a placeholder keeps the callers that expect
    // a value, an expression statement among them, from having to tell two absences apart.
    return defaultValue(eir::Type::logic());
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateBitCount(std::string_view name, const ast::CallExpression& call,
                                     const ast::Expression& expression) {
    if (call.arguments().size() != 1) {
        module->reportUnsupported(expression.sourceRange.start(),
                                  std::string(name) + " with other than one argument");
        failed = true;
        return std::nullopt;
    }
    const std::optional<Value> operand = translateExpression(*call.arguments()[0]);
    if (!operand.has_value()) return std::nullopt;

    const std::optional<eir::Type> declared = module->convertType(*expression.type);
    const eir::Type resultType = declared.value_or(eir::Type::bit());

    const auto loadConstant = [&](std::uint64_t value, eir::Type type) {
        const std::uint32_t index = addConstant(eir::BitVector::fromUInt64(value, type.bitWidth()));
        const std::uint32_t reg = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(reg),
                                    eir::Operand::constant(index)));
        return Value{.reg = reg, .type = type};
    };

    if (name == "$isunknown") {
        // A reduction XOR is X exactly when some bit is X or Z, and `===` asks which.
        const std::uint32_t reduced = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::ReduceXor, eir::Operand::reg(reduced),
                                    eir::Operand::reg(operand->reg)));
        const eir::BitVector unknown(1);
        const std::uint32_t index = addConstant(unknown);
        const std::uint32_t unknownReg = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(unknownReg),
                                    eir::Operand::constant(index)));
        const std::uint32_t result = newRegister(eir::Type::logic());
        emit(eir::Instruction::make(eir::Opcode::CaseEqual, eir::Operand::reg(result),
                                    eir::Operand::reg(reduced), eir::Operand::reg(unknownReg)));
        return coerce(Value{.reg = result, .type = eir::Type::logic()}, resultType);
    }

    const eir::Type countType = eir::Type::intType();
    const std::uint32_t count = newRegister(countType);
    emit(eir::Instruction::make(eir::Opcode::CountOnes, eir::Operand::reg(count),
                                eir::Operand::reg(operand->reg)));
    const Value counted{.reg = count, .type = countType};

    if (name == "$countones") return coerce(counted, resultType);

    // `$onehot` is exactly one bit set and `$onehot0` at most one; the count is two-state, so
    // the comparison never yields X.
    const Value one = loadConstant(1, countType);
    const Value matched =
        compare(name == "$onehot" ? eir::Opcode::Equal : eir::Opcode::LessEqual, counted, one);
    return coerce(matched, resultType);
}

std::optional<ProcessTranslator::Value>
ProcessTranslator::translateAssignment(const ast::Expression& expression) {
    const auto& assignment = expression.as<ast::AssignmentExpression>();

    // An intra-assignment timing control evaluates the right-hand side now and assigns it
    // later (IEEE 1800 section 9.4.5). A blocking one is a wait between the two, with the
    // target evaluated after it. A nonblocking one with a delay schedules the update that much
    // later and carries on, with the target evaluated now.
    const ast::TimingControl* timing = assignment.timingControl;
    if (timing != nullptr) {
        const bool delayed = timing->kind == ast::TimingControlKind::Delay;
        if (assignment.isCompound() || (assignment.isNonBlocking() && !delayed)) {
            module->reportUnsupported(expression.sourceRange.start(),
                                      assignment.isCompound()
                                          ? "a timing control on a compound assignment"
                                          : "an event control on a nonblocking assignment, "
                                            "such as `a <= @(posedge clk) b`");
            failed = true;
            return std::nullopt;
        }

        const std::optional<Value> value = translateExpression(assignment.right());
        if (!value.has_value()) return std::nullopt;

        if (!assignment.isNonBlocking()) {
            if (!translateTimingControl(*timing)) return std::nullopt;
            if (!assignTo(assignment.left(), *value, false)) return std::nullopt;
            return value;
        }

        const std::optional<Value> ticks = translateDelay(timing->as<ast::DelayControl>().expr);
        if (!ticks.has_value()) return std::nullopt;
        storeDelay = ticks->reg;
        const bool assigned = assignTo(assignment.left(), *value, true);
        storeDelay.reset();
        if (!assigned) return std::nullopt;
        return value;
    }

    // A compound assignment is already rewritten by slang: `a += b` becomes
    // `a = <lvalue> + b`, where `<lvalue>` is an LValueReference standing for the left-hand
    // side's *current* value. The reference exists so that the target is evaluated exactly
    // once, so it is read once here and bound for the right-hand side to pick up. Applying
    // `assignment.op` again on top of that would double the operation.
    std::optional<Value> savedReference;
    if (assignment.isCompound()) {
        const std::optional<Value> existing = translateExpression(assignment.left());
        if (!existing.has_value()) return std::nullopt;

        savedReference = lvalueReference;
        lvalueReference = existing;
    }

    const std::optional<Value> value = translateExpression(assignment.right());

    if (assignment.isCompound()) lvalueReference = savedReference;

    if (!value.has_value()) return std::nullopt;

    if (!assignTo(assignment.left(), *value, assignment.isNonBlocking())) return std::nullopt;

    return value;
}

bool ProcessTranslator::assignTo(const ast::Expression& target, const Value& value,
                                 bool nonBlocking) {
    // Assigning one event to another makes them one event (IEEE 1800 section 15.5.5).
    if (target.type->isEvent()) {
        module->reportUnsupported(target.sourceRange.start(), "an assignment to an event");
        failed = true;
        return false;
    }
    switch (target.kind) {
    case ast::ExpressionKind::NamedValue:
    case ast::ExpressionKind::HierarchicalValue: {
        if (const Value* local = localFor(target.as<ast::ValueExpressionBase>().symbol)) {
            if (refuseDelayedWrite(target)) return false;
            const Value stored = coerceState(coerce(value, local->type), local->type);
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(local->reg),
                                        eir::Operand::reg(stored.reg)));
            return true;
        }

        const std::optional<std::uint32_t> objectIndex =
            module->objectFor(target.as<ast::ValueExpressionBase>().symbol);
        if (!objectIndex.has_value()) {
            failed = true;
            return false;
        }

        const eir::Type objectType = module->definition().objects[*objectIndex].type;
        const Value widened = coerce(value, objectType);
        const Value stored = coerceState(widened, objectType);

        noteWholeWrite(*objectIndex);
        return emitWholeStore(*objectIndex, stored.reg, nonBlocking);
    }

    case ast::ExpressionKind::ElementSelect:
    case ast::ExpressionKind::RangeSelect:
    case ast::ExpressionKind::MemberAccess: {
        const std::optional<Location> location = locate(target);
        if (!location.has_value()) return false;
        return writeLocation(target, *location, value, nonBlocking);
    }

    case ast::ExpressionKind::Streaming: {
        // The stream is taken from the value's most significant end, as many bits as it holds
        // (IEEE 1800 section 11.4.14.3), its slices put back in order for `<<`, and then split
        // across the operands as a concatenation's target splits it.
        const auto& streaming = target.as<ast::StreamingConcatenationExpression>();
        const std::uint64_t width = streaming.getBitstreamWidth();
        if (!streaming.isFixedSize() || width == 0 || width > value.type.bitWidth()) {
            module->reportUnsupported(
                target.sourceRange.start(),
                streaming.isFixedSize()
                    ? std::format("a streaming concatenation target of {} bits from a value of {}",
                                  width, value.type.bitWidth())
                    : std::string("a streaming concatenation target of no fixed size"));
            failed = true;
            return false;
        }
        const auto bits = static_cast<std::uint32_t>(width);
        const Value raw =
            coerce(value, eir::Type::bits(value.type.bitWidth(), false, value.type.isFourState()));
        Value stream = bitsOf(raw, raw.type.bitWidth() - bits,
                              eir::Type::bits(bits, false, raw.type.isFourState()));
        if (streaming.getSliceSize() != 0)
            stream = reverseSlices(stream, streaming.getSliceSize(), /*fromTop=*/true);

        std::uint32_t offset = bits;
        for (const ast::StreamingConcatenationExpression::StreamExpression& operand :
             streaming.streams()) {
            if (operand.withExpr != nullptr) {
                module->reportUnsupported(operand.withExpr->sourceRange.start(),
                                          "a streaming concatenation with a `with` clause");
                failed = true;
                return false;
            }
            if (operand.operand->kind == ast::ExpressionKind::Streaming) {
                // A stream inside a stream takes its bits and orders them itself. Its type is
                // void, so its width is its stream's.
                const auto innerBits = static_cast<std::uint32_t>(
                    operand.operand->as<ast::StreamingConcatenationExpression>()
                        .getBitstreamWidth());
                offset -= innerBits;
                const eir::Type inner =
                    eir::Type::bits(innerBits, false, stream.type.isFourState());
                if (!assignTo(*operand.operand, bitsOf(stream, offset, inner), nonBlocking))
                    return false;
                continue;
            }
            const std::optional<eir::Type> pieceType = module->convertType(*operand.operand->type);
            if (!pieceType.has_value() || pieceType->isReal()) {
                module->reportUnsupported(operand.operand->sourceRange.start(),
                                          std::format("a streaming concatenation target of type {}",
                                                      operand.operand->type->toString()));
                failed = true;
                return false;
            }
            offset -= pieceType->bitWidth();
            if (!assignTo(*operand.operand, bitsOf(stream, offset, *pieceType), nonBlocking))
                return false;
        }
        return true;
    }

    case ast::ExpressionKind::Concatenation: {
        // `{a, b} = value` splits the value across the operands, most significant
        // first. Each piece is extracted and then assigned by the same rules, so a
        // concatenation of part selects works without a special case.
        const auto& concatenation = target.as<ast::ConcatenationExpression>();
        std::uint32_t offset = value.type.bitWidth();

        for (const ast::Expression* operand : concatenation.operands()) {
            const std::optional<eir::Type> pieceType = module->convertType(*operand->type);
            if (!pieceType.has_value()) {
                module->reportUnsupported(
                    operand->sourceRange.start(),
                    std::format("a concatenation target of type {}", operand->type->toString()));
                failed = true;
                return false;
            }
            if (pieceType->bitWidth() > offset) {
                module->reportUnsupported(
                    target.sourceRange.start(),
                    std::format("a concatenation target wider than its value of {} bits",
                                value.type.bitWidth()));
                failed = true;
                return false;
            }
            offset -= pieceType->bitWidth();

            const std::uint32_t offsetConstant =
                addConstant(eir::BitVector::fromUInt64(offset, 32));
            const std::uint32_t offsetRegister = newRegister(eir::Type::bits(32, false, false));
            emit(eir::Instruction::make(eir::Opcode::LoadConstant,
                                        eir::Operand::reg(offsetRegister),
                                        eir::Operand::constant(offsetConstant)));

            const std::uint32_t piece = newRegister(*pieceType);
            emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(piece),
                                        eir::Operand::reg(value.reg),
                                        eir::Operand::reg(offsetRegister)));

            if (!assignTo(*operand, Value{.reg = piece, .type = *pieceType}, nonBlocking))
                return false;
        }
        return true;
    }

    default: break;
    }

    module->reportUnsupported(target.sourceRange.start(),
                              "a " + kindName(toString(target.kind))
                                  + " expression as an assignment target");
    failed = true;
    return false;
}

bool ProcessTranslator::translateReadMem(std::string_view name, const ast::CallExpression& call) {
    const slang::SourceLocation where = call.sourceRange.start();
    const auto refuse = [&](std::string_view what) {
        module->reportUnsupported(where, std::format("{} into {}", name, what));
        failed = true;
        return false;
    };

    const std::span<const ast::Expression* const> arguments = call.arguments();
    if (arguments.size() < 2) return refuse("nothing");

    // The memory is written whole, so it has to be one: a whole one-dimensional array. slang
    // makes an output argument an assignment to it.
    const ast::Expression* target = arguments[1];
    if (target->kind == ast::ExpressionKind::Assignment)
        target = &target->as<ast::AssignmentExpression>().left();
    while (target->kind == ast::ExpressionKind::Conversion)
        target = &target->as<ast::ConversionExpression>().operand();
    if (target->kind != ast::ExpressionKind::NamedValue
        && target->kind != ast::ExpressionKind::HierarchicalValue)
        return refuse("anything but a whole memory");
    const std::optional<std::uint32_t> objectIndex =
        module->objectFor(target->as<ast::ValueExpressionBase>().symbol);
    if (!objectIndex.has_value()) {
        failed = true;
        return false;
    }
    if (module->definition().objects[*objectIndex].unpackedDimensions.size() != 1)
        return refuse("a memory of other than one unpacked dimension");

    eir::SysTaskCall descriptor;
    descriptor.kind =
        name == "$readmemh" ? eir::SysTaskKind::ReadMemHex : eir::SysTaskKind::ReadMemBinary;
    descriptor.location = module->convertLocation(where);
    descriptor.objectIndex = *objectIndex;

    for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (index == 1) continue;
        // The file name is a literal, which slang converts to `string`; its characters are
        // what the runtime reads.
        const ast::StringLiteral* literal = index == 0 ? stringLiteralOf(*arguments[0]) : nullptr;
        const std::optional<Value> value =
            translateExpression(literal != nullptr ? *literal : *arguments[index]);
        if (!value.has_value()) return false;
        descriptor.arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
    }

    noteWholeWrite(*objectIndex);
    const std::uint32_t index = addSysCall(std::move(descriptor));
    emit(eir::Instruction::make(eir::Opcode::SysTask, {}, eir::Operand::sysCall(index)));
    return true;
}

bool ProcessTranslator::translateSystemTask(const ast::Expression& expressionNode) {
    const auto& call = expressionNode.as<ast::CallExpression>();
    const std::string_view name = call.getSubroutineName();

    if (name == "$readmemh" || name == "$readmemb") return translateReadMem(name, call);

    eir::SysTaskKind kind = eir::SysTaskKind::Display;
    bool skipFirstArgument = false;
    bool ignoreArguments = false;
    // A file task's first argument is the descriptor, a value even when a format follows.
    bool descriptorFirst = false;

    if (name == "$display" || name == "$displayb" || name == "$displayo" || name == "$displayh") {
        kind = eir::SysTaskKind::Display;
    } else if (name == "$write" || name == "$writeb" || name == "$writeo" || name == "$writeh") {
        kind = eir::SysTaskKind::Write;
    } else if (name == "$fdisplay" || name == "$fdisplayb" || name == "$fdisplayo"
               || name == "$fdisplayh") {
        kind = eir::SysTaskKind::FileDisplay;
        descriptorFirst = true;
    } else if (name == "$fwrite" || name == "$fwriteb" || name == "$fwriteo"
               || name == "$fwriteh") {
        kind = eir::SysTaskKind::FileWrite;
        descriptorFirst = true;
    } else if (name == "$fclose") {
        kind = eir::SysTaskKind::FileClose;
        descriptorFirst = true;
    } else if (name == "$fflush") {
        kind = eir::SysTaskKind::FileFlush;
        descriptorFirst = true;
    } else if (name == "$finish" || name == "$stop") {
        // `$stop` would return control to an interactive prompt, and there is none. Treating
        // it as `$finish` ends the run instead of ignoring it, which is the safer of the two
        // wrong answers.
        kind = eir::SysTaskKind::Finish;
        ignoreArguments = true;
    } else if (name == "$fatal") {
        kind = eir::SysTaskKind::Fatal;
        // `$fatal`'s first argument is the finish code, not part of the message.
        skipFirstArgument =
            !call.arguments().empty() && stringLiteralOf(*call.arguments()[0]) == nullptr;
    } else if (name == "$error") {
        kind = eir::SysTaskKind::Error;
    } else if (name == "$warning") {
        kind = eir::SysTaskKind::Warning;
    } else if (name == "$info") {
        kind = eir::SysTaskKind::Info;
    } else if (name == "$dumpfile") {
        kind = eir::SysTaskKind::DumpFile;
    } else if (name == "$dumpvars") {
        kind = eir::SysTaskKind::DumpVars;
        ignoreArguments = true;
    } else if (name == "$dumpon" || name == "$dumpoff" || name == "$dumpall" || name == "$dumplimit"
               || name == "$dumpflush") {
        // Accepted and ignored: they control a dump this writer does not pause or split,
        // and failing a design over them would be worse than doing nothing.
        return true;
    } else {
        module->reportUnsupported(expressionNode.sourceRange.start(),
                                  std::string("the system task ") + std::string(name));
        failed = true;
        return false;
    }

    eir::SysTaskCall descriptor;
    descriptor.kind = kind;
    descriptor.location = module->convertLocation(expressionNode.sourceRange.start());

    std::span<const ast::Expression* const> arguments = call.arguments();
    if (skipFirstArgument && !arguments.empty()) arguments = arguments.subspan(1);

    if (!ignoreArguments) {
        bool first = true;
        if (descriptorFirst && !arguments.empty()) {
            const std::optional<Value> value = translateExpression(*arguments.front());
            if (!value.has_value()) return false;
            descriptor.arguments.push_back(
                eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
            arguments = arguments.subspan(1);
        }
        for (const ast::Expression* argument : arguments) {
            if (const ast::StringLiteral* literal = stringLiteralOf(*argument);
                first && literal != nullptr) {
                descriptor.formatIndex = addString(std::string(literal->getValue()));
                first = false;
                continue;
            }
            first = false;

            const std::optional<Value> value = translateExpression(*argument);
            if (!value.has_value()) return false;

            descriptor.arguments.push_back(
                eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
        }
    } else if (!arguments.empty() && stringLiteralOf(*arguments[0]) != nullptr) {
        descriptor.formatIndex = addString(std::string(stringLiteralOf(*arguments[0])->getValue()));
    }

    const std::uint32_t index = addSysCall(std::move(descriptor));
    emit(eir::Instruction::make(eir::Opcode::SysTask, {}, eir::Operand::sysCall(index)));
    return true;
}

std::optional<std::int64_t> ProcessTranslator::constantValueOf(const ast::Expression& expression) {
    if (expression.kind == ast::ExpressionKind::Conversion)
        return constantValueOf(expression.as<ast::ConversionExpression>().operand());

    if (expression.kind == ast::ExpressionKind::IntegerLiteral)
        return expression.as<ast::IntegerLiteral>().getValue().as<std::int64_t>();

    if (expression.kind == ast::ExpressionKind::NamedValue) {
        const slang::ConstantValue* value =
            constantOf(expression.as<ast::ValueExpressionBase>().symbol);
        if (value != nullptr && value->isInteger()) return value->integer().as<std::int64_t>();
    }

    if (const slang::ConstantValue* constant = expression.getConstant();
        constant != nullptr && constant->isInteger()) {
        return constant->integer().as<std::int64_t>();
    }

    return std::nullopt;
}

} // namespace enzan::frontend::sv

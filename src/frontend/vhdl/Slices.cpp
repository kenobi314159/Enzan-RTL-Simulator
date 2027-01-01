// SPDX-License-Identifier: GPL-3.0-or-later
//
// Slices whose length only the run knows, `q(n - 1 downto 0) <= d(n + 7 downto 8)`.
//
// A register of EIR has a width fixed before the run, so such a slice is held in a register as wide
// as what it goes to, its elements from bit 0 up and nothing above them, with the number of its
// bits in a register beside it (`MovingValue`). An assignment shifts it into place. A slice whose
// bounds move but whose length does not is an ordinary part at an offset (`slidingSlice`), and a
// string's slice is a string of the kernel's (Strings.cpp).

#include "frontend/vhdl/BodyTranslator.h"
#include "frontend/vhdl/Types.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace enzan::frontend::vhdl {

namespace {

const eir::Type Count = eir::Type::bits(64, true, false);

/// The name of a reduction operator as a declaration spells it, or an empty string.
std::string_view reductionOperator(tree_t declaration) {
    std::string_view name = istr(tree_ident(declaration));
    if (name.size() < 2 || name.front() != '"') return {};
    name = name.substr(1, name.size() - 2);
    for (const std::string_view reduction : {"and", "or", "nand", "nor", "xor", "xnor"})
        if (name == reduction) return reduction;
    return {};
}

/// How many elements a digit of the string `declaration`, a function of a vector, makes stands
/// for: 4 for std_logic_1164's `to_hstring` and numeric_std's, 1 for `to_string`.
std::optional<unsigned> digitWidth(tree_t declaration) {
    switch (tree_subkind(declaration)) {
    case S_TO_STRING: return 1;
    case S_TO_OSTRING_BITVEC: return 3;
    case S_TO_HSTRING_BITVEC: return 4;
    default: break;
    }
    // Not fixed_pkg's or float_pkg's, whose text has a point in it.
    if (!tree_has_ident2(declaration)) return std::nullopt;
    const std::string_view full = istr(tree_ident2(declaration));
    if (!full.starts_with("IEEE.STD_LOGIC_1164.") && !full.starts_with("IEEE.NUMERIC_"))
        return std::nullopt;
    const std::string_view name = istr(tree_ident(declaration));
    if (name == "TO_OSTRING") return 3;
    if (name == "TO_HSTRING") return 4;
    return std::nullopt;
}

/// Whether the digits of `type` are filled with its sign, as numeric_std's of a `signed` are.
bool isSigned(type_t type) {
    type_t base = type_base_recur(type);
    if (!type_has_ident(base)) return false;
    const std::string_view name = istr(type_ident(base));
    return name == "IEEE.NUMERIC_STD.UNRESOLVED_SIGNED" || name == "IEEE.NUMERIC_STD.SIGNED";
}

/// The position of the character literal `literal`, `'0'` say, in the enumeration `type`.
std::optional<unsigned> literalPosition(type_t type, std::string_view literal) {
    type_t base = type_base_recur(type);
    if (!type_is_enum(base)) return std::nullopt;
    for (unsigned index = 0; index < type_enum_literals(base); ++index)
        if (istr(tree_ident(type_enum_literal(base, index))) == literal) return index;
    return std::nullopt;
}

} // namespace

std::vector<tree_t> BodyTranslator::concatenated(tree_t expression) {
    std::vector<tree_t> operands;
    if (tree_kind(expression) == T_FCALL && tree_has_ref(expression) && tree_params(expression) == 2
        && tree_subkind(tree_ref(expression)) == S_CONCAT) {
        operands = {tree_value(tree_param(expression, 0)), tree_value(tree_param(expression, 1))};
    } else if (tree_kind(expression) == T_AGGREGATE) {
        for (unsigned index = 0; index < tree_assocs(expression); ++index) {
            tree_t association = tree_assoc(expression, index);
            if (tree_subkind(association) != A_POS && tree_subkind(association) != A_CONCAT)
                return {};
            operands.push_back(tree_value(association));
        }
    }
    return operands;
}

BodyTranslator::Value BodyTranslator::binary(eir::Opcode opcode, const Value& left,
                                             const Value& right, eir::Type type) {
    const Value result{.reg = newRegister(type), .type = type, .vhdlType = nullptr};
    emit(eir::Instruction::make(opcode, eir::Operand::reg(result.reg), eir::Operand::reg(left.reg),
                                eir::Operand::reg(right.reg)));
    return result;
}

std::optional<BodyTranslator::MovingSlice> BodyTranslator::movingSlice(tree_t range,
                                                                       const Layout& layout) {
    const auto kind = static_cast<range_kind_t>(tree_subkind(range));
    if ((kind != RANGE_TO && kind != RANGE_DOWNTO)
        || (kind == RANGE_TO) != layout.index.ascending) {
        fail(range, "a slice whose bounds are not static and run the other way than its array's");
        return std::nullopt;
    }
    const std::optional<Value> left = expression(tree_left(range));
    const std::optional<Value> right = expression(tree_right(range));
    if (!left || !right) return std::nullopt;
    Value first = resize(*left, 64);
    Value last = resize(*right, 64);
    first.type = Count;
    last.type = Count;

    // A null slice, which may lie anywhere, has no elements; the bounds of any other are checked
    // against the array's (IEEE 1076 section 8.5).
    const bool ascending = layout.index.ascending;
    const Value span = ascending ? binary(eir::Opcode::Subtract, last, first, Count)
                                 : binary(eir::Opcode::Subtract, first, last, Count);
    const Value zero = constant(0, Count, nullptr);
    const Value elementBits = constant(layout.elementBits, Count, nullptr);
    const Value bits{.reg = newRegister(Count), .type = Count, .vhdlType = nullptr};
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(bits.reg),
                                eir::Operand::reg(zero.reg)));
    const std::uint32_t some = newBlock("slice-elements");
    const std::uint32_t join = newBlock("slice-bounds");
    const std::uint32_t any = compare(eir::Opcode::LessEqual, zero, span);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(any),
                                eir::Operand::block(some), eir::Operand::block(join)));
    selectBlock(some);
    const std::string message =
        std::format("index %0d is outside the bounds {} {} {}", layout.index.left,
                    ascending ? "to" : "downto", layout.index.right);
    checkWithin(first, layout.index, range, message);
    checkWithin(last, layout.index, range, message);
    const Value length = binary(eir::Opcode::Add, span, constant(1, Count, nullptr), Count);
    const Value counted = binary(eir::Opcode::Multiply, length, elementBits, Count);
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(bits.reg),
                                eir::Operand::reg(counted.reg)));
    jump(join);
    selectBlock(join);

    // Whichever way the array runs, the slice's right element is in its lowest bits, at the
    // offset that element would have in the whole.
    const Value lowest = constant(layout.index.right, Count, nullptr);
    const Value distance = ascending ? binary(eir::Opcode::Subtract, lowest, last, Count)
                                     : binary(eir::Opcode::Subtract, last, lowest, Count);
    return MovingSlice{.lowBit = binary(eir::Opcode::Multiply, distance, elementBits, Count),
                       .bits = bits};
}

bool BodyTranslator::isMovingSlice(tree_t name) const {
    if (tree_kind(name) != T_ARRAY_SLICE) return false;
    tree_t range = tree_range(name, 0);
    const bool ascending = tree_subkind(range) == RANGE_TO;
    if ((!ascending && tree_subkind(range) != RANGE_DOWNTO) || folder().range(range)) return false;
    // One that is null wherever it lies has nothing an ordinary part would hold.
    const std::optional<std::int64_t> span =
        ascending ? folder().difference(tree_right(range), tree_left(range))
                  : folder().difference(tree_left(range), tree_right(range));
    return !span || *span < 0;
}

bool BodyTranslator::hasMovingLength(tree_t expression) const {
    switch (tree_kind(expression)) {
    case T_ARRAY_SLICE: return isMovingSlice(expression);
    case T_QUALIFIED:
    case T_TYPE_CONV: return hasMovingLength(tree_value(expression));
    case T_AGGREGATE:
    case T_FCALL:
        return std::ranges::any_of(concatenated(expression),
                                   [this](tree_t operand) { return hasMovingLength(operand); });
    default: return false;
    }
}

BodyTranslator::Value BodyTranslator::lowOnes(const Value& count, eir::Type wide) {
    const Value ones = constantArray(eir::BitVector::filled(wide.bitWidth(), eir::Logic::One),
                                     Layout{.storage = wide}, nullptr);
    const Value above = binary(eir::Opcode::ShiftLeft, ones, count, wide);
    return binary(eir::Opcode::Xor, ones, above, wide);
}

std::optional<BodyTranslator::MovingValue>
BodyTranslator::movingValue(tree_t expression, std::uint32_t width, const Layout* element) {
    const eir::Type wide = eir::Type::bits(width, false, false);
    if (!hasMovingLength(expression)) {
        const std::optional<Value> value = this->expression(expression, element);
        if (!value) return std::nullopt;
        const std::uint32_t bits = value->layout.isNull() ? 0 : value->type.bitWidth();
        Value aligned = resize(*value, width);
        if (bits == 0)
            aligned = constantArray(eir::BitVector::filled(width, eir::Logic::Zero),
                                    Layout{.storage = wide}, nullptr);
        return MovingValue{.aligned = aligned, .bits = constant(bits, Count, nullptr)};
    }

    switch (tree_kind(expression)) {
    case T_QUALIFIED:
    case T_TYPE_CONV: return movingValue(tree_value(expression), width);
    case T_AGGREGATE:
    case T_FCALL: {
        // Each operand is an array of the result's type or a single element of it.
        type_t elementType = type_elem(tree_type(expression));
        const std::optional<Layout> one = layoutFor(elementType);
        std::optional<MovingValue> joined;
        for (tree_t operand : concatenated(expression)) {
            const bool single = one && type_eq(tree_type(operand), elementType);
            const std::optional<MovingValue> next =
                movingValue(operand, width, single ? &*one : nullptr);
            if (!next) return std::nullopt;
            if (!joined) {
                joined = next;
                continue;
            }
            const Value raised = binary(eir::Opcode::ShiftLeft, joined->aligned, next->bits, wide);
            joined = MovingValue{.aligned = binary(eir::Opcode::Or, raised, next->aligned, wide),
                                 .bits = binary(eir::Opcode::Add, joined->bits, next->bits, Count)};
        }
        return joined;
    }
    default: break;
    }

    const std::optional<Value> whole = this->expression(tree_value(expression));
    if (!whole) return std::nullopt;
    if (!whole->layout.isArray() || !whole->layout.inner.empty()) {
        fail(expression, "a slice whose bounds are not static of this");
        return std::nullopt;
    }
    const std::optional<MovingSlice> from = movingSlice(tree_range(expression, 0), whole->layout);
    if (!from) return std::nullopt;
    const Value shifted = binary(eir::Opcode::ShiftRightLogical, *whole, from->lowBit, whole->type);
    const Value kept =
        binary(eir::Opcode::And, shifted, lowOnes(from->bits, whole->type), whole->type);
    return MovingValue{.aligned = resize(kept, width), .bits = from->bits};
}

std::optional<BodyTranslator::MovingValue>
BodyTranslator::movingSource(tree_t valueTree, const Layout& layout, const MovingSlice& target) {
    const std::optional<Layout> element = elementLayout(layout, folder());
    if (!element) {
        fail(valueTree, "a slice whose bounds are not static of these elements");
        return std::nullopt;
    }
    const std::uint32_t width = layout.storage.bitWidth();
    if (tree_kind(valueTree) != T_AGGREGATE || tree_assocs(valueTree) != 1
        || tree_subkind(tree_assoc(valueTree, 0)) != A_OTHERS)
        return movingValue(valueTree, width);

    const std::optional<Value> one = expression(tree_value(tree_assoc(valueTree, 0)), &*element);
    if (!one) return std::nullopt;
    const Value each = resize(*one, layout.elementBits);
    const Value filled =
        constantArray(eir::BitVector::filled(width, eir::Logic::Zero), layout, nullptr);
    for (std::uint32_t at = 0; at + layout.elementBits <= width; at += layout.elementBits) {
        emit(eir::Instruction::make(
            eir::Opcode::SplicePart, eir::Operand::reg(filled.reg), eir::Operand::reg(each.reg),
            eir::Operand::reg(constant(at, eir::Type::bits(32, false, false), nullptr).reg)));
    }
    return MovingValue{.aligned = filled, .bits = target.bits};
}

void BodyTranslator::checkMovingLength(tree_t where, const MovingValue& value,
                                       const MovingSlice& target) {
    if (value.bits.reg == target.bits.reg) return;
    const std::uint32_t wrong = newBlock("slice-length-differs");
    const std::uint32_t join = newBlock("slice-length-fits");
    const std::uint32_t same = compare(eir::Opcode::Equal, value.bits, target.bits);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(same),
                                eir::Operand::block(join), eir::Operand::block(wrong)));
    selectBlock(wrong);
    failAtRun(where, "a value of another length is assigned to the slice");
    jump(join);
    selectBlock(join);
}

bool BodyTranslator::movingSliceAssignment(tree_t statement) {
    tree_t name = tree_target(statement);
    const std::optional<Place> outer = place(tree_value(name));
    if (!outer) return false;
    if (outer->empty || !outer->isVariable || !outer->layout.isArray()
        || !outer->layout.inner.empty())
        return fail(name, "a slice whose bounds are not static of anything but a variable of one "
                          "dimension");
    const Layout& layout = outer->layout;
    const std::optional<MovingSlice> to = movingSlice(tree_range(name, 0), layout);
    if (!to) return false;
    const std::optional<MovingValue> value = movingSource(tree_value(statement), layout, *to);
    if (!value) return false;
    checkMovingLength(statement, *value, *to);

    // `target = (target & ~mask) | (value << low & mask)`, the mask `bits` ones from `low` up; a
    // null slice's mask is empty.
    const eir::Type wide = layout.storage;
    const Value mask = binary(eir::Opcode::ShiftLeft, lowOnes(to->bits, wide), to->lowBit, wide);
    const Value placed = binary(eir::Opcode::ShiftLeft, value->aligned, to->lowBit, wide);
    const Value before = read(*outer, nullptr);
    // What the mask covers of the two, exchanged: `before ^ ((before ^ placed) & mask)`.
    const Value differing =
        binary(eir::Opcode::And, binary(eir::Opcode::Xor, before, placed, wide), mask, wide);
    assignVariable(*outer, binary(eir::Opcode::Xor, before, differing, wide));
    return true;
}

bool BodyTranslator::movingSignalAssignment(tree_t statement) {
    tree_t name = tree_target(statement);
    const std::optional<Place> outer = place(tree_value(name));
    if (!outer) return false;
    if (outer->isVariable)
        return fail(name, "assigning a signal that is not declared by the architecture");
    if (outer->empty || !outer->layout.isArray() || !outer->layout.inner.empty())
        return fail(name, "a slice whose bounds are not static of this signal");
    const Layout& layout = outer->layout;
    const std::optional<Layout> element = elementLayout(layout, folder());
    if (!element) return fail(name, "a slice whose bounds are not static of these elements");
    const unsigned count = tree_waveforms(statement);
    if (count == 0) return fail(statement, "an assignment with no waveform");
    const std::optional<bool> inertial = isInertial(statement);
    if (!inertial) return false;
    const std::optional<MovingSlice> to = movingSlice(tree_range(name, 0), layout);
    if (!to) return false;

    // Every element of the slice is a target of its own, driven with its part of each transaction.
    struct Transaction {
        Value aligned;
        std::optional<Value> after;
    };

    std::vector<Transaction> transactions;
    for (unsigned index = 0; index < count; ++index) {
        tree_t waveform = tree_waveform(statement, index);
        if (!tree_has_value(waveform)) return fail(waveform, "a null transaction");
        const std::optional<MovingValue> value = movingSource(tree_value(waveform), layout, *to);
        if (!value) return false;
        checkMovingLength(waveform, *value, *to);
        std::optional<Value> after;
        if (tree_has_delay(waveform)) {
            after = delay(tree_delay(waveform));
            if (!after) return false;
        }
        transactions.push_back(Transaction{.aligned = value->aligned, .after = after});
    }

    const Value at{.reg = newRegister(Count), .type = Count, .vhdlType = nullptr};
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(at.reg),
                                eir::Operand::reg(constant(0, Count, nullptr).reg)));
    const std::uint32_t head = newBlock("slice-head");
    const std::uint32_t body = newBlock("slice-element");
    const std::uint32_t exit = newBlock("slice-done");
    jump(head);
    selectBlock(head);
    const std::uint32_t more = compare(eir::Opcode::LessThan, at, to->bits);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(more),
                                eir::Operand::block(body), eir::Operand::block(exit)));
    selectBlock(body);
    const Offset within = sum(
        Offset{.staticOffset = outer->offset ? 0 : outer->staticOffset, .dynamic = outer->offset},
        Offset{.staticOffset = 0, .dynamic = binary(eir::Opcode::Add, to->lowBit, at, Count)});
    Place target = *outer;
    target.layout = *element;
    target.whole = false;
    target.staticOffset = 0;
    target.offset = within.dynamic;
    for (std::size_t index = 0; index < transactions.size(); ++index) {
        const Transaction& transaction = transactions[index];
        const Value piece = binary(eir::Opcode::PartSelect, transaction.aligned, at,
                                   eir::Type::bits(layout.elementBits, false, false));
        driveTarget(target, piece, transaction.after, *inertial && index == 0);
    }
    const Value next =
        binary(eir::Opcode::Add, at, constant(layout.elementBits, Count, nullptr), Count);
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(at.reg),
                                eir::Operand::reg(next.reg)));
    jump(head);
    selectBlock(exit);

    // The process drives every element the slice may name, which is the array's own.
    noteWrite(*outer);
    return true;
}

std::optional<Layout> BodyTranslator::slicedArray(tree_t operand) {
    tree_t slice = operand;
    while (tree_kind(slice) == T_QUALIFIED || tree_kind(slice) == T_TYPE_CONV)
        slice = tree_value(slice);
    if (tree_kind(slice) != T_ARRAY_SLICE) return std::nullopt;
    if (const std::optional<Folder::Range> bounds = folder().boundsOf(tree_value(slice)))
        return arrayLayout(*bounds, type_elem(tree_type(operand)), folder());
    if (!designatesStorage(tree_value(slice))) return std::nullopt;
    const std::optional<Place> whole = place(tree_value(slice));
    return whole ? std::optional(whole->layout) : std::nullopt;
}

std::optional<BodyTranslator::Value> BodyTranslator::movingReduction(tree_t call, tree_t operand) {
    tree_t declaration = tree_ref(call);
    const std::string_view name = reductionOperator(declaration);
    const bool conjunction = name == "and" || name == "nand";
    type_t elementType = type_elem(tree_type(operand));
    const std::optional<unsigned> neutral =
        literalPosition(elementType, conjunction ? "'1'" : "'0'");
    const std::optional<Layout> array = slicedArray(operand);
    if (!neutral || !array || !array->isArray()) {
        fail(operand, "a reduction of a value of this length");
        return std::nullopt;
    }
    const std::uint32_t width = array->storage.bitWidth();
    const std::optional<MovingValue> value = movingValue(operand, width);
    if (!value) return std::nullopt;

    eir::BitVector filler = eir::BitVector::filled(width, eir::Logic::Zero);
    for (std::uint32_t bit = 0; bit < width; ++bit) {
        if (((*neutral >> (bit % array->elementBits)) & 1U) != 0) filler.set(bit, eir::Logic::One);
    }
    const eir::Type wide = array->storage;
    const Value above =
        binary(eir::Opcode::ShiftLeft, constantArray(filler, *array, nullptr), value->bits, wide);
    Value filled = binary(eir::Opcode::Or, value->aligned, above, wide);
    filled.layout = *array;
    filled.vhdlType = tree_type(operand);
    standingFor.insert_or_assign(operand, filled);
    std::optional<Value> result = this->call(call);
    standingFor.erase(operand);
    return result;
}

std::optional<unsigned> BodyTranslator::movingDigits(tree_t call) const {
    if (tree_kind(call) != T_FCALL || !tree_has_ref(call) || tree_params(call) != 1)
        return std::nullopt;
    tree_t operand = tree_value(tree_param(call, 0));
    if (standingFor.contains(operand) || !hasMovingLength(operand)) return std::nullopt;
    return digitWidth(tree_ref(call));
}

std::optional<BodyTranslator::Value>
BodyTranslator::movingDigitsToScratch(tree_t call, tree_t operand, unsigned digit) {
    // The text of the whole array the slice is of, its elements in the lowest positions and zeros
    // above them, ends in the slice's own; which is as many of its last digits as hold the slice.
    type_t elementType = type_elem(tree_type(operand));
    const std::optional<Layout> array = slicedArray(operand);
    const std::optional<unsigned> zero = literalPosition(elementType, "'0'");
    const std::optional<unsigned> open = literalPosition(elementType, "'Z'");
    if (!array || !array->isArray() || !array->inner.empty() || array->elementBits != 8 || !zero) {
        fail(operand, "the digits of a value of this length");
        return std::nullopt;
    }
    const std::int64_t digits = (array->index.length() + digit - 1) / digit;
    const std::optional<Layout> padded =
        arrayLayout(Folder::Range{.left = (digits * digit) - 1, .right = 0, .ascending = false},
                    elementType, folder());
    if (!padded) return std::nullopt;
    const eir::Type wide = padded->storage;
    const std::optional<MovingValue> value = movingValue(operand, wide.bitWidth());
    if (!value) return std::nullopt;

    // A first digit of fewer elements is filled with zeros, or with 'Z' after a leading one, as
    // std_logic_1164 fills it; or, of a `signed`, with the leading element, as numeric_std does.
    const auto filled = [&](unsigned position) {
        eir::BitVector bits = eir::BitVector::filled(wide.bitWidth(), eir::Logic::Zero);
        for (std::uint32_t bit = 0; bit < wide.bitWidth(); ++bit)
            if (((position >> (bit % 8)) & 1U) != 0) bits.set(bit, eir::Logic::One);
        return constantArray(bits, *padded, nullptr);
    };
    const auto leadingElement = [&] {
        const eir::Type one = eir::Type::bits(8, false, false);
        const Value first =
            binary(eir::Opcode::Subtract, value->bits, constant(8, Count, nullptr), Count);
        const Value leading{.reg = newRegister(one), .type = one, .vhdlType = nullptr};
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(leading.reg),
                                    eir::Operand::reg(value->aligned.reg),
                                    eir::Operand::reg(first.reg)));
        return leading;
    };
    Value filler = filled(*zero);
    if (digit != 1 && isSigned(tree_type(operand))) {
        // The element in every place, twice as many of them at each step.
        filler = resize(leadingElement(), wide.bitWidth());
        for (std::uint32_t width = 8; width < wide.bitWidth(); width *= 2)
            filler = binary(
                eir::Opcode::Or, filler,
                binary(eir::Opcode::ShiftLeft, filler, constant(width, Count, nullptr), wide),
                wide);
    } else if (open) {
        const Value leading = leadingElement();
        const std::uint32_t isOpen =
            compare(eir::Opcode::Equal, leading, constant(*open, leading.type, nullptr));
        const std::uint32_t fill = newBlock("digits-open");
        const std::uint32_t join = newBlock("digits-filled");
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(isOpen),
                                    eir::Operand::block(fill), eir::Operand::block(join)));
        selectBlock(fill);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(filler.reg),
                                    eir::Operand::reg(filled(*open).reg)));
        jump(join);
        selectBlock(join);
    }
    const Value above = binary(eir::Opcode::ShiftLeft, filler, value->bits, wide);
    Value whole = binary(eir::Opcode::Or, value->aligned, above, wide);
    whole.layout = *padded;
    whole.vhdlType = tree_type(operand);

    tree_t named = call == nullptr ? operand : tree_value(tree_param(call, 0));
    standingFor.insert_or_assign(named, whole);
    const std::optional<Value> text =
        digit == 1 ? characterString(named, std_type(nullptr, STD_STRING)) : this->call(call);
    standingFor.erase(named);
    if (!text) return std::nullopt;

    // The last `(length + digit - 1) / digit` characters, `length` the slice's.
    const Value elements =
        binary(eir::Opcode::Divide, value->bits, constant(8, Count, nullptr), Count);
    const Value rounded =
        binary(eir::Opcode::Add, elements, constant(digit - 1, Count, nullptr), Count);
    const Value shown =
        binary(eir::Opcode::Divide, rounded, constant(digit, Count, nullptr), Count);
    const Value before = constant(text->layout.index.left + digits, Count, nullptr);
    const Value from = binary(eir::Opcode::Subtract, before, shown, Count);
    return arrayToScratch(*text, from, constant(text->layout.index.right, Count, nullptr),
                          call == nullptr ? operand : call);
}

std::optional<bool> BodyTranslator::movingWrite(tree_t statement, tree_t declaration,
                                                const std::vector<tree_t>& actuals) {
    const std::string_view full = istr(tree_ident2(declaration));
    if (!full.starts_with("IEEE.") || actuals.size() != 4 || !hasMovingLength(actuals[1]))
        return std::nullopt;
    const std::string_view name = istr(tree_ident(declaration));
    unsigned digit = 0;
    if (name == "WRITE") digit = 1;
    if (name == "OWRITE") digit = 3;
    if (name == "HWRITE") digit = 4;
    if (digit == 0) return std::nullopt;

    // `write(l, to_hstring(value), justified, field)` is the whole of hwrite's body.
    tree_t shown = nullptr;
    if (digit != 1) {
        tree_t body = subprogramBody(declaration);
        if (body == nullptr || tree_stmts(body) != 1) return std::nullopt;
        tree_t inner = tree_stmt(body, 0);
        if (tree_kind(inner) != T_PCALL || tree_params(inner) < 2) return std::nullopt;
        shown = tree_value(tree_param(inner, 1));
        if (tree_kind(shown) != T_FCALL || !tree_has_ref(shown) || tree_params(shown) != 1
            || digitWidth(tree_ref(shown)) != digit)
            return std::nullopt;
    }
    const std::optional<Value> line = expression(actuals[0]);
    const std::optional<Value> justified = expression(actuals[2]);
    const std::optional<Value> field = expression(actuals[3]);
    if (!line || !justified || !field) return false;
    const Value mark = scratchMark();
    const std::optional<Value> text = movingDigitsToScratch(shown, actuals[1], digit);
    if (!text) return false;
    const auto argument = [](const Value& from) {
        return eir::SysTaskArgument{.value = eir::Operand::reg(from.reg), .type = from.type};
    };
    eir::SysTaskCall write;
    write.kind = eir::SysTaskKind::LineWrite;
    write.location = owner.locate(statement);
    write.formatIndex = addString("%s");
    write.arguments = {
        argument(*line), argument(*justified), argument(*field),
        eir::SysTaskArgument{.value = eir::Operand::reg(text->reg), .type = eir::Type::string()}};
    const Value written = systemFunction(std::move(write), eir::Type::bits(64, false, false));
    releaseScratch(mark);
    return assignWhole(actuals[0], written);
}

bool BodyTranslator::isMovingReduction(tree_t call) const {
    if (tree_params(call) != 1 || !tree_has_ref(call)) return false;
    tree_t operand = tree_value(tree_param(call, 0));
    return !reductionOperator(tree_ref(call)).empty() && !standingFor.contains(operand)
           && hasMovingLength(operand);
}

} // namespace enzan::frontend::vhdl

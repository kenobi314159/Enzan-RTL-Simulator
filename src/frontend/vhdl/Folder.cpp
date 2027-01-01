// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/vhdl/Folder.h"

#include "eir/BitOps.h"
#include "frontend/vhdl/Types.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace enzan::frontend::vhdl {

namespace {

/// A real's code is its IEEE 754 double's bits, which is how the Folder carries one where it
/// carries every other scalar.
std::int64_t realCode(double value) {
    return std::bit_cast<std::int64_t>(value);
}

double realOf(std::int64_t code) {
    return std::bit_cast<double>(code);
}

/// `value` rounded to the nearest integer, halfway away from zero, or nothing when no 64-bit
/// integer is it.
std::optional<std::int64_t> roundedReal(double value) {
    const double rounded = std::round(value);
    if (std::isnan(rounded) || rounded < -0x1p63 || rounded >= 0x1p63) return std::nullopt;
    return static_cast<std::int64_t>(rounded);
}

/// The operators of a real and a value of another type: a physical value scaled by a real, which is
/// the physical value nearest (IEEE 1076 section 9.2.7), and universal_real by universal_integer.
bool isMixedReal(subprogram_kind_t kind) {
    return kind == S_MUL_PR || kind == S_MUL_RP || kind == S_DIV_PR || kind == S_MUL_RI
           || kind == S_MUL_IR || kind == S_DIV_RI;
}

std::optional<std::int64_t> mixedRealCall(subprogram_kind_t kind, std::int64_t left,
                                          std::int64_t right) {
    switch (kind) {
    case S_MUL_PR: return roundedReal(static_cast<double>(left) * realOf(right));
    case S_MUL_RP: return roundedReal(realOf(left) * static_cast<double>(right));
    case S_DIV_PR:
        if (realOf(right) == 0.0) return std::nullopt;
        return roundedReal(static_cast<double>(left) / realOf(right));
    case S_MUL_RI: return realCode(realOf(left) * static_cast<double>(right));
    case S_MUL_IR: return realCode(static_cast<double>(left) * realOf(right));
    case S_DIV_RI:
        if (right == 0) return std::nullopt;
        return realCode(realOf(left) / static_cast<double>(right));
    default: return std::nullopt;
    }
}

} // namespace

bool isForeign(tree_t declaration) {
    // A predefined subprogram, which has no mangled name, is named by no attribute.
    if (!tree_has_ident2(declaration)) return false;
    ident_t foreign = ident_new("FOREIGN");
    ident_t name = tree_ident2(declaration);
    const auto specifies = [foreign, name](tree_t region) {
        if (region == nullptr) return false;
        for (unsigned index = 0; index < tree_decls(region); ++index) {
            tree_t specification = tree_decl(region, index);
            if (tree_kind(specification) != T_ATTR_SPEC || tree_ident(specification) != foreign
                || !tree_has_ref(specification))
                continue;
            tree_t named = tree_ref(specification);
            const tree_kind_t kind = tree_kind(named);
            if ((kind == T_FUNC_DECL || kind == T_FUNC_BODY || kind == T_PROC_DECL
                 || kind == T_PROC_BODY)
                && tree_ident2(named) == name)
                return true;
        }
        return false;
    };
    tree_t unit = tree_container(declaration);
    if (unit == nullptr) return false;
    switch (tree_kind(unit)) {
    case T_PACKAGE: return specifies(unit) || specifies(body_of(unit));
    case T_PACK_BODY:
        return specifies(unit) || (tree_has_primary(unit) && specifies(tree_primary(unit)));
    default: return specifies(unit);
    }
}

tree_t subprogramBody(tree_t declaration) {
    if (isForeign(declaration)) return nullptr;
    const tree_kind_t kind = tree_kind(declaration);
    if (kind == T_FUNC_BODY || kind == T_PROC_BODY) return declaration;

    // A predefined one, `file_open` or `endfile`, has no mangled name, nor any body to have one.
    if (!tree_has_ident2(declaration)) return nullptr;

    // The body has the declaration's mangled name, in the package body when the declaration is in
    // a package, and beside the declaration otherwise.
    tree_t unit = tree_container(declaration);
    tree_t region = tree_kind(unit) == T_PACKAGE ? body_of(unit) : unit;
    if (region == nullptr) return nullptr;
    ident_t name = tree_ident2(declaration);
    for (unsigned index = 0; index < tree_decls(region); ++index) {
        tree_t candidate = tree_decl(region, index);
        const tree_kind_t candidateKind = tree_kind(candidate);
        if ((candidateKind == T_FUNC_BODY || candidateKind == T_PROC_BODY)
            && tree_ident2(candidate) == name)
            return candidate;
    }
    return nullptr;
}

tree_t constantValue(tree_t declaration) {
    const tree_kind_t kind = tree_kind(declaration);
    if (kind != T_CONST_DECL && kind != T_ALIAS) return nullptr;
    if (tree_has_value(declaration)) return tree_value(declaration);
    tree_t unit = tree_container(declaration);
    tree_t body = unit != nullptr && tree_kind(unit) == T_PACKAGE ? body_of(unit) : nullptr;
    if (kind != T_CONST_DECL || body == nullptr) return nullptr;
    for (unsigned index = 0; index < tree_decls(body); ++index) {
        tree_t full = tree_decl(body, index);
        if (tree_kind(full) == T_CONST_DECL && tree_ident(full) == tree_ident(declaration)
            && tree_has_value(full))
            return tree_value(full);
    }
    return nullptr;
}

namespace {

/// VHDL's `mod`, whose result takes the sign of its right operand (IEEE 1076 section 9.2.7),
/// where C++'s `%` is VHDL's `rem` and takes the sign of its left one.
std::int64_t modulo(std::int64_t left, std::int64_t right) {
    const std::int64_t remainder = left % right;
    return remainder != 0 && ((remainder < 0) != (right < 0)) ? remainder + right : remainder;
}

/// Whether the IEEE packages' warnings are reported, for the one translation this process runs.
bool ieeeWarningsReported = true;

/// The arithmetic that has overflowed since `takeOverflows` was last called.
std::vector<tree_t> overflowed;

/// The value of a deferred constant whose full declaration computes it with one of NVC's foreign
/// functions, which Enzan supplies, or nothing for any other.
std::optional<std::int64_t> foreignConstant(tree_t declaration) {
    tree_t unit = tree_container(declaration);
    if (tree_kind(unit) != T_PACKAGE) return std::nullopt;
    const std::string name =
        std::string(istr(tree_ident(unit))) + "." + istr(tree_ident(declaration));

    // Whether numeric_std's warnings of metavalues and truncation are silenced: they are not, as
    // they are not by default in GHDL or in the IEEE packages themselves, unless asked.
    if (name == "NVC.SIM_PKG.IEEE_NO_WARNING") return ieeeWarningsReported ? 0 : 1;
    return std::nullopt;
}

/// `base` to the power `exponent` in 64 bits, which it leaves modulo 2**64 in `result` and returns
/// true when it does not fit them.
bool powerOverflows(std::int64_t base, std::int64_t exponent, std::int64_t& result) {
    // By squaring, as an exponent may be as large as an integer is. The square of a base that has
    // overflowed is a factor of the result, whose highest bit of the exponent is one.
    bool overflows = false;
    result = 1;
    while (exponent > 0) {
        if (exponent % 2 != 0)
            overflows = __builtin_mul_overflow(result, base, &result) || overflows;
        exponent /= 2;
        if (exponent > 0) overflows = __builtin_mul_overflow(base, base, &base) || overflows;
    }
    return overflows;
}

} // namespace

void setIeeeWarnings(bool reported) noexcept {
    ieeeWarningsReported = reported;
}

std::vector<tree_t> takeOverflows() {
    return std::exchange(overflowed, {});
}

std::size_t overflowCount() noexcept {
    return overflowed.size();
}

bool isPackageConstant(tree_t declaration) {
    if (tree_kind(declaration) != T_CONST_DECL) return false;
    tree_t unit = tree_container(declaration);
    if (unit == nullptr) return false;
    tree_t package = nullptr;
    if (tree_kind(unit) == T_PACKAGE) {
        package = unit;
    } else if (tree_kind(unit) == T_PACK_BODY && tree_has_primary(unit)) {
        package = tree_primary(unit);
    }
    if (package == nullptr || tree_generics(package) != 0) return false;

    // The container is the design unit even of a constant that one of its subprograms or nested
    // packages declares, whose value may depend on a parameter.
    static std::map<tree_t, std::set<tree_t>> constants;
    const auto [found, isNew] = constants.try_emplace(unit);
    if (isNew) {
        for (unsigned index = 0; index < tree_decls(unit); ++index)
            found->second.insert(tree_decl(unit, index));
    }
    return found->second.contains(declaration);
}

std::optional<std::int64_t> Folder::integer(tree_t expression) const {
    switch (tree_kind(expression)) {
    case T_LITERAL:
        switch (tree_subkind(expression)) {
        case L_INT: return tree_ival(expression);
        case L_REAL: return realCode(tree_dval(expression));
        case L_NULL: return 0;
        case L_PHYSICAL: {
            // A literal NVC has not reduced to the primary unit still names the unit it counts.
            if (!tree_has_ref(expression)) return tree_ival(expression);
            tree_t unit = tree_ref(expression);
            if (tree_kind(unit) != T_UNIT_DECL) return std::nullopt;
            const std::optional<std::int64_t> scale = integer(tree_value(unit));
            std::int64_t value = 0;
            if (!scale || __builtin_mul_overflow(tree_ival(expression), *scale, &value))
                return std::nullopt;
            return value;
        }
        default: return std::nullopt;
        }

    case T_QUALIFIED: return integer(tree_value(expression));

    // Between discrete and physical types a conversion keeps the value; into a real it is the
    // nearest double, and out of one it rounds halfway away from zero (IEEE 1076 section
    // 9.3.6).
    case T_TYPE_CONV: {
        const std::optional<std::int64_t> value = integer(tree_value(expression));
        if (!value) return std::nullopt;
        const bool fromReal = type_is_real(tree_type(tree_value(expression)));
        const bool toReal = type_is_real(tree_type(expression));
        if (fromReal == toReal) return value;
        if (toReal) return realCode(static_cast<double>(*value));
        return roundedReal(realOf(*value));
    }

    case T_REF: return reference(expression);
    case T_FCALL: return call(expression);
    case T_ATTR_REF: return attribute(expression);
    case T_ARRAY_REF: return element(expression);

    // A field of a static record, a generic's or a constant's.
    case T_RECORD_REF: {
        const std::optional<eir::BitVector> bits = fieldBits(expression, *this);
        if (!bits || bits->width() > 64) return std::nullopt;
        const std::uint64_t raw = bits->ref().toUInt64();
        const std::uint32_t width = bits->width();
        if (!isSignedScalar(tree_type(expression)) || width == 64)
            return static_cast<std::int64_t>(raw);
        const std::uint64_t sign = std::uint64_t{1} << (width - 1);
        return static_cast<std::int64_t>((raw ^ sign) - sign);
    }

    default: return std::nullopt;
    }
}

std::optional<std::int64_t> Folder::realCall(subprogram_kind_t kind,
                                             const std::vector<std::int64_t>& operands) {
    // The predefined operators of a real type, on the doubles the codes are.
    const auto real = [](double value) -> std::optional<std::int64_t> { return realCode(value); };
    const auto truth = [](bool value) -> std::optional<std::int64_t> { return value ? 1 : 0; };
    if (operands.size() == 1) {
        const double a = realOf(operands[0]);
        switch (kind) {
        case S_IDENTITY: return real(a);
        case S_NEGATE: return real(-a);
        case S_ABS: return real(std::fabs(a));
        default: return std::nullopt;
        }
    }
    if (operands.size() != 2) return std::nullopt;
    const double a = realOf(operands[0]);
    const double b = realOf(operands[1]);
    switch (kind) {
    case S_ADD: return real(a + b);
    case S_SUB: return real(a - b);
    case S_MUL: return real(a * b);
    case S_DIV:
        if (b == 0.0) return std::nullopt;
        return real(a / b);
    // A real raised to an integer power, whose operand is an integer's code.
    case S_EXP: return real(std::pow(a, static_cast<double>(operands[1])));
    case S_MINIMUM: return real(std::fmin(a, b));
    case S_MAXIMUM: return real(std::fmax(a, b));
    case S_SCALAR_EQ: return truth(a == b);
    case S_SCALAR_NEQ: return truth(a != b);
    case S_SCALAR_LT: return truth(a < b);
    case S_SCALAR_LE: return truth(a <= b);
    case S_SCALAR_GT: return truth(a > b);
    case S_SCALAR_GE: return truth(a >= b);
    default: return std::nullopt;
    }
}

std::optional<std::int64_t> Folder::reference(tree_t expression) const {
    if (!tree_has_ref(expression)) return std::nullopt;
    tree_t declaration = tree_ref(expression);
    switch (tree_kind(declaration)) {
    case T_ENUM_LIT: return tree_pos(declaration);

    // A deferred constant has its value in the package body, but for one that NVC's runtime
    // computes there, whose value Enzan supplies in its stead.
    case T_CONST_DECL: {
        if (!tree_has_value(declaration)) {
            if (const std::optional<std::int64_t> foreign = foreignConstant(declaration))
                return foreign;
        }
        tree_t value = constantValue(declaration);
        if (value == nullptr) return std::nullopt;
        if (!isPackageConstant(declaration)) return integer(value);

        static std::map<tree_t, std::int64_t> known;
        if (const auto found = known.find(declaration); found != known.end()) return found->second;
        const std::size_t overflows = overflowCount();
        const std::optional<std::int64_t> folded = integer(value);
        if (folded && overflowCount() == overflows) known.emplace(declaration, *folded);
        return folded;
    }

    // A constant function's parameters and variables are bound while it runs, and a signal where
    // its initial value is what is asked for.
    case T_GENERIC_DECL:
    case T_SIGNAL_DECL:
    case T_PARAM_DECL:
    case T_VAR_DECL: {
        const auto bound = generics.find(declaration);
        if (bound != generics.end()) return bound->second;
        return std::nullopt;
    }

    case T_ALIAS:
    case T_UNIT_DECL: return integer(tree_value(declaration));

    default: return std::nullopt;
    }
}

std::optional<std::int64_t> Folder::call(tree_t expression) const {
    if (!tree_has_ref(expression)) return std::nullopt;
    tree_t declaration = tree_ref(expression);
    const auto kind = static_cast<subprogram_kind_t>(tree_subkind(declaration));
    if (hasVhdlBody(kind)) return constantCall(expression, declaration);

    // Two arrays of different lengths are never equal, and two null arrays always are, whatever
    // their elements would be: the bounds decide, without the values.
    if ((kind == S_ARRAY_EQ || kind == S_ARRAY_NEQ) && tree_params(expression) == 2) {
        tree_t leftValue = tree_value(tree_param(expression, 0));
        tree_t rightValue = tree_value(tree_param(expression, 1));
        const std::optional<Range> left = boundsOf(leftValue);
        const std::optional<Range> right = boundsOf(rightValue);
        if (!left || !right) return std::nullopt;
        if (left->length() != right->length()) return kind == S_ARRAY_NEQ ? 1 : 0;
        if (left->length() == 0) return kind == S_ARRAY_EQ ? 1 : 0;

        // Of one length, they are equal when their elements are, left to right, which each lays
        // out from its highest bits: a string generic against a literal, as a generate condition
        // chooses an implementation by. A real's bits are not its value, 0.0 and -0.0 being equal.
        type_t element = type_elem(tree_type(leftValue));
        while (type_is_array(element)) element = type_elem(element);
        if (!type_is_discrete(element) && !type_is_physical(element)) return std::nullopt;
        const std::optional<Layout> leftLayout = arrayLayout(*left, type_elem(tree_type(leftValue)),
                                                             *this, {}, elementBoundsOf(leftValue));
        const std::optional<Layout> rightLayout = arrayLayout(
            *right, type_elem(tree_type(rightValue)), *this, {}, elementBoundsOf(rightValue));
        if (!leftLayout || !rightLayout) return std::nullopt;
        const std::optional<eir::BitVector> leftBits = constantBits(leftValue, *leftLayout, *this);
        const std::optional<eir::BitVector> rightBits =
            constantBits(rightValue, *rightLayout, *this);
        if (!leftBits || !rightBits) return std::nullopt;
        return (*leftBits == *rightBits) == (kind == S_ARRAY_EQ) ? 1 : 0;
    }

    std::vector<std::int64_t> operands;
    const unsigned count = tree_params(expression);
    for (unsigned index = 0; index < count; ++index) {
        const std::optional<std::int64_t> operand =
            integer(tree_value(tree_param(expression, index)));
        if (!operand) return std::nullopt;
        operands.push_back(*operand);
    }
    if (count == 2 && isMixedReal(kind)) return mixedRealCall(kind, operands[0], operands[1]);
    if (count > 0 && type_is_real(tree_type(tree_value(tree_param(expression, 0)))))
        return realCall(kind, operands);

    // What arithmetic on an integer type gives. One of 32 bits that overflows keeps its low 32, as
    // it does in the run, and as ModelSim has it, where the standard makes it an error, so the
    // translation warns of it (`takeOverflows`).
    std::int64_t result = 0;
    const auto arithmetic = [&result, expression](bool wide) -> std::optional<std::int64_t> {
        if (!wide && result == static_cast<std::int32_t>(result)) return result;
        type_t type = tree_type(expression);
        const std::optional<eir::Type> storage =
            type_is_integer(type) ? scalarStorage(type) : std::nullopt;
        if (!storage || storage->bitWidth() != 32)
            return wide ? std::nullopt : std::optional(result);
        if (std::ranges::find(overflowed, expression) == overflowed.end())
            overflowed.push_back(expression);
        return static_cast<std::int32_t>(result);
    };
    const auto unary = [&operands] { return operands.size() == 1; };
    const auto binary = [&operands] { return operands.size() == 2; };
    switch (kind) {
    case S_ADD:
        if (!binary()) return std::nullopt;
        return arithmetic(__builtin_add_overflow(operands[0], operands[1], &result));
    case S_SUB:
        if (!binary()) return std::nullopt;
        return arithmetic(__builtin_sub_overflow(operands[0], operands[1], &result));
    case S_MUL:
    case S_MUL_PI:
    case S_MUL_IP:
        if (!binary()) return std::nullopt;
        return arithmetic(__builtin_mul_overflow(operands[0], operands[1], &result));
    case S_DIV:
    case S_DIV_PI:
    case S_DIV_PP:
        if (!binary() || operands[1] == 0) return std::nullopt;
        return operands[0] / operands[1];
    case S_MOD:
        if (!binary() || operands[1] == 0) return std::nullopt;
        return modulo(operands[0], operands[1]);
    case S_REM:
        if (!binary() || operands[1] == 0) return std::nullopt;
        return operands[0] % operands[1];
    case S_EXP:
        if (!binary() || operands[1] < 0) return std::nullopt;
        return arithmetic(powerOverflows(operands[0], operands[1], result));
    case S_NEGATE:
        if (!unary()) return std::nullopt;
        return arithmetic(__builtin_sub_overflow(std::int64_t{0}, operands[0], &result));
    case S_IDENTITY:
        if (!unary()) return std::nullopt;
        return operands[0];
    case S_ABS:
        if (!unary() || __builtin_sub_overflow(std::int64_t{0}, operands[0], &result))
            return std::nullopt;
        return operands[0] < 0 ? result : operands[0];

    // The result is a boolean's position.
    case S_SCALAR_EQ: return binary() ? std::optional(operands[0] == operands[1]) : std::nullopt;
    case S_SCALAR_NEQ: return binary() ? std::optional(operands[0] != operands[1]) : std::nullopt;
    case S_SCALAR_LT: return binary() ? std::optional(operands[0] < operands[1]) : std::nullopt;
    case S_SCALAR_LE: return binary() ? std::optional(operands[0] <= operands[1]) : std::nullopt;
    case S_SCALAR_GT: return binary() ? std::optional(operands[0] > operands[1]) : std::nullopt;
    case S_SCALAR_GE: return binary() ? std::optional(operands[0] >= operands[1]) : std::nullopt;

    // On `bit` and `boolean`, whose positions are 0 and 1.
    case S_SCALAR_AND: return binary() ? std::optional(operands[0] & operands[1]) : std::nullopt;
    case S_SCALAR_OR: return binary() ? std::optional(operands[0] | operands[1]) : std::nullopt;
    case S_SCALAR_XOR: return binary() ? std::optional(operands[0] ^ operands[1]) : std::nullopt;
    case S_SCALAR_NAND:
        return binary() ? std::optional((operands[0] & operands[1]) ^ 1) : std::nullopt;
    case S_SCALAR_NOR:
        return binary() ? std::optional((operands[0] | operands[1]) ^ 1) : std::nullopt;
    case S_SCALAR_XNOR:
        return binary() ? std::optional((operands[0] ^ operands[1]) ^ 1) : std::nullopt;
    case S_SCALAR_NOT: return unary() ? std::optional(operands[0] ^ 1) : std::nullopt;

    case S_MINIMUM:
        return binary() ? std::optional(std::min(operands[0], operands[1])) : std::nullopt;
    case S_MAXIMUM:
        return binary() ? std::optional(std::max(operands[0], operands[1])) : std::nullopt;

    default: return std::nullopt;
    }
}

std::optional<std::int64_t> Folder::attribute(tree_t expression) const {
    const auto kind = static_cast<attr_kind_t>(tree_subkind(expression));
    tree_t prefix = tree_name(expression);

    const auto parameter = [expression, this]() -> std::optional<std::int64_t> {
        if (tree_params(expression) == 0) return std::nullopt;
        return integer(tree_value(tree_param(expression, 0)));
    };

    switch (kind) {
    case ATTR_LEFT:
    case ATTR_RIGHT:
    case ATTR_LOW:
    case ATTR_HIGH:
    case ATTR_LENGTH:
    case ATTR_ASCENDING: {
        if (!tree_has_type(prefix)) return std::nullopt;
        // A line the runtime holds rises from 1, as NVC's textio makes every one; where it ends
        // only the run knows.
        if (isDereferencedLine(prefix)) {
            if (kind == ATTR_LEFT || kind == ATTR_LOW || kind == ATTR_ASCENDING) return 1;
            return std::nullopt;
        }
        // An array's attribute names a dimension, the first unless a parameter says otherwise.
        unsigned dimension = 0;
        if (tree_params(expression) > 0) {
            const std::optional<std::int64_t> given = parameter();
            if (!given || *given < 1) return std::nullopt;
            dimension = static_cast<unsigned>(*given - 1);
        }
        const std::optional<Range> folded = boundsOf(prefix, dimension);
        if (!folded) return std::nullopt;
        switch (kind) {
        case ATTR_LEFT: return folded->left;
        case ATTR_RIGHT: return folded->right;
        case ATTR_LOW: return folded->low();
        case ATTR_HIGH: return folded->high();
        case ATTR_ASCENDING: return folded->ascending ? 1 : 0;
        default: return folded->length();
        }
    }

    // Positions are already what a discrete value folds to, so these change nothing but the
    // type, and a physical value's position is its count of the primary unit.
    case ATTR_POS:
    case ATTR_VAL: return parameter();

    case ATTR_SUCC:
    case ATTR_PRED: {
        const std::optional<std::int64_t> value = parameter();
        if (!value) return std::nullopt;
        return kind == ATTR_SUCC ? *value + 1 : *value - 1;
    }

    case ATTR_LEFTOF:
    case ATTR_RIGHTOF: {
        if (!tree_has_type(prefix)) return std::nullopt;
        type_t type = tree_type(prefix);
        const std::optional<bool> ascending = scalarAscending(type);
        const std::optional<std::int64_t> value = parameter();
        if (!ascending || !value) return std::nullopt;
        const bool increment = (kind == ATTR_RIGHTOF) == *ascending;
        std::int64_t result = 0;
        if (__builtin_add_overflow(*value, increment ? std::int64_t{1} : std::int64_t{-1}, &result))
            return std::nullopt;
        type_t base = type_base_recur(type);
        if (const std::optional<Range> bounds = rangeOf(base)) {
            if (result < bounds->low() || result > bounds->high()) return std::nullopt;
        } else if (type_is_enum(base)) {
            if (result < 0 || std::cmp_greater_equal(result, type_enum_literals(base)))
                return std::nullopt;
        } else {
            return std::nullopt;
        }
        return result;
    }

    default: return std::nullopt;
    }
}

std::optional<Folder::Range> Folder::range(tree_t range) const {
    if (range == nullptr || tree_kind(range) != T_RANGE) return std::nullopt;
    switch (tree_subkind(range)) {
    case RANGE_TO:
    case RANGE_DOWNTO: {
        const std::optional<std::int64_t> left = integer(tree_left(range));
        const std::optional<std::int64_t> right = integer(tree_right(range));
        if (!left || !right) return std::nullopt;
        return Range{.left = *left, .right = *right, .ascending = tree_subkind(range) == RANGE_TO};
    }

    // `x'range` and `x'reverse_range`: the range of what the prefix names.
    case RANGE_EXPR: {
        tree_t attribute = tree_value(range);
        if (tree_kind(attribute) != T_ATTR_REF) return std::nullopt;
        tree_t prefix = tree_name(attribute);
        if (!tree_has_type(prefix)) return std::nullopt;
        unsigned dimension = 0;
        if (tree_params(attribute) > 0) {
            const std::optional<std::int64_t> given = integer(tree_value(tree_param(attribute, 0)));
            if (!given || *given < 1) return std::nullopt;
            dimension = static_cast<unsigned>(*given - 1);
        }
        std::optional<Range> folded = boundsOf(prefix, dimension);
        if (folded && tree_subkind(attribute) == ATTR_REVERSE_RANGE) {
            std::swap(folded->left, folded->right);
            folded->ascending = !folded->ascending;
        }
        return folded;
    }

    default: return std::nullopt;
    }
}

std::optional<std::int64_t> Folder::difference(tree_t minuend, tree_t subtrahend) const {
    const std::optional<Linear> left = linear(minuend);
    const std::optional<Linear> right = linear(subtrahend);
    if (!left || !right) return std::nullopt;
    // The difference is static when every value that does not fold is there as often in both.
    Linear remaining = *left;
    for (const auto& [term, multiple] : right->multiples) {
        std::int64_t negated = 0;
        if (__builtin_sub_overflow(std::int64_t{0}, multiple, &negated)
            || !addTerm(remaining, term, negated))
            return std::nullopt;
    }
    if (std::ranges::any_of(remaining.multiples,
                            [](const auto& entry) { return entry.second != 0; }))
        return std::nullopt;
    std::int64_t result = 0;
    if (__builtin_sub_overflow(left->constant, right->constant, &result)) return std::nullopt;
    return result;
}

bool Folder::addTerm(Linear& form, tree_t term, std::int64_t multiple) const {
    for (auto& [held, count] : form.multiples) {
        if (sameValue(held, term)) return !__builtin_add_overflow(count, multiple, &count);
    }
    form.multiples.emplace_back(term, multiple);
    return true;
}

bool Folder::sameValue(tree_t left, tree_t right) const {
    if (left == right) return true;
    if (const std::optional<std::int64_t> value = integer(left)) return value == integer(right);
    if (tree_kind(left) != tree_kind(right)) return false;
    const auto sameParameters = [&] {
        if (tree_params(left) != tree_params(right)) return false;
        for (unsigned index = 0; index < tree_params(left); ++index) {
            tree_t first = tree_param(left, index);
            tree_t second = tree_param(right, index);
            if (tree_subkind(first) != P_POS || tree_subkind(second) != P_POS
                || !sameValue(tree_value(first), tree_value(second)))
                return false;
        }
        return true;
    };
    switch (tree_kind(left)) {
    case T_REF:
        return tree_has_ref(left) && tree_has_ref(right) && tree_ref(left) == tree_ref(right);
    case T_TYPE_CONV:
    case T_QUALIFIED:
        return type_eq(tree_type(left), tree_type(right))
               && sameValue(tree_value(left), tree_value(right));
    case T_RECORD_REF:
        return tree_ref(left) == tree_ref(right) && sameValue(tree_value(left), tree_value(right));
    case T_ARRAY_REF: return sameValue(tree_value(left), tree_value(right)) && sameParameters();
    case T_ARRAY_SLICE: {
        const std::optional<Range> first = range(tree_range(left, 0));
        const std::optional<Range> second = range(tree_range(right, 0));
        return first && second && first->left == second->left && first->right == second->right
               && first->ascending == second->ascending
               && sameValue(tree_value(left), tree_value(right));
    }
    // An impure function may give another value each time.
    case T_FCALL:
        return tree_has_ref(left) && tree_has_ref(right) && tree_ref(left) == tree_ref(right)
               && (tree_flags(tree_ref(left)) & TREE_F_IMPURE) == 0 && sameParameters();
    default: return false;
    }
}

std::optional<Folder::Linear> Folder::linear(tree_t expression) const {
    if (const std::optional<std::int64_t> folded = integer(expression))
        return Linear{.constant = *folded, .multiples = {}};
    if (!tree_has_type(expression) || !type_is_integer(tree_type(expression))) return std::nullopt;

    // Scaled by `factor`, which is how a product by a constant and a negation are taken.
    const auto scaled = [](Linear form, std::int64_t factor) -> std::optional<Linear> {
        if (__builtin_mul_overflow(form.constant, factor, &form.constant)) return std::nullopt;
        for (auto& [term, multiple] : form.multiples) {
            if (__builtin_mul_overflow(multiple, factor, &multiple)) return std::nullopt;
        }
        return form;
    };
    const auto added = [this](Linear form, const Linear& other) -> std::optional<Linear> {
        if (__builtin_add_overflow(form.constant, other.constant, &form.constant))
            return std::nullopt;
        for (const auto& [term, multiple] : other.multiples) {
            if (!addTerm(form, term, multiple)) return std::nullopt;
        }
        return form;
    };

    switch (tree_kind(expression)) {
    // A name is the same value wherever a bound of one slice names it: a variable or a signal
    // does not change while an expression is computed.
    case T_REF:
    case T_RECORD_REF:
    case T_ARRAY_REF: return Linear{.constant = 0, .multiples = {{expression, 1}}};

    // Between integer types a conversion keeps the value.
    case T_TYPE_CONV:
    case T_QUALIFIED: return linear(tree_value(expression));

    case T_FCALL: {
        if (!tree_has_ref(expression)) return std::nullopt;
        const auto kind = static_cast<subprogram_kind_t>(tree_subkind(tree_ref(expression)));
        const unsigned count = tree_params(expression);
        Linear itself{.constant = 0, .multiples = {{expression, 1}}};
        if (count == 1 && (kind == S_IDENTITY || kind == S_NEGATE)) {
            const std::optional<Linear> operand = linear(tree_value(tree_param(expression, 0)));
            if (!operand) return std::nullopt;
            return kind == S_IDENTITY ? operand : scaled(*operand, -1);
        }
        if (count != 2) return itself;
        tree_t first = tree_value(tree_param(expression, 0));
        tree_t second = tree_value(tree_param(expression, 1));
        switch (kind) {
        case S_ADD:
        case S_SUB: {
            const std::optional<Linear> left = linear(first);
            std::optional<Linear> right = linear(second);
            if (!left || !right) return std::nullopt;
            if (kind == S_SUB) right = scaled(*right, -1);
            if (!right) return std::nullopt;
            return added(*left, *right);
        }
        case S_MUL: {
            // A product is linear when one side is a constant.
            if (const std::optional<std::int64_t> factor = integer(first)) {
                const std::optional<Linear> other = linear(second);
                return other ? scaled(*other, *factor) : std::nullopt;
            }
            if (const std::optional<std::int64_t> factor = integer(second)) {
                const std::optional<Linear> other = linear(first);
                return other ? scaled(*other, *factor) : std::nullopt;
            }
            return itself;
        }
        default: return itself;
        }
    }

    default: return std::nullopt;
    }
}

std::optional<Folder::Range> Folder::boundsOf(tree_t name, unsigned dimension) const {
    if (dimension == 0 && tree_kind(name) == T_REF && tree_has_ref(name)) {
        const auto bound = objectBounds.find(tree_ref(name));
        if (bound != objectBounds.end()) return bound->second;
    }
    // An element of an object whose elements take their bounds from its context, `a(i)`.
    if (dimension == 0 && tree_kind(name) == T_ARRAY_REF && tree_params(name) == 1) {
        tree_t prefix = tree_value(name);
        std::size_t level = 0;
        while (tree_kind(prefix) == T_ARRAY_REF && tree_params(prefix) == 1) {
            prefix = tree_value(prefix);
            ++level;
        }
        if (tree_kind(prefix) == T_REF && tree_has_ref(prefix)) {
            const auto bound = elementBounds.find(tree_ref(prefix));
            if (bound != elementBounds.end() && level < bound->second.size())
                return bound->second[level];
        }
    }
    if (std::optional<Range> own =
            tree_has_type(name) ? rangeOf(tree_type(name), dimension) : std::nullopt)
        return own;

    // A constant of an unconstrained type has its value's bounds, an alias what it names has, and a
    // function's result those of what it returns.
    if (tree_kind(name) == T_REF && tree_has_ref(name)) {
        tree_t declaration = tree_ref(name);
        if (tree_t value = constantValue(declaration)) return boundsOf(value, dimension);
        return std::nullopt;
    }
    // A conversion to an unconstrained type keeps its operand's (IEEE 1076 section 9.3.6), when
    // their index types are as good as the same.
    if (dimension == 0 && (tree_kind(name) == T_TYPE_CONV || tree_kind(name) == T_QUALIFIED)
        && tree_has_type(name) && type_is_array(tree_type(name)))
        return boundsOf(tree_value(name));
    if (dimension == 0 && tree_kind(name) == T_AGGREGATE) return aggregateBounds(name);
    std::optional<Range> result;
    if (tree_kind(name) == T_FCALL) {
        returned(name, [&result, dimension](tree_t value, const Folder& frame) {
            result = frame.boundsOf(value, dimension);
            return result.has_value();
        });
    }
    return result;
}

std::optional<Folder::Range> Folder::aggregateBounds(tree_t aggregate) const {
    // Its choices give them (IEEE 1076 section 9.3.3.3): one that is a range as it is written, and
    // several from the least to the greatest, the way the index subtype runs.
    const unsigned count = tree_assocs(aggregate);
    if (count == 0 || !type_is_array(tree_type(aggregate))) return std::nullopt;
    std::optional<Range> all;
    for (unsigned index = 0; index < count; ++index) {
        tree_t association = tree_assoc(aggregate, index);
        std::optional<Range> choice;
        const bool ranged =
            tree_subkind(association) == A_RANGE || tree_subkind(association) == A_SLICE;
        if (ranged) {
            choice = range(tree_range(association, 0));
        } else if (tree_subkind(association) == A_NAMED) {
            if (const std::optional<std::int64_t> at = integer(tree_name(association)))
                choice = Range{.left = *at, .right = *at, .ascending = true};
        }
        if (!choice) return std::nullopt;
        if (count == 1 && ranged) return choice;
        if (choice->length() == 0) continue;
        all = Range{.left = all ? std::min(all->left, choice->low()) : choice->low(),
                    .right = all ? std::max(all->right, choice->high()) : choice->high(),
                    .ascending = true};
    }
    const std::optional<Range> index = rangeOf(index_type_of(tree_type(aggregate), 0));
    if (all && index && !index->ascending)
        all = Range{.left = all->right, .right = all->left, .ascending = false};
    return all;
}

Folder::Ranges Folder::elementBoundsOf(tree_t expression) const {
    if (!tree_has_type(expression) || !type_is_array(tree_type(expression))) return {};
    type_t element = type_elem(tree_type(expression));
    if (!type_is_array(element) || dimension_of(element) != 1) return {};

    // The bounds the type gives, as far in as it gives them.
    Ranges given;
    type_t level = element;
    while (type_is_array(level) && dimension_of(level) == 1) {
        const std::optional<Range> bounds = rangeOf(level);
        if (!bounds) break;
        given.push_back(*bounds);
        level = type_elem(level);
    }
    if (!given.empty()) return given;
    switch (tree_kind(expression)) {
    case T_REF: {
        if (!tree_has_ref(expression)) return {};
        tree_t declaration = tree_ref(expression);
        if (Ranges bound = elementBoundOf(declaration); !bound.empty()) return bound;
        tree_t value = constantValue(declaration);
        return value == nullptr ? Ranges{} : elementBoundsOf(value);
    }
    case T_ARRAY_REF: {
        Ranges outer = elementBoundsOf(tree_value(expression));
        if (!outer.empty()) outer.erase(outer.begin());
        return outer;
    }
    case T_ARRAY_SLICE:
    case T_QUALIFIED:
    case T_TYPE_CONV: return elementBoundsOf(tree_value(expression));
    case T_FCALL: {
        Ranges result;
        returned(expression, [&result](tree_t value, const Folder& frame) {
            result = frame.elementBoundsOf(value);
            return !result.empty();
        });
        return result;
    }
    // Every element has the same bounds, so any says them all.
    case T_AGGREGATE: {
        for (unsigned index = 0; index < tree_assocs(expression); ++index) {
            tree_t association = tree_assoc(expression, index);
            tree_t value = tree_value(association);
            const auto kind = tree_subkind(association);
            if (kind == A_CONCAT || kind == A_SLICE) {
                if (Ranges inner = elementBoundsOf(value); !inner.empty()) return inner;
                continue;
            }
            const std::optional<Range> bounds = boundsOf(value);
            const std::optional<Range> counted =
                bounds ? bounds : constantBounds(value, element, *this);
            if (!counted) continue;
            Ranges result{*counted};
            const Ranges inner = elementBoundsOf(value);
            result.insert(result.end(), inner.begin(), inner.end());
            return result;
        }
        return {};
    }
    default: return {};
    }
}

std::optional<Folder::Range> Folder::rangeOf(type_t type, unsigned dimension) const {
    if (type == nullptr) return std::nullopt;
    if (type_is_array(type)) {
        // The nearest index constraint among the subtypes it is declared through; an array type
        // with none is unconstrained, and has no range of its own.
        type_t constrained = type;
        while (type_kind(constrained) == T_SUBTYPE && !type_has_constraint(constrained))
            constrained = type_base(constrained);
        if (type_kind(constrained) != T_SUBTYPE) return std::nullopt;
        if (dimension >= dimension_of(type)) return std::nullopt;
        return range(range_of(constrained, dimension));
    }
    if (!type_is_scalar(type) || dimension != 0) return std::nullopt;
    if (dimension_of(type) == 0) return std::nullopt;
    return range(range_of(type, 0));
}

std::optional<bool> Folder::scalarAscending(type_t type) const {
    if (type == nullptr || !type_is_scalar(type)) return std::nullopt;
    if (const std::optional<Range> bounds = rangeOf(type)) return bounds->ascending;
    while (type_kind(type) == T_SUBTYPE && !type_has_constraint(type)) type = type_base(type);
    if (dimension_of(type) != 0) {
        tree_t bounds = range_of(type, 0);
        if (bounds != nullptr && tree_kind(bounds) == T_RANGE) {
            if (tree_subkind(bounds) == RANGE_TO) return true;
            if (tree_subkind(bounds) == RANGE_DOWNTO) return false;
        }
    }
    if (type_kind(type) == T_ENUM) return true;
    return std::nullopt;
}

std::optional<std::int64_t> Folder::left(type_t type) const {
    const std::optional<Range> folded = rangeOf(type);
    if (folded) return folded->left;
    // An enumeration with no explicit range starts at its first literal.
    if (type_is_enum(type)) return 0;
    return std::nullopt;
}

// --- constant functions -----------------------------------------------------

namespace {

/// How a statement of a constant function ended.
enum class Flow : std::uint8_t { Continue, Return, Exit, Next, Failed };

/// How many statements one constant call may run, and how deep calls may nest, before it is
/// taken not to fold: a loop that never ends, or a recursion that never does.
constexpr std::uint64_t MaxSteps = 1'000'000;
constexpr int MaxDepth = 64;

/// How deep constant calls are nested now.
thread_local int depth = 0;

/// The trace listening, the innermost one living.
thread_local FoldTrace* listening = nullptr;

/// Why a run stops at `statement`, which failed with nothing it calls having said more: a value it
/// needs did not fold, or it is a statement a run does not run.
FoldStop::Reason stoppedAt(tree_t statement) {
    switch (tree_kind(statement)) {
    case T_RETURN:
    case T_VAR_ASSIGN:
    case T_IF:
    case T_CASE:
    case T_FOR:
    case T_WHILE:
    case T_EXIT:
    case T_NEXT:
    case T_SEQUENCE: return FoldStop::Reason::Value;
    case T_ASSERT: return FoldStop::Reason::Assertion;
    default: return FoldStop::Reason::Statement;
    }
}

/// Keeps count of how deep constant calls are nested while one runs.
class Nested {
public:
    Nested() noexcept { ++depth; }

    Nested(const Nested&) = delete;
    Nested& operator=(const Nested&) = delete;
    Nested(Nested&&) = delete;
    Nested& operator=(Nested&&) = delete;

    ~Nested() { --depth; }
};

/// Runs the body of a function whose value folds: its statements over its parameters' and its
/// variables' values, held as a Folder's bindings, which is how its expressions fold too.
class ConstantRun {
public:
    /// Runs `call`'s body over `bound`; `call` is what a trace is told stopped (`FoldTrace`).
    ConstantRun(tree_t call, Folder bound) : frame(std::move(bound)), running(call) {}

    /// Runs the statements of `container` in order.
    Flow statements(tree_t container) {
        for (unsigned index = 0; index < tree_stmts(container); ++index) {
            const Flow flow = statement(tree_stmt(container, index));
            if (flow != Flow::Continue) return flow;
        }
        return Flow::Continue;
    }

    /// Declares what a body declares: its variables, with their initial values. Constants and
    /// types fold where they are used, and anything else is not run.
    bool declare(tree_t container) {
        for (unsigned index = 0; index < tree_decls(container); ++index) {
            tree_t declaration = tree_decl(container, index);
            switch (tree_kind(declaration)) {
            case T_VAR_DECL: {
                own.insert(declaration);
                type_t type = tree_type(declaration);
                if (type_is_array(type) || type_is_record(type)) {
                    // A composite variable is its bits, bound as an array generic's are.
                    const std::optional<Layout> layout = layoutOf(type, frame);
                    if (!layout) return stopsAt(declaration, FoldStop::Reason::Value);
                    std::optional<eir::BitVector> initial =
                        tree_has_value(declaration)
                            ? constantBits(tree_value(declaration), *layout, frame)
                            : defaultBits(type, *layout, frame);
                    if (!initial) return stopsAt(declaration, FoldStop::Reason::Value);
                    frame.bindComposite(declaration, std::move(*initial));
                    break;
                }
                if (!type_is_scalar(type)) {
                    // A variable of an access type with no initial value, a line most often,
                    // holds nothing a value could need; a statement that uses it stops the run,
                    // as one the run cannot do, and one that never does is AMD's unimacro, whose
                    // functions declare a line for a message they never write.
                    if (type_is_access(type) && !tree_has_value(declaration)) break;
                    return stopsAt(declaration, FoldStop::Reason::VariableType);
                }
                const std::optional<std::int64_t> initial =
                    tree_has_value(declaration) ? frame.integer(tree_value(declaration))
                                                : frame.left(type);
                if (!initial) return stopsAt(declaration, FoldStop::Reason::Value);
                frame.bind(declaration, *initial);
                break;
            }

            // A file not opened where it is declared does nothing until something opens it, which
            // does not fold.
            case T_FILE_DECL:
                if (tree_has_value(declaration)) {
                    return stopsAt(declaration, FoldStop::Reason::Declaration);
                }
                break;
            case T_CONST_DECL:
            case T_ALIAS:
            case T_TYPE_DECL:
            case T_SUBTYPE_DECL:
            case T_USE:
            case T_ATTR_SPEC:
            case T_FUNC_DECL:
            case T_FUNC_BODY:
            case T_PROC_DECL:
            case T_PROC_BODY: break;
            default: return stopsAt(declaration, FoldStop::Reason::Declaration);
            }
        }
        return true;
    }

    /// The expression the `return` that ended the run names, and the bindings it folds in.
    [[nodiscard]] tree_t value() const noexcept { return result; }

    [[nodiscard]] const Folder& bindings() const noexcept { return frame; }

private:
    /// Tells a trace listening that the run stopped at `where` for `reason`, and returns false.
    bool stopsAt(tree_t where, FoldStop::Reason reason) const noexcept {
        FoldTrace::record(running, where, reason);
        return false;
    }

    /// Runs `statement`, telling a trace listening where the run stopped when it does: at the
    /// innermost statement, which is the first to fail.
    Flow statement(tree_t statement) {
        if (++steps > MaxSteps) {
            stopsAt(statement, FoldStop::Reason::TooLong);
            return Flow::Failed;
        }
        const Flow flow = run(statement);
        if (flow == Flow::Failed) FoldTrace::record(running, statement, stoppedAt(statement));
        return flow;
    }

    Flow run(tree_t statement) {
        switch (tree_kind(statement)) {
        case T_NULL: return Flow::Continue;

        case T_VAR_ASSIGN: return assignment(tree_target(statement), tree_value(statement));

        // A procedure's names no value.
        case T_RETURN:
            result = tree_has_value(statement) ? tree_value(statement) : nullptr;
            return Flow::Return;

        case T_PCALL: return procedureCall(statement);

        case T_IF:
            for (unsigned index = 0; index < tree_conds(statement); ++index) {
                tree_t alternative = tree_cond(statement, index);
                if (tree_has_value(alternative)) {
                    const std::optional<std::int64_t> holds =
                        frame.integer(tree_value(alternative));
                    if (!holds) return Flow::Failed;
                    if (*holds == 0) continue;
                }
                return statements(alternative);
            }
            return Flow::Continue;

        case T_CASE: return caseStatement(statement);

        // A block of statements, VHDL-2019's sequential block, and what NVC leaves of an `if`
        // whose condition it folded: the alternative taken, when it is more than one statement.
        case T_SEQUENCE:
            if (!declare(statement)) return Flow::Failed;
            return statements(statement);

        case T_FOR: {
            const std::optional<Folder::Range> range = frame.range(tree_range(statement, 0));
            if (!range || tree_decls(statement) != 1) return Flow::Failed;
            for (std::int64_t offset = 0; offset < range->length(); ++offset) {
                frame.bind(tree_decl(statement, 0),
                           range->ascending ? range->left + offset : range->left - offset);
                const Flow flow = statements(statement);
                if (flow == Flow::Continue) continue;
                if (!leaves(flow, statement)) return flow;
                if (flow == Flow::Exit) break;
            }
            return Flow::Continue;
        }

        case T_WHILE:
            for (;;) {
                if (++steps > MaxSteps) {
                    stopsAt(statement, FoldStop::Reason::TooLong);
                    return Flow::Failed;
                }
                if (tree_has_value(statement)) {
                    const std::optional<std::int64_t> holds = frame.integer(tree_value(statement));
                    if (!holds) return Flow::Failed;
                    if (*holds == 0) return Flow::Continue;
                }
                const Flow flow = statements(statement);
                if (flow == Flow::Continue) continue;
                if (!leaves(flow, statement)) return flow;
                if (flow == Flow::Exit) return Flow::Continue;
            }

        case T_EXIT:
        case T_NEXT: {
            if (tree_has_value(statement)) {
                const std::optional<std::int64_t> holds = frame.integer(tree_value(statement));
                if (!holds) return Flow::Failed;
                if (*holds == 0) return Flow::Continue;
            }
            label = tree_has_ident2(statement) ? tree_ident2(statement) : nullptr;
            return tree_kind(statement) == T_EXIT ? Flow::Exit : Flow::Next;
        }

        // An assertion that holds does nothing; one that fails would report, which folding
        // cannot.
        case T_ASSERT: {
            const std::optional<std::int64_t> holds = frame.integer(tree_value(statement));
            return holds && *holds != 0 ? Flow::Continue : Flow::Failed;
        }

        default: return Flow::Failed;
        }
    }

    /// The part of a composite variable a target designates: how it is laid out, and the offset of
    /// its bits in the whole.
    struct Part {
        tree_t variable = nullptr;
        Layout layout;
        std::uint64_t offset = 0;
    };

    /// What `target` designates: a composite variable, or a field, an element or a slice of one,
    /// and so on inward. Nothing for one outside its array, or whose indices do not fold.
    std::optional<Part> designated(tree_t target) const {
        switch (tree_kind(target)) {
        case T_REF: {
            if (!tree_has_ref(target)) return std::nullopt;
            tree_t variable = tree_ref(target);
            if (tree_kind(variable) == T_ALIAS) {
                std::optional<Part> part = designated(tree_value(variable));
                const std::optional<Folder::Range> bounds = frame.boundsOf(target);
                if (!part || !part->layout.isArray() || !part->layout.inner.empty() || !bounds
                    || bounds->length() != part->layout.index.length())
                    return std::nullopt;
                part->layout.index = *bounds;
                return part;
            }
            if (!own.contains(variable)) return std::nullopt;
            const std::optional<Layout> layout = declaredLayout(variable, frame);
            if (!layout || !layout->isComposite()) return std::nullopt;
            return Part{.variable = variable, .layout = *layout, .offset = 0};
        }

        case T_RECORD_REF: {
            std::optional<Part> part = designated(tree_value(target));
            if (!part || !part->layout.isRecord() || !tree_has_ref(target)) return std::nullopt;
            const unsigned position = tree_pos(tree_ref(target));
            if (position >= part->layout.fields.size()) return std::nullopt;
            part->offset += part->layout.fieldOffsets[position];
            Layout field = part->layout.fields[position];
            part->layout = std::move(field);
            return part;
        }

        // An element, at the offset its index has in the whole.
        case T_ARRAY_REF: {
            std::optional<Part> part = designated(tree_value(target));
            if (!part) return std::nullopt;
            for (unsigned index = 0; index < tree_params(target); ++index) {
                if (!part->layout.isArray()) return std::nullopt;
                const std::optional<std::int64_t> at =
                    frame.integer(tree_value(tree_param(target, index)));
                std::optional<Layout> element = elementLayout(part->layout, frame);
                if (!at || !element || *at < part->layout.index.low()
                    || *at > part->layout.index.high())
                    return std::nullopt;
                part->offset += static_cast<std::uint64_t>(part->layout.bitOffset(*at));
                part->layout = std::move(*element);
            }
            return part;
        }

        // A slice, at the offset its right bound has in the whole, as wide as it is.
        case T_ARRAY_SLICE: {
            std::optional<Part> part = designated(tree_value(target));
            const std::optional<Folder::Range> slice = frame.range(tree_range(target, 0));
            if (!part || !part->layout.isArray() || !part->layout.inner.empty() || !slice
                || slice->length() == 0 || slice->ascending != part->layout.index.ascending
                || slice->low() < part->layout.index.low()
                || slice->high() > part->layout.index.high())
                return std::nullopt;
            part->offset += static_cast<std::uint64_t>(part->layout.bitOffset(slice->right));
            part->layout.index = *slice;
            part->layout.storage = eir::Type::bits(static_cast<std::uint32_t>(slice->length())
                                                       * part->layout.elementBits,
                                                   false, false);
            return part;
        }

        default: return std::nullopt;
        }
    }

    /// The scalar variable `target` names whole, or null when it is anything else.
    [[nodiscard]] static tree_t scalarVariable(tree_t target) {
        if (tree_kind(target) != T_REF || !tree_has_ref(target)) return nullptr;
        tree_t declaration = tree_ref(target);
        if (tree_kind(declaration) == T_ALIAS) return scalarVariable(tree_value(declaration));
        return type_is_scalar(tree_type(declaration)) ? declaration : nullptr;
    }

    /// `target := value`, of a scalar variable, a composite one or a part of one.
    Flow assignment(tree_t target, tree_t value) {
        if (tree_t variable = scalarVariable(target)) {
            const std::optional<std::int64_t> scalar = frame.integer(value);
            if (!scalar || !own.contains(variable)) return Flow::Failed;
            frame.bind(variable, *scalar);
            return Flow::Continue;
        }
        // Assigning a null slice does nothing.
        if (tree_kind(target) == T_ARRAY_SLICE) {
            const std::optional<Folder::Range> slice = frame.range(tree_range(target, 0));
            const std::optional<Folder::Range> given = frame.boundsOf(value);
            if (slice && slice->length() == 0 && given && given->length() == 0)
                return Flow::Continue;
        }
        const std::optional<Part> part = designated(target);
        if (!part) return Flow::Failed;
        const std::optional<eir::BitVector> bits = constantBits(value, part->layout, frame);
        return bits && store(*part, *bits) ? Flow::Continue : Flow::Failed;
    }

    /// Gives `part` of a composite variable the value `bits`.
    bool store(const Part& part, const eir::BitVector& bits) {
        const eir::BitVector* current = frame.compositeOf(part.variable);
        if (current == nullptr || bits.width() != part.layout.storage.bitWidth()) return false;
        eir::BitVector updated = *current;
        eir::bitops::assignPartAt(updated.mutableRef(), bits.ref(), part.offset);
        frame.bindComposite(part.variable, std::move(updated));
        return true;
    }

    /// Runs the body of the procedure `statement` calls, over a copy of its parameters, and then
    /// gives the actuals of those it may change what it left in them (IEEE 1076 section 4.2.2.2).
    Flow procedureCall(tree_t statement) {
        if (!tree_has_ref(statement)) return Flow::Failed;
        tree_t declaration = tree_ref(statement);
        if (!hasVhdlBody(static_cast<subprogram_kind_t>(tree_subkind(declaration)))
            || depth >= MaxDepth)
            return Flow::Failed;
        tree_t body = subprogramBody(declaration);
        if (body == nullptr || tree_ports(body) != tree_ports(declaration)) return Flow::Failed;
        Folder bound = frame;
        if (!frame.bindParameters(statement, declaration, body, bound)) return Flow::Failed;

        // What the actuals designate is settled before the body runs: `p(i, v(i))` gives back the
        // element `i` chose at the call, whatever the body leaves in `i`.
        std::vector<Returned> given;
        for (unsigned index = 0; index < tree_ports(body); ++index) {
            tree_t parameter = tree_port(body, index);
            if (tree_subkind(parameter) == PORT_IN) continue;
            tree_t actual = Folder::actualOf(statement, declaration, index);
            if (actual == nullptr) continue;
            Returned target{.parameter = parameter, .variable = scalarVariable(actual), .part = {}};
            if (target.variable == nullptr) {
                std::optional<Part> part = designated(actual);
                if (!part) return Flow::Failed;
                target.part = std::move(*part);
            }
            given.push_back(std::move(target));
        }

        const Nested nested;
        ConstantRun run(statement, std::move(bound));
        run.steps = steps;
        for (unsigned index = 0; index < tree_ports(body); ++index)
            run.own.insert(tree_port(body, index));
        if (!run.declare(body) || run.statements(body) == Flow::Failed) return Flow::Failed;
        steps = run.steps;

        for (const Returned& target : given)
            if (!copyBack(run.frame, target)) return Flow::Failed;
        return Flow::Continue;
    }

    /// Where the value a procedure leaves in `parameter` goes: to the scalar `variable`, or to
    /// `part` of a composite one when that is null.
    struct Returned {
        tree_t parameter = nullptr;
        tree_t variable = nullptr;
        Part part;
    };

    /// Gives `target` the value its parameter has in `left`, what a procedure left its bindings as.
    bool copyBack(const Folder& left, const Returned& target) {
        const std::optional<std::int64_t> scalar = left.boundValue(target.parameter);
        if (target.variable != nullptr) {
            if (!scalar || !own.contains(target.variable)) return false;
            frame.bind(target.variable, *scalar);
            return true;
        }
        if (scalar) return store(target.part, encode(*scalar, target.part.layout.storage));
        const eir::BitVector* bits = left.compositeOf(target.parameter);
        return bits != nullptr && store(target.part, *bits);
    }

    Flow caseStatement(tree_t statement) {
        const std::optional<std::int64_t> selector = frame.integer(tree_value(statement));
        if (!selector) return Flow::Failed;
        for (unsigned index = 0; index < tree_stmts(statement); ++index) {
            tree_t alternative = tree_stmt(statement, index);
            for (unsigned choiceIndex = 0; choiceIndex < tree_choices(alternative); ++choiceIndex) {
                tree_t choice = tree_choice(alternative, choiceIndex);
                bool chosen = false;
                if (tree_has_name(choice)) {
                    const std::optional<std::int64_t> value = frame.integer(tree_name(choice));
                    if (!value) return Flow::Failed;
                    chosen = *value == *selector;
                } else if (tree_ranges(choice) > 0) {
                    const std::optional<Folder::Range> range = frame.range(tree_range(choice, 0));
                    if (!range) return Flow::Failed;
                    chosen = *selector >= range->low() && *selector <= range->high();
                } else {
                    chosen = true;
                }
                if (chosen) return statements(alternative);
            }
        }
        return Flow::Failed;
    }

    /// True when `flow`, an exit or a next, is one of `loop`'s: an unlabelled one, or one naming
    /// it. A labelled one naming a loop further out goes on out.
    bool leaves(Flow flow, tree_t loop) {
        if (flow != Flow::Exit && flow != Flow::Next) return false;
        if (label != nullptr && (!tree_has_ident(loop) || tree_ident(loop) != label)) return false;
        label = nullptr;
        return true;
    }

    Folder frame;

    /// The variables the run may change: those the body declares, and a procedure's parameters.
    /// Changing any other would have an effect that outlives the call, which folding it would lose.
    std::set<tree_t> own;

    tree_t running;
    tree_t result = nullptr;
    ident_t label = nullptr;
    std::uint64_t steps = 0;
};

} // namespace

std::optional<std::int64_t> Folder::constantCall(tree_t expression, tree_t declaration) const {
    type_t result = type_result(tree_type(declaration));
    if (!type_is_scalar(result)) return std::nullopt;
    std::optional<std::int64_t> value;
    returned(expression, [&value](tree_t returned, const Folder& frame) {
        value = frame.integer(returned);
        return value.has_value();
    });
    return value;
}

tree_t Folder::actualOf(tree_t call, tree_t declaration, unsigned index) {
    for (unsigned param = 0; param < tree_params(call); ++param) {
        tree_t association = tree_param(call, param);
        bool associated = false;
        if (tree_subkind(association) == P_POS) {
            associated = tree_pos(association) == index;
        } else {
            tree_t name = tree_name(association);
            associated = tree_kind(name) == T_REF && tree_has_ref(name)
                         && tree_ref(name) == tree_port(declaration, index);
        }
        if (associated && tree_kind(tree_value(association)) != T_OPEN)
            return tree_value(association);
    }
    return nullptr;
}

bool Folder::bindParameters(tree_t call, tree_t declaration, tree_t body, Folder& frame) const {
    // The declaration's parameters are what a named association names, and the body's are in the
    // same order.
    for (unsigned index = 0; index < tree_ports(declaration); ++index) {
        tree_t formal = tree_port(declaration, index);
        tree_t actual = actualOf(call, declaration, index);
        if (actual == nullptr && tree_has_value(formal)) actual = tree_value(formal);
        if (actual == nullptr) return false;

        tree_t parameter = tree_port(body, index);
        type_t type = tree_type(parameter);
        const bool in = tree_subkind(parameter) != PORT_OUT;
        const bool held =
            tree_class(parameter) == C_CONSTANT || tree_class(parameter) == C_VARIABLE;
        if (held && type_is_scalar(type)) {
            const std::optional<std::int64_t> value = in ? integer(actual) : left(type);
            if (!value) return false;
            frame.bind(parameter, *value);
        } else if (held && type_is_array(type)) {
            // A parameter of a constrained type has its type's bounds, whatever its actual's are.
            const std::optional<Range> given = constantBounds(actual, type, *this);
            const std::optional<Range> own = frame.rangeOf(type);
            const std::optional<Range> bounds = own ? own : given;
            if (!bounds || (given && given->length() != bounds->length())) return false;
            frame.bindBounds(parameter, *bounds);
            const Ranges elements = elementBoundsOf(actual);
            if (!elements.empty()) frame.bindElementBounds(parameter, elements);
            const std::optional<Layout> layout =
                bounds->length() == 0 ? std::nullopt
                                      : arrayLayout(*bounds, type_elem(type), *this, {}, elements);
            if (!layout) continue;
            std::optional<eir::BitVector> bits =
                in ? constantBits(actual, *layout, *this) : defaultBits(type, *layout, *this);
            if (!bits) return false;
            frame.bindComposite(parameter, std::move(*bits));
        } else if (held && type_is_record(type)) {
            const std::optional<Layout> layout = layoutOf(type, frame);
            if (!layout) return false;
            std::optional<eir::BitVector> bits =
                in ? constantBits(actual, *layout, *this) : defaultBits(type, *layout, *this);
            if (!bits) return false;
            frame.bindComposite(parameter, std::move(*bits));
        } else {
            // Of a procedure's, its call is what the run stops at.
            if (tree_kind(call) == T_FCALL)
                FoldTrace::record(call, nullptr, FoldStop::Reason::ParameterType);
            return false;
        }
    }
    return true;
}

bool Folder::returned(tree_t call,
                      const std::function<bool(tree_t value, const Folder& frame)>& use) const {
    if (tree_kind(call) != T_FCALL || !tree_has_ref(call)) return false;
    tree_t declaration = tree_ref(call);
    const tree_kind_t kind = tree_kind(declaration);
    if (kind != T_FUNC_DECL && kind != T_FUNC_BODY) return false;
    if (!hasVhdlBody(static_cast<subprogram_kind_t>(tree_subkind(declaration)))) return false;
    // Each refusal below tells a trace listening why (`FoldTrace`).
    const auto stops = [call](FoldStop::Reason reason) {
        FoldTrace::record(call, nullptr, reason);
        return false;
    };
    if (depth >= MaxDepth) return stops(FoldStop::Reason::TooDeep);
    tree_t body = subprogramBody(declaration);
    if (body == nullptr || tree_ports(body) != tree_ports(declaration))
        return stops(FoldStop::Reason::NoBody);
    const bool outermost = depth == 0;

    // The body sees what the caller sees, an architecture's generics among it, and its own
    // parameters.
    Folder frame = *this;
    if (!bindParameters(call, declaration, body, frame)) return false;

    const Nested nested;
    ConstantRun run(call, std::move(frame));
    if (!run.declare(body)) return false;
    if (const Flow flow = run.statements(body); flow != Flow::Return) {
        return flow == Flow::Failed ? false : stops(FoldStop::Reason::NoReturn);
    }
    if (!use(run.value(), run.bindings())) return false;

    // What an earlier call left is no reason for a fold that goes on to fail, since this one
    // folded where it was tried instead.
    if (outermost) FoldTrace::forget();
    return true;
}

std::optional<std::int64_t> Folder::applyToArray(tree_t declaration, const eir::BitVector& elements,
                                                 const Range& bounds) const {
    tree_t body = subprogramBody(declaration);
    if (body == nullptr || tree_kind(body) != T_FUNC_BODY || tree_ports(body) != 1
        || depth >= MaxDepth)
        return std::nullopt;
    Folder frame = *this;
    tree_t parameter = tree_port(body, 0);
    frame.bindBounds(parameter, bounds);
    frame.bindComposite(parameter, elements);

    const Nested nested;
    ConstantRun run(nullptr, std::move(frame));
    if (!run.declare(body) || run.statements(body) != Flow::Return) return std::nullopt;
    return run.bindings().integer(run.value());
}

namespace {

/// The value `bits`, at most 64 of them, hold as a scalar of `type`, as `encode` made them.
std::int64_t decoded(const eir::BitVector& bits, type_t type) {
    const std::uint64_t raw = bits.ref().toUInt64();
    if (!isSignedScalar(type) || bits.width() == 64) return static_cast<std::int64_t>(raw);
    const std::uint64_t sign = std::uint64_t{1} << (bits.width() - 1);
    return static_cast<std::int64_t>((raw ^ sign) - sign);
}

} // namespace

std::optional<std::int64_t> Folder::element(tree_t expression) const {
    tree_t prefix = tree_value(expression);
    // An element of anything else that is static: `a(i)(j)`, `m(i, j)`, `r.f(i)` or `f(x)(i)`.
    if (tree_kind(prefix) != T_REF || !tree_has_ref(prefix) || tree_params(expression) != 1) {
        const std::optional<StaticValue> value = staticValue(expression, *this);
        if (!value || value->layout.isComposite()) return std::nullopt;
        return decoded(value->bits, tree_type(expression));
    }
    // An array bound here, or a constant's value, the array of a generate statement's conditions
    // say.
    tree_t declaration = tree_ref(prefix);
    const eir::BitVector* bits = compositeOf(declaration);
    const std::optional<Range> folded = boundsOf(prefix);
    std::optional<eir::BitVector> value;
    tree_t constant = constantValue(declaration);
    if (bits == nullptr && folded && folded->length() > 0 && constant != nullptr) {
        // By its name, since that is what a package constant's bits are kept by.
        if (tree_kind(declaration) == T_CONST_DECL) constant = prefix;
        type_t type = tree_type(declaration);
        if (const std::optional<Layout> layout =
                arrayLayout(*folded, type_elem(type), *this, {}, elementBoundsOf(prefix)))
            value = constantBits(constant, *layout, *this);
        if (value) bits = &*value;
    }
    const std::optional<std::int64_t> index = integer(tree_value(tree_param(expression, 0)));
    if (bits == nullptr || !folded || !index) return std::nullopt;
    const Range bounds = *folded;
    const std::int64_t position = *index;
    if (position < bounds.low() || position > bounds.high()) return std::nullopt;

    // The left element is in the highest bits.
    const auto length = static_cast<std::uint64_t>(bounds.length());
    if (length == 0 || bits->width() % length != 0) return std::nullopt;
    const std::uint64_t elementBits = bits->width() / length;
    if (elementBits == 0 || elementBits > 64) return std::nullopt;
    const auto fromRight = static_cast<std::uint64_t>(bounds.ascending ? bounds.right - position
                                                                       : position - bounds.right);
    eir::BitVector one(static_cast<std::uint32_t>(elementBits));
    eir::bitops::partSelectAt(one.mutableRef(), bits->ref(),
                              static_cast<std::uint32_t>(fromRight * elementBits));
    return decoded(one, tree_type(expression));
}

// --- why a constant call did not fold ------------------------------------------

FoldTrace::FoldTrace() noexcept : outer(listening) {
    listening = this;
}

FoldTrace::~FoldTrace() {
    listening = outer;
}

void FoldTrace::record(tree_t call, tree_t at, FoldStop::Reason reason) noexcept {
    if (listening == nullptr || listening->stopped || call == nullptr) return;
    listening->stopped = FoldStop{.call = call, .at = at, .reason = reason};
}

void FoldTrace::forget() noexcept {
    if (listening != nullptr) listening->stopped.reset();
}

} // namespace enzan::frontend::vhdl

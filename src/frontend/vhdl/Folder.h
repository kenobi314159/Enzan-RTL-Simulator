// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "eir/BitVector.h"
#include "frontend/vhdl/NvcApi.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace enzan::frontend::vhdl {

/// True when a subprogram of `kind` is VHDL with a body, rather than one the language predefines:
/// a design's own, and the IEEE packages', whatever NVC marks them with.
[[nodiscard]] constexpr bool hasVhdlBody(subprogram_kind_t kind) noexcept {
    return kind == S_USER || kind == S_IEEE_MISC || (kind >= S_IEEE_AND && kind <= S_IEEE_NOT);
}

/// Sets whether the IEEE packages' own warnings are reported, which `nvc.sim_pkg.ieee_no_warning`
/// folds to the opposite of, for the translation this process runs: one design's, in a child of
/// its own.
void setIeeeWarnings(bool reported) noexcept;

/// The integer arithmetic folded since the last call whose result did not fit its type, each once,
/// in the order it was met. Its value wraps, which the standard makes an error.
[[nodiscard]] std::vector<tree_t> takeOverflows();

/// The body of the subprogram `declaration` declares: itself when it is one, and otherwise the one
/// its package body or its declarative region holds. Null when the body has not been analysed, and
/// for a foreign subprogram, whose body only stands in for what NVC's runtime does.
[[nodiscard]] tree_t subprogramBody(tree_t declaration);

/// True when the subprogram `declaration` declares is foreign: implemented by NVC's runtime, as
/// an attribute `foreign` specified where it is declared or beside its body says.
[[nodiscard]] bool isForeign(tree_t declaration);

/// The expression `declaration`, a constant or an alias, stands for: its own value, or a deferred
/// constant's in its full declaration in the package body (IEEE 1076 section 6.4.2.2). Null for
/// anything else, and for a deferred constant whose package body has not been analysed.
[[nodiscard]] tree_t constantValue(tree_t declaration);

/// True when `declaration` is a constant declared directly in a package, or in its body, that has
/// no generics. Its value is then the same wherever it is folded, whatever is bound there, so it is
/// computed once and kept for the rest of the process, which translates one design. Computing it at
/// every use would take time exponential in how deep the constants of a package build on each other
/// through functions.
[[nodiscard]] bool isPackageConstant(tree_t declaration);

/// How many overflows `takeOverflows` would return. A value whose folding raises it is not kept,
/// so that each use of it is still warned of.
[[nodiscard]] std::size_t overflowCount() noexcept;

/// Evaluates VHDL's static expressions: the values of generics, constants, bounds and delays that
/// the adapter has to know rather than compute at run time.
///
/// NVC's analysis folds what it can without running anything, and leaves the rest to its
/// evaluator, which is the part of NVC Enzan replaces (third_party/nvc-analysis) — so `-1`,
/// `WIDTH - 1` and `integer'high` all arrive unfolded, and this is where they are folded.
///
/// Discrete and physical values only, as positions and as counts of the primary unit, which is
/// what ranges, generics of the common kinds and delays are. Anything else is "not static" here,
/// and the caller either computes it at run time or reports it.
class Folder {
public:
    /// Values of generics, by declaration: an instance's, which the hierarchy walk binds. A
    /// subprogram's specialisation binds the parameters its bounds depend on here too.
    using Generics = std::map<tree_t, std::int64_t>;

    Folder() = default;

    explicit Folder(Generics bound) : generics(std::move(bound)) {}

    /// Binds `declaration`, a generic, a parameter or a variable, to `value`.
    void bind(tree_t declaration, std::int64_t value) { generics[declaration] = value; }

    /// Forgets what `declaration` is bound to: a variable assigned what does not fold.
    void unbind(tree_t declaration) { generics.erase(declaration); }

    /// What `declaration` is bound to, when it is.
    [[nodiscard]] std::optional<std::int64_t> boundValue(tree_t declaration) const {
        const auto bound = generics.find(declaration);
        return bound == generics.end() ? std::nullopt : std::optional(bound->second);
    }

    /// Binds `declaration`, a generic of an array type, to the bits of its value.
    void bindComposite(tree_t declaration, eir::BitVector bits) {
        composites.insert_or_assign(declaration, std::move(bits));
    }

    /// Binds everything `other` binds as well, replacing what both bind: an instance's generics
    /// where the instance is, so that its ports' bounds fold there.
    void absorb(const Folder& other) {
        for (const auto& [declaration, value] : other.generics)
            generics.insert_or_assign(declaration, value);
        for (const auto& [declaration, bits] : other.composites)
            composites.insert_or_assign(declaration, bits);
        for (const auto& [declaration, bounds] : other.objectBounds)
            objectBounds.insert_or_assign(declaration, bounds);
        for (const auto& [declaration, bounds] : other.elementBounds)
            elementBounds.insert_or_assign(declaration, bounds);
    }

    /// Binds `declaration` to whatever `source` binds `bound` to: its value, its bits or its
    /// bounds, as an entity's generic takes its component's. False when `source` binds none.
    bool bindAs(tree_t declaration, const Folder& source, tree_t bound) {
        bool any = false;
        if (const auto value = source.generics.find(bound); value != source.generics.end()) {
            generics.insert_or_assign(declaration, value->second);
            any = true;
        }
        if (const auto bits = source.composites.find(bound); bits != source.composites.end()) {
            composites.insert_or_assign(declaration, bits->second);
            any = true;
        }
        if (const auto range = source.objectBounds.find(bound);
            range != source.objectBounds.end()) {
            objectBounds.insert_or_assign(declaration, range->second);
            any = true;
        }
        if (const auto range = source.elementBounds.find(bound);
            range != source.elementBounds.end()) {
            elementBounds.insert_or_assign(declaration, range->second);
            any = true;
        }
        return any;
    }

    /// The bits an array generic is bound to, or null when it is not one bound here.
    [[nodiscard]] const eir::BitVector* compositeOf(tree_t declaration) const {
        const auto found = composites.find(declaration);
        return found == composites.end() ? nullptr : &found->second;
    }

    /// The value of `expression`, or nothing when it is not one this can fold.
    [[nodiscard]] std::optional<std::int64_t> integer(tree_t expression) const;

    /// A range as written: its left and right bounds, and which way it runs.
    struct Range {
        std::int64_t left = 0;
        std::int64_t right = 0;
        bool ascending = true;

        [[nodiscard]] std::int64_t low() const noexcept { return ascending ? left : right; }

        [[nodiscard]] std::int64_t high() const noexcept { return ascending ? right : left; }

        /// How many values it holds, which is zero for a null range such as `1 to 0`, and at most
        /// the largest 64-bit integer for one spanning every 64-bit value.
        [[nodiscard]] std::int64_t length() const noexcept {
            if (high() < low()) return 0;
            const std::uint64_t span =
                static_cast<std::uint64_t>(high()) - static_cast<std::uint64_t>(low());
            return span >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                       ? std::numeric_limits<std::int64_t>::max()
                       : static_cast<std::int64_t>(span) + 1;
        }
    };

    /// The bounds of an array's elements, of theirs where they are arrays of arrays, and so on,
    /// from the outside in: what an object of a type that leaves some of them open takes from its
    /// context, as `slv_array_2d_t`'s two levels are. Empty where the type gives them.
    using Ranges = std::vector<Range>;

    /// `range`, a T_RANGE, folded, or nothing when either bound is not static.
    [[nodiscard]] std::optional<Range> range(tree_t range) const;

    /// `minuend - subtrahend` where the difference folds though neither does: the bounds of a
    /// slice that moves with a value only the run knows, `(i + 1) * 8 - 1 downto i * 8`, are eight
    /// apart whatever `i` is. Each is folded into a sum of a constant and multiples of what does
    /// not fold, so the difference is static exactly when those multiples cancel, rather than
    /// when a few values of them happen to agree. Nothing for anything else.
    [[nodiscard]] std::optional<std::int64_t> difference(tree_t minuend, tree_t subtrahend) const;

    /// The range of `type`'s dimension `dimension`: a scalar type's own, or an array's index.
    [[nodiscard]] std::optional<Range> rangeOf(type_t type, unsigned dimension = 0) const;

    /// The direction of a scalar subtype, even when its bounds are known only at run time.
    [[nodiscard]] std::optional<bool> scalarAscending(type_t type) const;

    /// `type`'s left bound: the value an object of it starts with when it says nothing else
    /// (IEEE 1076 section 6.4.2.2).
    [[nodiscard]] std::optional<std::int64_t> left(type_t type) const;

    [[nodiscard]] const Generics& bindings() const noexcept { return generics; }

    /// Runs `call`, a call of a function of the design whose arguments fold, as the adapter runs a
    /// constant function, and gives `use` the expression its `return` names with the
    /// bindings to fold it in, its parameters' and variables' values: a scalar's value or an
    /// array's elements are folded from those. The call still counts as running while `use`
    /// folds, so a recursion through the value is bounded too. False when the call does not fold,
    /// or `use` returns false.
    ///
    /// An impure function folds as a pure one does. What it reads of the run, a signal or `now`,
    /// does not fold, and it stops at what would change anything but its own variables, so one that
    /// folds is one that did not use being impure.
    bool returned(tree_t call,
                  const std::function<bool(tree_t value, const Folder& frame)>& use) const;

    /// The scalar result of `declaration`, a function of one array parameter, run as a constant
    /// function on `elements`, laid out as an array of `bounds` is; nothing when it does not fold.
    /// How a resolution function is proven to return a lone driver's value.
    [[nodiscard]] std::optional<std::int64_t>
    applyToArray(tree_t declaration, const eir::BitVector& elements, const Range& bounds) const;

    /// Gives `declaration`, an object of an unconstrained array type, the bounds it takes from its
    /// context: a parameter's from the actual of the call, so that `l'length` folds.
    void bindBounds(tree_t declaration, const Range& bounds) { objectBounds[declaration] = bounds; }

    /// Gives `declaration`, an object of an array type whose element type is an unconstrained
    /// array, the bounds each of its elements takes from its context, so that `a(0)'length` folds.
    void bindElementBounds(tree_t declaration, const Ranges& bounds) {
        elementBounds[declaration] = bounds;
    }

    /// What `bindElementBounds` gave `declaration`; empty when it gave nothing.
    [[nodiscard]] Ranges elementBoundOf(tree_t declaration) const {
        const auto found = elementBounds.find(declaration);
        return found == elementBounds.end() ? Ranges{} : found->second;
    }

    /// The bounds of the elements of the static array `expression`, those its type gives or, where
    /// it leaves them open, its value's; empty when they are not arrays, or do not fold.
    [[nodiscard]] Ranges elementBoundsOf(tree_t expression) const;

    /// The bounds of dimension `dimension` of the array `name` designates: those bound to the
    /// object it names, or its subtype's.
    [[nodiscard]] std::optional<Range> boundsOf(tree_t name, unsigned dimension = 0) const;

    /// The bounds `declaration`, of an unconstrained array type, was given by `bindBounds`, if it
    /// was given any: a generic's, from its value.
    [[nodiscard]] std::optional<Range> boundOf(tree_t declaration) const {
        const auto found = objectBounds.find(declaration);
        if (found == objectBounds.end()) return std::nullopt;
        return found->second;
    }

    /// Binds the parameters of `body`, the body of the subprogram `declaration`, in `frame` as
    /// `call`, a function's or a procedure's, gives them: each its actual's value or its default,
    /// and one of mode `out` its type's default value. False when one does not fold.
    [[nodiscard]] bool bindParameters(tree_t call, tree_t declaration, tree_t body,
                                      Folder& frame) const;

    /// The actual `call` gives the parameter `index` of `declaration`, or null where it gives none:
    /// one left out or `open`, or one associated in parts.
    [[nodiscard]] static tree_t actualOf(tree_t call, tree_t declaration, unsigned index);

private:
    /// An integer expression as a constant plus a multiple of each expression in it that does not
    /// fold and is not a sum itself: a name, or a call of a pure function.
    struct Linear {
        std::int64_t constant = 0;
        std::vector<std::pair<tree_t, std::int64_t>> multiples;
    };

    /// `expression` as a `Linear`: what folds, a name, a call, and sums, differences, negations
    /// and products by a constant of those. Nothing for anything else, and on overflow.
    [[nodiscard]] std::optional<Linear> linear(tree_t expression) const;

    /// Adds `multiple` times `term` to `form`, to the multiple of the same value where it has
    /// one. False on overflow.
    [[nodiscard]] bool addTerm(Linear& form, tree_t term, std::int64_t multiple) const;

    /// Whether `left` and `right` are one value wherever one expression holds both: the same
    /// name, part of an object, or call of a pure function on the same values.
    [[nodiscard]] bool sameValue(tree_t left, tree_t right) const;

    /// The bounds of an array aggregate whose choices are all named and static.
    [[nodiscard]] std::optional<Range> aggregateBounds(tree_t aggregate) const;

    [[nodiscard]] std::optional<std::int64_t> call(tree_t expression) const;

    /// A predefined operator of a real type applied to `operands`, real codes, or an integer's
    /// for an exponent.
    [[nodiscard]] static std::optional<std::int64_t>
    realCall(subprogram_kind_t kind, const std::vector<std::int64_t>& operands);

    /// A call of a pure function of the design with a scalar result, run on its arguments'
    /// values.
    [[nodiscard]] std::optional<std::int64_t> constantCall(tree_t expression,
                                                           tree_t declaration) const;

    /// An element of an array bound here, a parameter of a constant function given a static
    /// array.
    [[nodiscard]] std::optional<std::int64_t> element(tree_t expression) const;
    [[nodiscard]] std::optional<std::int64_t> attribute(tree_t expression) const;
    [[nodiscard]] std::optional<std::int64_t> reference(tree_t expression) const;

    Generics generics;
    std::map<tree_t, eir::BitVector> composites;
    std::map<tree_t, Range> objectBounds;
    std::map<tree_t, Ranges> elementBounds;
};

/// Where a constant call that did not fold stopped.
///
/// A generate statement's range, a generic's value and the bounds of a port are static by the
/// language, which NVC's analysis checks, so when one does not fold here it is because a call in
/// it ran into something the adapter does not run yet. Calling such a value "not static" would
/// send the reader looking for a mistake of their own; what they need is which call stopped, and
/// where in it.
struct FoldStop {
    /// What stopped the call.
    enum class Reason : std::uint8_t {
        /// `at` is a statement the run does not run: a report, a call of a predefined procedure.
        Statement,
        /// `at` is a declaration the run does not run.
        Declaration,
        /// `at`, a statement or a declaration, needs a value that did not fold.
        Value,
        /// `at` is an assertion that did not fold to holding.
        Assertion,
        /// `at` is a variable of a type the run does not hold.
        VariableType,
        /// The run reached its bound on statements at `at`.
        TooLong,
        /// Calls nest deeper than the run's bound.
        TooDeep,
        /// The function's body has not been analysed.
        NoBody,
        /// The function takes a parameter of a type the run does not hold.
        ParameterType,
        /// The body ended without a `return`.
        NoReturn,
    };

    /// The call that did not fold.
    tree_t call = nullptr;

    /// The statement or declaration of its body it stopped at, or null when it never ran.
    tree_t at = nullptr;

    Reason reason = Reason::Value;
};

/// Keeps, while it lives, where the last constant call that did not fold stopped.
///
/// One is made around a fold whose failure is reported, and the report reads `stop`. Nothing is
/// kept while none lives, so a fold whose failure only means another way is tried costs nothing
/// more. A call that folds forgets what an earlier one left, so what remains describes a call that
/// the failing fold depends on. One made while another lives keeps its own, and the outer one sees
/// nothing of it.
class FoldTrace {
public:
    FoldTrace() noexcept;
    FoldTrace(const FoldTrace&) = delete;
    FoldTrace& operator=(const FoldTrace&) = delete;
    FoldTrace(FoldTrace&&) = delete;
    FoldTrace& operator=(FoldTrace&&) = delete;
    ~FoldTrace();

    [[nodiscard]] const std::optional<FoldStop>& stop() const noexcept { return stopped; }

    /// Records why `call` stopped, unless the trace listening holds a reason already: the first is
    /// the innermost, since a call that stops makes everything running it stop after it.
    static void record(tree_t call, tree_t at, FoldStop::Reason reason) noexcept;

    /// Forgets what the trace listening holds: a call has folded after all.
    static void forget() noexcept;

private:
    FoldTrace* outer = nullptr;
    std::optional<FoldStop> stopped;
};

} // namespace enzan::frontend::vhdl

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/SourceLocation.h"
#include "eir/BitVector.h"
#include "eir/Instruction.h"
#include "eir/Module.h"
#include "eir/Process.h"
#include "eir/Type.h"
#include "frontend/vhdl/Folder.h"
#include "frontend/vhdl/NvcApi.h"
#include "frontend/vhdl/Types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace enzan::frontend::vhdl {

/// The shape a call gives the subprogram it calls, one entry per formal parameter in order: the
/// bounds of an array actual, and the value of a scalar one when it is static.
///
/// A subprogram is translated once per shape it is called with, so that inside it the bounds of its
/// unconstrained parameters are static, as everything an EIR body holds has to be: `l'length`
/// folds, and a guard for a null array that cannot be one folds away with it. A scalar's value is
/// part of the shape only when the subprogram's bounds depend on it, as `to_unsigned(arg, size)`'s
/// result does on `size`; which those are is the callee's to say.
struct Shape {
    std::vector<std::optional<Folder::Range>> bounds;
    std::vector<std::optional<std::int64_t>> values;

    /// For a parameter whose type's element is an unconstrained array, its elements' bounds.
    std::vector<Folder::Ranges> elementBounds;

    /// For a string parameter whose actual's length only the run knows, the direction it runs:
    /// the body is made for any length, and takes a string in the kernel's scratch.
    std::vector<std::optional<bool>> runTimeStrings;
};

/// A subprogram specialised for one shape: where a call finds it, and what its parameters and its
/// result are.
struct Callee {
    std::string definition;
    std::string name;
    std::vector<Layout> parameters;
    std::vector<eir::ParameterMode> modes;

    /// A function's result; a procedure has none.
    std::optional<Layout> result;
};

/// What a body translator needs from the definition it is translated into: an architecture's, or
/// a package's.
///
/// An interface, as the SystemVerilog frontend's `ModuleContext` is, so that statement and
/// expression translation stays apart from the hierarchy walk: the definition's side owns the
/// objects, the generics and the subprograms, and the body asks for them.
class DefinitionScope {
public:
    DefinitionScope() = default;
    DefinitionScope(const DefinitionScope&) = delete;
    DefinitionScope& operator=(const DefinitionScope&) = delete;
    DefinitionScope(DefinitionScope&&) = delete;
    DefinitionScope& operator=(DefinitionScope&&) = delete;
    virtual ~DefinitionScope() = default;

    /// The EIR object holding `declaration`, a signal, a port of this architecture's entity or a
    /// shared variable, or nothing when it has none. A signal or a shared variable of a package,
    /// which is one however many units use it, gets its object the first time it is asked for.
    [[nodiscard]] virtual std::optional<std::uint32_t> objectFor(tree_t declaration) = 0;

    /// Static evaluation, with this instance's generics bound.
    [[nodiscard]] virtual const Folder& folder() const = 0;

    [[nodiscard]] virtual SourceLocation locate(tree_t where) const = 0;

    /// Reports a construct the adapter does not translate yet.
    virtual void unsupported(tree_t where, std::string_view what) = 0;

    /// Reports `what`, an error the standard says a design may not have, that only the generics'
    /// values show.
    virtual void illegal(tree_t where, std::string_view what) = 0;

    /// Reports what translating `where` changed of what the design says, as a warning.
    virtual void warn(tree_t where, std::string_view what) = 0;

    /// Reports a process that contains no `wait`, and so would never give the simulation back.
    virtual void reportNeverWaits(tree_t process) = 0;

    /// The definition being built, for the types of its objects.
    [[nodiscard]] virtual const eir::ModuleDefinition& definition() const = 0;

    /// Where in this definition `declaration` is declared, as `'path_name` writes it after the
    /// instance: `g(0):b:` inside a generate statement and a block, and nothing more in the entity
    /// and the architecture. A process, a block or an iteration of a generate statement is the
    /// region it opens, so its path ends with its own label: `g(0):b:p:`. Nothing when it is
    /// declared outside this definition's regions, in a package or a subprogram.
    [[nodiscard]] virtual std::optional<std::string> regionOf(tree_t declaration) const = 0;

    /// The unit EIR's delays count, as a power of ten of a second.
    [[nodiscard]] virtual std::int8_t timeUnitExponent() const = 0;

    /// The subprogram `declaration` specialised for `shape`, translated into the definition it
    /// belongs to the first time it is asked for: a package's subprogram into the package's, and
    /// one of an architecture into this one. Nothing, having reported why, when it cannot be.
    [[nodiscard]] virtual std::optional<Callee> callee(tree_t declaration, const Shape& shape,
                                                       tree_t where) = 0;
};

/// What specialising a subprogram for a shape gives it: the bindings that make its bounds
/// static, and each parameter's layout.
struct SubprogramBindings {
    Folder folder;
    std::vector<Layout> parameters;
};

/// The parameters of a subprogram whose values its specialisations are made for.
struct ShapeParameters {
    /// Those its bounds depend on: named in the constraints of what it declares, in the values of
    /// the constants those name, or in the values of its array constants. A call has to give each a
    /// static value.
    std::vector<bool> required;

    /// Those that reach the bounds of what it calls, in an actual or through a variable an actual
    /// names, which only a value of theirs makes static: `deser(v, items, v'length / items)`; its
    /// scalar constants; or the `if` that picks which `return` gives the result its length. A
    /// call gives each the value it has where it has one, and the specialisation is made without
    /// it otherwise.
    std::vector<bool> wanted;
};

/// What `shapeParameters` has found, by body: a search follows calls, and each callee's answer is
/// the same wherever it is called from.
using ShapeCache = std::map<tree_t, ShapeParameters>;

/// The parameters of `body`, a subprogram, whose values its specialisations are made for.
[[nodiscard]] const ShapeParameters& shapeParameters(tree_t body, ShapeCache& cache);

/// Translates one VHDL process into an EIR process, or one subprogram, specialised for a shape,
/// into an EIR subprogram.
///
/// Produces EIR-B directly from NVC's tree, as the SystemVerilog frontend does from slang's: names
/// and types are resolved and every concurrent statement is already a process (NVC rewrites a
/// concurrent assignment into the process IEEE 1076 section 11.6 says it is equivalent to), so what
/// is left is lowering statements to blocks and expressions to registers.
///
/// The process is a loop, as VHDL's is: its declarations are initialised once, on entry, and its
/// statements then run round for ever, giving the simulation back only at a `wait` (IEEE 1076
/// section 11.3). A process with a sensitivity list arrives with the equivalent `wait on` at its
/// end.
///
/// Its variables are registers. A process's frame lasts as long as the process, so a register
/// keeps its value from one resumption to the next as a variable has to.
///
/// A construct it cannot translate is reported and the process abandoned, never emitted in part: a
/// process missing a statement simulates and gives a wrong answer.
class BodyTranslator {
public:
    /// A translator of the process `statement`.
    BodyTranslator(DefinitionScope& scope, tree_t statement, std::string name);

    /// A translator of the subprogram `body`, specialised as `specialisation` says.
    BodyTranslator(DefinitionScope& scope, tree_t body, std::string name,
                   SubprogramBindings specialisation);

    /// The translated process, or nothing having reported why.
    std::optional<eir::Process> translate();

    /// How the formal end of a port association reads: the generics it folds with, and the port it
    /// names, which stands for the object the association's process is given.
    struct FormalScope {
        const Folder* folder = nullptr;
        tree_t port = nullptr;
    };

    /// A process that keeps one end of a port association equal to the other, for a port
    /// associated in parts or with something other than a whole signal: `target <= value`, then a
    /// wait on whatever that read, over and over. A null end is the whole of the port, which is
    /// `portObject` here, laid out as `portLayout`; a formal naming part of the port names part of
    /// that object.
    ///
    /// When `seed` holds a value, the port object's initial one, the bits the association gives the
    /// target at the start are spliced into it where they can be known statically: the actual's
    /// initial value or its static value.
    ///
    /// The formal is written against the instantiated unit's declarations and the actual against
    /// the instantiating architecture's, which for a unit that instantiates itself are the very
    /// same declarations bound to different objects and values. So the formal, the target when
    /// `formalIsTarget` and the value otherwise, is read in `formal`, when that is given, and the
    /// actual in this body's scope.
    std::optional<eir::Process>
    translateAssociation(tree_t target, tree_t value, std::uint32_t portObject,
                         const Layout& portLayout, std::optional<eir::BitVector>* seed,
                         const FormalScope* formal = nullptr, bool formalIsTarget = true);

    /// The translated subprogram and its result's layout, or nothing having reported why.
    struct Translated {
        eir::Subprogram subprogram;
        std::optional<Layout> result;
    };

    /// Calls `known` with a function's result layout as soon as it is known, before what its
    /// body calls is translated, which may be the function again.
    std::optional<Translated>
    translateSubprogram(const std::function<void(const Layout& result)>& known);

    // --- operators of std_logic_1164 and numeric_std, run natively --------------------------

    /// What one parameter of such an operator is: a vector of std_ulogic that is only a vector,
    /// one that is a number, unsigned or signed, or an integer.
    enum class NativeParameter : std::uint8_t { Other, Logic, Unsigned, Signed, Integer };

    enum class NativeOp : std::uint8_t {
        And,
        Or,
        Nand,
        Nor,
        Xor,
        Xnor,
        Not,
        Add,
        Subtract,
        Multiply,
        Negate,
        Equal,
        NotEqual,
        Less,
        LessEqual,
        Greater,
        GreaterEqual,
        ToInteger,
        ToUnsigned,
        ToSigned,
        Resize,
        ShiftLeft,
        ShiftRight,
    };

    /// An operator of the IEEE packages that a call computes in a few instructions instead of
    /// running its body, which is a loop over its operands' elements.
    struct Native {
        NativeOp op = NativeOp::And;
        std::array<NativeParameter, 2> parameters = {NativeParameter::Other,
                                                     NativeParameter::Other};
        unsigned count = 0;

        /// True of the operators on `signed`, whose extensions and comparisons are signed.
        bool isSigned = false;
    };

private:
    /// A translated value: the register holding it, and its type in EIR and in VHDL.
    struct Value {
        std::uint32_t reg = 0;
        eir::Type type;
        type_t vhdlType = nullptr;

        /// The bounds and the elements of an array value, which a scalar's leaves empty.
        Layout layout;
    };

    /// What a name designates: a signal, a port or a variable, or a part of one, an element or a
    /// slice, through indices that may be known only at run time.
    struct Place {
        /// A variable, or else a signal or a port. A variable is in the register `variable` holds,
        /// but a shared one, like a signal, is the object `objectIndex`: what one process assigns
        /// it, every other reads at once.
        bool isVariable = false;
        bool isShared = false;
        Value variable;
        std::uint32_t objectIndex = 0;

        /// How the part designated is laid out, and where its bits start in the whole: from a
        /// static offset, or from the 64-bit register `offset` holds.
        Layout layout;
        std::int64_t staticOffset = 0;
        std::optional<Value> offset;
        bool whole = true;

        /// Where `offset` is known only at run time, the bits the part lies within whatever it is:
        /// the static part around it, a field say, from `withinLow`, `withinWidth` wide. A width
        /// of zero is the whole object.
        std::int64_t withinLow = 0;
        std::uint32_t withinWidth = 0;

        /// True for a null slice, which designates nothing: assigning it does nothing, as VHDL has
        /// it, and the adapter has no value to read from it.
        bool empty = false;

        /// True for an element or a slice outside the bounds of its array, which is `empty` too:
        /// the run fails where it reaches the code naming it, and reading it gives zeros that
        /// nothing goes on to use.
        bool outside = false;

        /// True for a slice whose bounds only the run knows (`slidingSlice`). Its layout is
        /// indexed from 0 rather than by its bounds, so nothing may be selected within it.
        bool slides = false;
    };

    /// A subprogram translated into this body rather than called: where its `return` goes, and the
    /// register it leaves a function's result in, made at its first `return`.
    struct Inlined {
        tree_t body = nullptr;
        std::uint32_t exitBlock = 0;
        std::optional<Value> result;

        /// For a function whose string result has a length only the run shows, the register of
        /// the line its `return`s write into instead.
        std::optional<std::uint32_t> lineSink;

        /// The mark of the kernel's scratch taken before the first string of run-time length the
        /// subprogram declares, released to as it returns.
        std::optional<Value> scratchMark;
    };

    /// A loop that `exit` and `next` can name.
    struct Loop {
        ident_t label = nullptr;
        std::uint32_t exitBlock = 0;
        std::uint32_t nextBlock = 0;
    };

    // --- emission -----------------------------------------------------------

    std::uint32_t newRegister(eir::Type type);
    std::uint32_t newBlock(std::string label);
    void selectBlock(std::uint32_t block);
    [[nodiscard]] bool terminated() const;
    void emit(const eir::Instruction& instruction);
    void jump(std::uint32_t block);
    std::uint32_t addConstant(const eir::BitVector& value);
    std::uint32_t addString(std::string text);
    std::uint32_t addSysCall(eir::SysTaskCall call);

    /// A register holding `value` as `type` holds it.
    Value constant(std::int64_t value, eir::Type type, type_t vhdlType);

    /// `value` sign- or zero-extended, or truncated, to `width` bits.
    Value resize(const Value& value, std::uint32_t width);

    /// A register holding `bits`, an array value laid out as `layout`.
    Value constantArray(const eir::BitVector& bits, const Layout& layout, type_t vhdlType);

    /// A register of zeros laid out as `layout`, a null array's placeholder among them.
    Value zeros(const Layout& layout, type_t vhdlType);

    /// How a value of `type` is laid out, with this instance's generics bound.
    [[nodiscard]] std::optional<Layout> layoutFor(type_t type) const;

    /// The bounds each element of an actual laid out as `actual` has, for a formal of
    /// `formalType`, whose element type is an unconstrained array that takes them from it; nothing
    /// for any other formal.
    [[nodiscard]] Folder::Ranges elementBoundsOf(type_t formalType, const Layout& actual) const;

    /// The body being built: the process's, or the subprogram's.
    eir::Body& body() { return isProcess ? static_cast<eir::Body&>(process) : subprogram; }

    [[nodiscard]] const eir::Body& body() const {
        return isProcess ? static_cast<const eir::Body&>(process) : subprogram;
    }

    /// Static evaluation where translation is: with the generics, and the parameters of every
    /// subprogram being inlined, bound.
    [[nodiscard]] const Folder& folder() const { return folders.back(); }

    void noteRead(std::uint32_t objectIndex);

    /// Records that the process drives what the signal assignments in `container` assign, which
    /// is not translated: a branch a static condition rules out, or a loop over a static null
    /// range. A process is a driver of each signal it has an assignment to, whether that runs or
    /// not (IEEE 1076 section 14.7.2), as NVC keeps one where it folds an assignment away.
    void noteDriversIn(tree_t container);

    /// What an assignment to `name` drives: its longest static prefix (IEEE 1076 section 8.1),
    /// found without translating anything of it. Nothing for a name of nothing that is driven, a
    /// variable's or a null slice.
    [[nodiscard]] std::optional<Place> drivenPrefix(tree_t name) const;

    /// True for a part of a signal that is known to lie outside its bounds, or to be a null slice.
    [[nodiscard]] bool designatesNothing(tree_t name) const;

    /// Records that the process writes `place`: the bits it designates when they are known, and
    /// the whole object when an index is not.
    void noteWrite(const Place& place);

    bool fail(tree_t where, std::string_view what);

    // --- declarations and statements ----------------------------------------

    bool declare(tree_t declaration);
    bool statements(tree_t container);
    bool statement(tree_t statement);
    bool signalAssignment(tree_t statement);
    bool variableAssignment(tree_t statement);

    /// One name of an aggregate target, and where its value lies in what the aggregate is
    /// assigned (IEEE 1076 sections 10.5.2.1 and 10.6.2.1).
    struct AggregatePart {
        Place place;
        std::uint32_t offset = 0;
    };

    /// The names `aggregate`, a target, assigns, nested aggregates flattened, and how wide a value
    /// it takes: an array's elements by position from its left, the highest bits, and a record's
    /// fields by position or name. Nothing, having failed, when it is not such a target.
    struct AggregateTarget {
        std::vector<AggregatePart> parts;
        std::uint32_t width = 0;
    };

    std::optional<AggregateTarget> aggregateTarget(tree_t aggregate);

    /// The `width` bits of `value` from `offset` up.
    Value bitsOf(const Value& value, std::uint32_t offset, std::uint32_t width);

    /// Stores `value`, as wide as it, in `target`, a variable or part of one.
    void assignVariable(const Place& target, const Value& value);

    /// Whether a signal assignment is inertial rather than transport, or nothing for one whose
    /// rejection limit is not handled.
    std::optional<bool> isInertial(tree_t statement);

    /// Drives `value` onto `target`, a whole signal or part of one: in the next delta cycle when
    /// `after` is nothing, else after it, inertially when `rejects`.
    void driveTarget(const Place& target, const Value& value, const std::optional<Value>& after,
                     bool rejects);
    bool ifStatement(tree_t statement);
    bool caseStatement(tree_t statement);

    /// The values of the variables in `followed` where translation is, by declaration.
    using KnownValues = std::map<tree_t, std::int64_t>;

    [[nodiscard]] KnownValues knownValues() const;

    /// Gives the variables in `followed` the values `known` does, and the rest none.
    void restoreKnownValues(const KnownValues& known);

    /// Forgets the values of the variables in `followed` that `statement` names in the target of
    /// an assignment or in a procedure call, anywhere in it: before a loop, whose next iteration
    /// may see what this one assigned.
    void forgetAssignedIn(tree_t statement);
    bool whileLoop(tree_t statement);
    bool forLoop(tree_t statement);
    bool loopJump(tree_t statement, bool isExit);
    bool waitStatement(tree_t statement);

    // --- slices whose length only the run knows (Slices.cpp) -----------------------------------

    /// Where a slice whose bounds are known only at run time lies in an array laid out as
    /// `layout`: the offset of its lowest bit, and how many bits it holds, 0 for a null slice.
    /// Both are 64-bit signed registers.
    struct MovingSlice {
        Value lowBit;
        Value bits;
    };

    /// The slice `range` of an array laid out as `layout`, its bounds checked against the array's
    /// unless it is null.
    std::optional<MovingSlice> movingSlice(tree_t range, const Layout& layout);

    /// An array value whose length only the run knows: its elements from bit 0 up in a register,
    /// the right one lowest and nothing above them, and how many bits they are.
    struct MovingValue {
        Value aligned;
        Value bits;
    };

    /// True when `name` is a slice of moving bounds whose length does not fold, or is none.
    [[nodiscard]] bool isMovingSlice(tree_t name) const;

    /// What `expression` concatenates, from the left: the operands of `&`, or the elements of the
    /// aggregate NVC makes of a chain of them. Empty for anything else.
    static std::vector<tree_t> concatenated(tree_t expression);

    /// True when the length of `expression` is such a slice's, being one or made from one by
    /// concatenation, qualification or conversion.
    [[nodiscard]] bool hasMovingLength(tree_t expression) const;

    /// The value of `expression`, in a register of `width` bits. Its length may exceed them, and
    /// only its lowest elements are then there. `element` is the layout of a single element, when
    /// it is one, that a concatenation joins to an array.
    std::optional<MovingValue> movingValue(tree_t expression, std::uint32_t width,
                                           const Layout* element = nullptr);

    /// What an assignment to a slice of `layout` is given: `movingValue`, or an aggregate of
    /// `others` alone, as many as the slice has.
    std::optional<MovingValue> movingSource(tree_t valueTree, const Layout& layout,
                                            const MovingSlice& target);

    /// Reports at run time a value of another length than the slice it is assigned to.
    void checkMovingLength(tree_t where, const MovingValue& value, const MovingSlice& target);

    /// `count` ones from bit 0 up, in a register of type `wide`.
    Value lowOnes(const Value& count, eir::Type wide);

    /// Emits a binary operation on registers, whose result is of type `type`.
    Value binary(eir::Opcode opcode, const Value& left, const Value& right, eir::Type type);

    /// A variable assignment to a slice whose bounds are known only at run time, as numeric_std's
    /// shifts by a count have, `r(l downto n) := a(l - n downto 0)`: its value shifted into place
    /// and merged under a mask of the slice's bits.
    bool movingSliceAssignment(tree_t statement);

    /// A signal assignment to a slice whose length is known only at run time, which drives the
    /// slice's elements one after another and leaves the driver's others as they are.
    bool movingSignalAssignment(tree_t statement);

    /// `or value(n downto 0)` and the other reductions of a value whose length only the run knows:
    /// that of a value of a fixed length, with elements that change nothing above.
    std::optional<Value> movingReduction(tree_t call, tree_t operand);

    /// The array `operand`, a slice of run-time length, is of, which bounds what it can hold.
    std::optional<Layout> slicedArray(tree_t operand);

    /// How many elements of its operand a character of `call` stands for, when it is a call of
    /// `to_string`, `to_ostring` or `to_hstring` with a value of run-time length; otherwise
    /// nothing.
    [[nodiscard]] std::optional<unsigned> movingDigits(tree_t call) const;

    /// What `call`, one `movingDigits` says is, makes of `operand`, as a new string in scratch.
    /// Each character stands for `digit` elements. For one, `call` may be null.
    std::optional<Value> movingDigitsToScratch(tree_t call, tree_t operand, unsigned digit);

    /// Runs `statement`, a call of one of ieee's `write`, `owrite` and `hwrite`, of a value of
    /// run-time length; nothing when it is no such call.
    std::optional<bool> movingWrite(tree_t statement, tree_t declaration,
                                    const std::vector<tree_t>& actuals);

    /// True when `call` is such a reduction.
    [[nodiscard]] bool isMovingReduction(tree_t call) const;

    // --- strings of run-time length, held in the kernel's scratch (Strings.cpp) -----------------

    /// The string of run-time length `name` designates, a variable or a parameter holding one;
    /// null for any other name.
    [[nodiscard]] const Value* runTimeString(tree_t name) const;

    /// The string of run-time length whose `'range` or `'reverse_range` `range` is; null for any
    /// other range.
    [[nodiscard]] const Value* runTimeStringRange(tree_t range) const;

    /// `declaration`, a subprogram's variable or constant of a string subtype whose bounds only
    /// the run knows, declared as a string in scratch. Nothing when it is not one of those.
    std::optional<bool> declareRunTimeString(tree_t declaration);

    /// A register holding a mark of the kernel's scratch, which what is made after it is
    /// released to.
    Value scratchMark();
    void releaseScratch(const Value& mark);

    /// The bounds of `string`, a string of run-time length: signed 64-bit registers.
    struct StringBounds {
        Value left;
        Value right;
        Value length;
    };

    StringBounds stringBounds(const Value& string, tree_t where);

    /// `attribute` of `string`, a string of run-time length: one of its bounds or its length.
    std::optional<Value> runTimeStringAttribute(tree_t attribute, const Value& string);

    /// An element of `string`, a string of run-time length, or a slice of it over bounds that
    /// fold: `expression`, of `type`.
    std::optional<Value> runTimeStringPart(tree_t expression, const Value& string, type_t type);

    /// `name := value`, of an element of a string of run-time length or a slice of it over bounds
    /// that fold.
    bool runTimeStringAssignment(tree_t name, const Value& string, tree_t value);

    /// A comparison `expression` of two strings, one of them or both of run-time length.
    std::optional<Value> runTimeStringComparison(tree_t expression, subprogram_kind_t kind);

    /// The handle of a string in scratch holding the value of `expression`: a string of run-time
    /// length's own, or one made for it from a string of a length known here. A string made is
    /// released to the mark the caller took.
    std::optional<Value> inScratch(tree_t expression);

    /// A new string in scratch holding `value`, a string of a length known here.
    Value copyToScratch(const Value& value, tree_t where);

    /// Releases what the message just shown copied into scratch, if anything.
    void releaseMessageScratch();

    /// True when `expression` is a slice of a string of a length known here whose bounds and
    /// length only the run knows, `m_string(1 to i)`, which a call takes as a string in scratch.
    [[nodiscard]] bool isRunTimeSlice(tree_t expression) const;

    /// True when `expression` is a string made of pieces one of whose lengths only the run knows,
    /// `"n is " & integer'image(n)`.
    [[nodiscard]] bool isComposedString(tree_t expression) const;

    /// The string `expression` is, as `isComposedString` says, made as a message is, as a new
    /// string in scratch.
    std::optional<Value> composedToScratch(tree_t expression);

    /// True when `actual`, of a parameter of `formalType`, is a string whose length only the run
    /// knows, or a slice of one that `isRunTimeSlice` is, or is composed of such, which the call
    /// passes in scratch.
    [[nodiscard]] bool passesInScratch(tree_t actual, type_t formalType) const;

    /// The slice `expression` is, as `isRunTimeSlice` says, copied into a new string in scratch.
    std::optional<Value> sliceToScratch(tree_t expression);

    /// The slice `expression` is, of a string in scratch or one composed there, as a new string in
    /// scratch.
    std::optional<Value> cutToScratch(tree_t expression);

    /// The characters of `string`, one in scratch, from the index `left` to `right`, as a new one.
    Value cutString(const Value& string, const Value& left, const Value& right, tree_t where);

    /// The mark of the subprogram being translated, taken now if it has none, which what it holds
    /// in scratch is released to as it returns.
    std::optional<Value>& holdScratch();

    /// The string `expression`, one `passesInScratch` says is, as a value of `layout`, one of a
    /// fixed length: a string of another length ends the run with a failure.
    std::optional<Value> fixedString(tree_t expression, const Layout& layout);

    /// The characters of `array`, an array of characters, from the index `left` to `right`, in the
    /// array's direction, as a new string in scratch.
    Value arrayToScratch(const Value& array, const Value& left, const Value& right, tree_t where);

    /// Writes `string` back into the slice `expression` is, an `out` or `inout` actual's.
    bool sliceFromScratch(tree_t expression, const Value& string);

    /// What a call passes for `actual`, which `passesInScratch`: a string of run-time length's
    /// own handle, or a slice's copy, made once `mark` holds a mark of the scratch, taken here if
    /// it holds none.
    std::optional<Value> scratchActual(tree_t actual, std::optional<Value>& mark);

    /// `left` and `right`, strings in scratch, compared as `kind` does: equality or an ordering.
    Value stringComparison(const Value& left, const Value& right, subprogram_kind_t kind,
                           tree_t expression);

    // --- std.textio and files, run natively (Textio.cpp) -----------------------------------------

    /// std.textio's procedures and the predefined file operations, which the runtime runs over its
    /// heap of access values rather than the adapter translating textio's body. Nothing when
    /// `declaration` is not one of them, so that the call is translated as any other.
    std::optional<bool> nativeProcedure(tree_t call, tree_t declaration);

    /// `endfile(f)`.
    std::optional<Value> endOfFile(tree_t call);

    /// A line's 'LENGTH, 'HIGH or 'RIGHT, `attribute`, which the runtime holding the line knows.
    std::optional<Value> lineLength(tree_t attribute);

    /// An element of a line, or a slice of it over bounds that fold, `expression`, of `type`, read
    /// from the runtime holding the line.
    std::optional<Value> linePart(tree_t expression, type_t type);

    /// A file the process declares: a register holding its descriptor, opened where it is
    /// declared when the declaration says so.
    bool declareFile(tree_t declaration);

    /// Closes each file the subprogram body `declarer` declares that is still open, as the
    /// subprogram returns (IEEE 1076 section 6.4.2.5): one never opened or closed already holds no
    /// descriptor.
    void closeDeclaredFiles(tree_t declarer);

    /// The descriptor of the file `name` designates: one the process declares, or std.textio's
    /// `output` or `input`.
    std::optional<Value> fileDescriptor(tree_t name);

    /// The file name `name` is: its characters, or a string in scratch where only the run knows
    /// its length, after taking `mark`, for the caller to release, if it made a copy.
    std::optional<Value> fileName(tree_t name, std::optional<Value>& mark);

    /// Opens the file `name` holds in `mode`, a position of `file_open_kind`, and returns its
    /// descriptor.
    Value openFile(const Value& name, std::int64_t mode, tree_t where,
                   const std::optional<Value>& held = std::nullopt);

    /// Emits a system function and returns its result, of `type`.
    Value systemFunction(eir::SysTaskCall call, eir::Type type);

    /// `write(l, f(...), justified, field)` of a function whose string result has a length only
    /// the run shows: the function inlined with its `return`s writing into a line of their own,
    /// which is then appended to `l`.
    std::optional<Value> writeBuiltString(tree_t built, const Value& line, const Value& justified,
                                          const Value& field, SourceLocation location);

    /// True when `expression` is a call of a function whose string result has a length only the
    /// run shows.
    [[nodiscard]] bool isBuiltString(tree_t expression) const;

    /// True when `expression` is such a call, of a function that makes its result of images,
    /// lines or other strings whose lengths only the run shows, rather than returning a variable of
    /// a length its specialisation knows.
    [[nodiscard]] bool buildsString(tree_t expression) const;

    /// What the call `expression`, one `buildsString` says is, returns, as a new string in scratch.
    std::optional<Value> builtToScratch(tree_t expression);

    /// Appends the string `expression` makes to the line in the register `sink`: its pieces as a
    /// message's are, and a call among them of a function whose result has a length only the run
    /// shows inlined writing into the same line.
    bool appendToLine(tree_t expression, std::uint32_t sink);

    /// Writes `value` into the whole variable `name` designates, an inout parameter's actual.
    bool assignWhole(tree_t name, const Value& value);

    /// True when a slice in `loop` has bounds naming `parameter`, the loop's.
    static bool slicesMoveWith(tree_t loop, tree_t parameter);

    /// `statement`, a for loop over `range`, as one copy of its body for each value, with the
    /// parameter bound to it, so that what depends on it folds.
    bool unrolledLoop(tree_t statement, tree_t parameter, const Folder::Range& range);

    /// How many iterations a loop may have to be unrolled.
    static constexpr std::int64_t MaxUnrolledIterations = 1024;
    bool assertion(tree_t statement);
    bool report(tree_t statement);
    bool procedureCall(tree_t statement);
    bool returnStatement(tree_t statement);

    /// The parameters and the actuals of a call of `declaration`, in the order of its formals, a
    /// default value standing in for an actual the call leaves out. Nothing, having reported
    /// why, when the call associates one in a way the adapter does not take apart.
    std::optional<std::vector<tree_t>> actualsOf(tree_t call, tree_t declaration);

    /// A call of a function or a procedure: callable, in a body of its own, or inlined into this
    /// one when it must be, which is when it waits or assigns a signal or takes one as a
    /// parameter. Returns a function's result; a procedure's is a placeholder.
    std::optional<Value> callSubprogram(tree_t call, tree_t declaration);

    /// The call of `declaration`, a subprogram translated once for a shape, as a call of its body
    /// with the arguments `values`, which are `actuals` evaluated. A function's result goes into
    /// `resultRegister` when there is one, and into a register of its own otherwise.
    std::optional<Value> emitCallSite(tree_t call, tree_t declaration,
                                      const std::vector<tree_t>& actuals, const Shape& shape,
                                      const std::vector<Value>& values,
                                      std::optional<std::uint32_t> resultRegister);

    /// The operation `declaration` is, when it is one of those the call computes natively.
    [[nodiscard]] static std::optional<Native> nativeOf(tree_t declaration);

    /// What `nativeCall` made of a call: a call it took, and what it returned, which is nothing
    /// when it reported why it could not.
    struct NativeResult {
        bool handled = false;
        std::optional<Value> value;
    };

    /// A call of the operator `native` is, as the code it runs when every element of its operands
    /// is a 0, a 1, an L or an H, and as a call of the operator's own body otherwise, which
    /// reports what a metavalue or a number out of range makes of it and keeps whichever of the
    /// 'U' and 'X' of the standard the result is. The operands are evaluated once, and the
    /// result is the same wherever it is computed.
    ///
    /// Not handled when a vector actual is a string of run-time length, or when what a size
    /// parameter holds is not known here: the call then takes the way any call does.
    NativeResult nativeCall(tree_t call, tree_t declaration, const std::vector<tree_t>& actuals,
                            const Native& native);

    /// `resize` of `vector`, a number of elements the call's `size`: nothing to leave to a body,
    /// since it copies elements and reports nothing.
    NativeResult resizeNative(tree_t call, const Value& vector, std::int64_t size, bool isSigned);

    /// `shift_left` or `shift_right` of `vector` by `count` elements, likewise.
    NativeResult shiftNative(tree_t call, const Value& vector, const Value& count, bool left,
                             bool isSigned);
    /// A call of DIVMOD, the procedure numeric_std and numeric_bit divide with, whose slices have a
    /// length only the run knows: the quotient and the remainder of its first two parameters, which
    /// its callers give without a metavalue, in its last two. Nothing when `declaration` is
    /// another.
    std::optional<bool> nativeDivision(tree_t call, tree_t declaration);
    std::optional<Value> inlineCall(tree_t call, tree_t declaration, tree_t calleeBody,
                                    const std::vector<tree_t>& actuals);

    /// Emits a `report` system task of `severity`, a position of `severity_level`, with the
    /// message `message` translates to, or `fallback` when there is none.
    bool emitReport(tree_t where, const Value& severity, tree_t message, std::string_view fallback);

    /// Appends the text of `message`, a string expression, to `format`, with what it computes as
    /// arguments: a literal is text, and a value's `'image` a conversion. Messages are built that
    /// way almost always, and it needs no string values at run time.
    bool messageParts(tree_t message, std::string& format,
                      std::vector<eir::SysTaskArgument>& arguments);

    /// Adds to a message the image of the real or, with `isTime`, the time `operand` is: with the
    /// digits after its point, or in the unit, that `detail` says, or as `'image` has it without.
    bool measuredImage(tree_t operand, tree_t detail, bool isTime, std::string& format,
                       std::vector<eir::SysTaskArgument>& arguments);

    /// The text of the static string `expression`, or nothing when it is not one.
    [[nodiscard]] std::optional<std::string> staticText(tree_t expression) const;

    /// The `'path_name`, or with `instanceName` the `'instance_name`, of what `attribute`'s prefix
    /// names, appended to a message as a string the kernel makes: the instance's path and after
    /// it where in the instance it is declared (IEEE 1076 section 16.2.5).
    bool pathName(tree_t attribute, bool instanceName, std::string& format,
                  std::vector<eir::SysTaskArgument>& arguments);

    /// `to_string` of `operand`, a vector of an enumeration of characters: a `string` of the
    /// characters its elements are.
    std::optional<Value> characterString(tree_t operand, type_t string);

    /// `to_hstring` or `to_ostring` of a `bit_vector`, `expression`, for `bitsPerDigit` 4 or 3:
    /// the vector padded on the left with '0' to a whole number of digits, and each group of bits
    /// one digit, in upper case (IEEE 1076 section 5.3.2.4).
    std::optional<Value> digitString(tree_t expression, unsigned bitsPerDigit);

    /// The image of `operand`, a value of an enumeration known only at run time, as a part of a
    /// message; or with `quoted` false its string representation, which `to_string` gives, a
    /// character literal without its quotes (IEEE 1076 section 5.7).
    bool enumerationImage(tree_t operand, std::string& format,
                          std::vector<eir::SysTaskArgument>& arguments, bool quoted = true);

    /// What `name` designates: a signal, a port or a variable of the process, or an element or a
    /// slice of one. Nothing having reported why for anything else.
    std::optional<Place> place(tree_t name);

    /// True when `name` is a signal, a port or a variable of the process, or a part of one, or an
    /// alias of one, so that `place` can find it.
    [[nodiscard]] bool designatesStorage(tree_t name) const;

    /// What the alias `declaration` of storage designates: what its name does, seen through the
    /// alias's own subtype when it gives one, `alias low : bit_vector(0 to 3) is s(3 downto 0)`.
    /// Nothing having reported why when that is not storage `place` can find.
    std::optional<Place> aliasPlace(tree_t declaration);

    /// The value at `place`.
    Value read(const Place& place, type_t vhdlType);

    /// A register holding the offset of `place`'s part, for an instruction that takes one.
    std::uint32_t offsetRegister(const Place& place);

    /// The offset of the element `index` designates in an array laid out as `layout`: a static
    /// one, or a register holding it once checked to lie inside the bounds. Nothing having
    /// reported why when a static index lies outside them.
    struct Offset {
        std::int64_t staticOffset = 0;
        std::optional<Value> dynamic;

        /// True when it is known to be outside the array, for which the run fails where it
        /// reaches the code computing it. A design may hold such code that never runs:
        /// `if i > 0 and v(i - 1) = '1'` where `i` is a generate statement's parameter.
        bool outside = false;
    };

    std::optional<Offset> elementOffset(const Layout& layout, tree_t index);

    /// Ends the run with a failure where it reaches this point, reporting `message`, with `%0d`
    /// where `argument` goes when there is one.
    void failAtRun(tree_t where, std::string message, const Value* argument = nullptr);

    /// Ends the run with a failure where it reaches an assignment of a value `valueBits` wide to
    /// `what`, `targetBits` wide and laid out as `target` where known: VHDL checks that their
    /// lengths match only as the assignment runs, so a branch no run takes may hold one.
    void failLength(tree_t where, std::uint32_t valueBits, std::uint32_t targetBits,
                    const Layout* target, std::string_view what);

    /// Ends the run with a failure unless `position`, a signed 64-bit register, lies within
    /// `bounds`. `message` is the report, with `%0d` where the position goes.
    void checkWithin(const Value& position, const Folder::Range& bounds, tree_t where,
                     std::string message);

    /// Captures a scalar subtype's non-static bounds where its declaration is elaborated.
    bool captureScalarBounds(type_t type, tree_t where);

    /// Checks a scalar value against the constraint of the subtype it is entering.
    void checkScalar(const Value& value, type_t type, tree_t where);

    /// The range of `type`, a discrete type: its constraint's, or without one an enumeration's
    /// literals.
    [[nodiscard]] std::optional<Folder::Range> discreteRange(type_t type) const;

    /// The element of `array` that the indices of `name`, a T_ARRAY_REF, designate.
    std::optional<Value> element(const Value& array, tree_t name, type_t vhdlType);

    /// The offset of the element the indices of `name` designate, one per dimension, in an array
    /// laid out as `layout`, and that element's layout.
    std::optional<std::pair<Offset, Layout>> indexed(const Layout& layout, tree_t name);

    /// The sum of two offsets, in a register when either is.
    Offset sum(const Offset& first, const Offset& second);

    /// The slice of `array` that `range` designates.
    std::optional<Value> slice(const Value& array, tree_t range, type_t vhdlType);

    /// The layout of a slice by `range` of an array laid out as `layout`, and the offset of its
    /// bits, or nothing having reported why.
    std::optional<std::pair<Layout, Offset>> sliceOf(const Layout& layout, tree_t range);

    /// The layout of the part of an array laid out as `layout` that `bounds` span, its elements
    /// keeping the bounds they have in the whole.
    [[nodiscard]] std::optional<Layout> partLayout(const Layout& layout,
                                                   const Folder::Range& bounds) const;

    /// The slice by `range` of an array laid out as `layout`, where the bounds are known only at
    /// run time but are always as far apart, as in `d((i + 1) * 8 - 1 downto i * 8)`: its layout,
    /// of that length and indexed from 0, and the offset of its bits, a register computed with
    /// both bounds checked against the array's. Nothing, having reported why, when the length is
    /// not static (`Folder::difference`) or the slice runs the other way than its array.
    std::optional<std::pair<Layout, Offset>> slidingSlice(const Layout& layout, tree_t range);

    /// A register holding `delay`, a value of `time` in femtoseconds, as a count of EIR's unit.
    std::optional<Value> delay(tree_t delay);

    /// The values the choices of a `case` have covered so far, of those known here.
    struct CoveredChoices {
        std::vector<Folder::Range> scalars;
        std::vector<eir::BitVector> arrays;
        /// Whether every choice so far is known here and none is `others`.
        bool complete = true;
    };

    /// Adds what `choice` covers to `covered`. False, having reported it, when some of it was
    /// covered already.
    bool coverChoice(const Value& selector, tree_t choice, CoveredChoices& covered);

    /// False when `covered`, what every choice of a `case` covers, leaves out a value of the scalar
    /// `selector`'s type. True when that is not known, or for an array, whose choices NVC counts.
    bool coversEvery(const Value& selector, const CoveredChoices& covered);

    /// The test of one choice of a `case` against `selector`.
    std::optional<Value> choiceTest(const Value& selector, tree_t choice);

    // --- expressions ---------------------------------------------------------

    /// The value of `expression`. `context` is the layout of where the value goes, which an
    /// aggregate with `others` takes its bounds from, as VHDL's does from its context.
    std::optional<Value> expression(tree_t expression, const Layout* context = nullptr);
    std::optional<Value> reference(tree_t expression);

    /// An aggregate of values not all static, built element by element into a register.
    std::optional<Value> aggregate(tree_t expression, const Layout& layout);

    /// The layout of `aggregate` when it is a null one, `(0 downto 1 => "X")`: one choice of a
    /// null range, which is its bounds (IEEE 1076 section 9.3.3.3), and a value that gives its
    /// elements' bounds where its element type leaves them to it.
    [[nodiscard]] std::optional<Layout> nullAggregate(tree_t aggregate);

    /// An aggregate of positional elements and whole arrays, which is what NVC makes of a chain of
    /// concatenations: its length is its pieces', and its bounds `layout`'s when that is given.
    std::optional<Value> positionalAggregate(tree_t expression, const Layout* layout);

    /// The layout of an array of `type` with `length` elements and no bounds of its own: those
    /// of the index subtype's left bound and direction, as VHDL-2008 gives a concatenation (IEEE
    /// 1076-2008 section 9.2.5).
    std::optional<Layout> unboundedLayout(type_t type, std::int64_t length, tree_t where);

    /// A concatenation of arrays and elements, the left operand in the highest bits.
    std::optional<Value> concatenation(tree_t expression);

    /// The field of `record` that `name`, a T_RECORD_REF, selects.
    std::optional<Value> field(const Value& record, tree_t name, type_t vhdlType);

    /// A record aggregate of values not all static, built field by field into a register.
    std::optional<Value> recordAggregate(tree_t expression, const Layout& layout);

    /// The predefined operators on arrays: equality, ordering, and the logical operators on
    /// arrays of `bit` and `boolean`.
    std::optional<Value> arrayOperator(tree_t expression, subprogram_kind_t kind);
    std::optional<Value> call(tree_t expression);
    std::optional<Value> conversion(tree_t expression);

    /// An attribute of a value computed at run time; one of a type, or of a value known
    /// statically, the folder has already reduced.
    std::optional<Value> attribute(tree_t expression);

    /// One of the predefined operators on scalars.
    std::optional<Value> predefined(tree_t expression, subprogram_kind_t kind);

    /// A predicate's one-bit result as the `boolean` it is in VHDL.
    Value booleanOf(std::uint32_t bit, type_t booleanType);

    /// `and`, `or`, `nand` and `nor` on `bit` and `boolean`, which evaluate their right operand
    /// only when the left one does not decide the result (IEEE 1076 section 9.2.2).
    std::optional<Value> shortCircuit(tree_t expression, subprogram_kind_t kind);

    /// The comparison `opcode` of two values of one type, as a one-bit result.
    std::uint32_t compare(eir::Opcode opcode, const Value& left, const Value& right);

    /// VHDL's `mod`, whose result takes the sign of its right operand.
    Value modulo(const Value& dividend, const Value& divisor);

    /// The scale between VHDL's femtoseconds and EIR's unit: how many of the first make one of the
    /// second.
    [[nodiscard]] std::int64_t femtosecondsPerUnit() const;

    DefinitionScope& owner;
    tree_t source;

    /// What is being built: a process, or a subprogram with the layouts its parameters and its
    /// result have.
    bool isProcess = true;
    eir::Process process;
    eir::Subprogram subprogram;
    std::vector<Layout> parameterLayouts;
    std::optional<Layout> resultLayout;

    /// The layout of what the function returns when every `return` of it names a variable or a
    /// parameter, and all of one length.
    [[nodiscard]] std::optional<Layout> returnedLayout() const;

    std::vector<Folder> folders;

    /// Set by an `if` whose branch was chosen by a condition that folded and leaves the sequence
    /// it is in, with a `return`, an `exit` or a `next`: what follows it in that sequence cannot
    /// run. Read, and cleared, by the loop over the sequence's statements.
    bool unreachableAfter = false;

    /// The formal port of the association end being read, and its object, when one is.
    tree_t formalPort = nullptr;
    std::uint32_t formalObject = 0;

    class FormalEnd;

    /// The object holding `declaration`, a port or a signal: the formal port's where an
    /// association's formal is being read, and the scope's otherwise.
    [[nodiscard]] std::optional<std::uint32_t> objectOf(tree_t declaration) const;

    /// The scalar variables of subprograms whose values are followed while they fold, bound in
    /// the folder where translation is: a variable computed from what a specialisation binds,
    /// `data_width := v'length / items`, is as static as that, and a call that takes it as a
    /// bound can be specialised for it. Only a subprogram's, which is declared anew at each call
    /// and which nothing but the subprogram assigns; a process's keeps what it held when the
    /// process last suspended.
    std::set<tree_t> followed;

    /// The line the next inlined function's `return`s write into, which its frame takes.
    std::optional<std::uint32_t> nextLineSink;
    std::vector<Inlined> inlined;

    /// The mark of the kernel's scratch a subprogram's own body takes before the first string of
    /// run-time length it declares, released to at each of its returns.
    std::optional<Value> ownScratchMark;

    /// How many marks of the scratch are taken and not yet released to where translation is, an
    /// inlined subprogram's or a statement's: a `wait` there would release what they hold.
    std::uint32_t scratchHeld = 0;

    /// The mark taken before the first slice of run-time length a message being built shows is
    /// copied into scratch, which what shows the message releases once it has.
    std::optional<Value> messageScratch;

    std::uint32_t current = 0;
    SourceLocation statementLocation;

    std::set<std::uint32_t> reads;
    std::vector<eir::WriteExtent> writes;

    /// The register of each variable, constant and loop parameter declared in the process, and of
    /// each parameter of a subprogram.
    std::map<tree_t, Value> locals;

    struct DynamicScalarBounds {
        Value left;
        Value right;
        bool ascending = true;
    };

    /// Bounds captured at a subtype declaration, scoped to the inlined call that declares it.
    std::map<type_t, DynamicScalarBounds> dynamicScalarBounds;

    /// What each alias and signal parameter of an inlined subprogram designates.
    std::map<tree_t, Place> aliases;

    /// The range of each loop parameter whose loop has static bounds, while the loop is
    /// translated. The parameter takes no other value, so an index of it needs no check there.
    std::map<tree_t, Folder::Range> loopRanges;

    /// The offsets of elements computed so far in this block of this statement, by the register
    /// of the index, the bounds and the element's width, so that an index used again,
    /// `r(i) := a(i) xor b(i)`, is not checked and scaled again. Forgotten at every statement,
    /// which may assign the index, and every block, which may be reached without this one.
    std::map<std::tuple<std::uint32_t, std::int64_t, std::int64_t, bool, std::uint32_t>, Offset>
        elementOffsets;

    /// Values computed already for expressions about to be translated, which stand for them.
    std::map<tree_t, Value> standingFor;

    std::vector<Loop> loops;
};

} // namespace enzan::frontend::vhdl

// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/vhdl/BodyTranslator.h"

#include "common/VhdlImage.h"
#include "eir/BitOps.h"

#include "frontend/vhdl/Types.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace enzan::frontend::vhdl {

namespace {

/// The nearest explicit scalar constraint, which an unconstrained subtype inherits.
type_t scalarConstraint(type_t type) {
    while (type_kind(type) == T_SUBTYPE && !type_has_constraint(type)) type = type_base(type);
    return type;
}

/// True when `name`, a subprogram's mangled name, is `prefix` or one of its overloads.
bool names(ident_t name, std::string_view prefix) {
    const std::string_view text = istr(name);
    return text.starts_with(prefix)
           && (text.size() == prefix.size() || text[prefix.size()] == '('
               || text[prefix.size()] == '$');
}

/// True when anything in `process` can suspend it: a `wait`, or a call of a procedure, which may
/// contain one.
bool canSuspend(tree_t process) {
    return tree_visit_only(process, nullptr, nullptr, T_WAIT) > 0
           || tree_visit_only(process, nullptr, nullptr, T_PCALL) > 0;
}

/// The EIR mode of the subprogram parameter `parameter`.
eir::ParameterMode modeOf(tree_t parameter) {
    switch (tree_subkind(parameter)) {
    case PORT_OUT: return eir::ParameterMode::Out;
    case PORT_INOUT: return eir::ParameterMode::InOut;
    default: return eir::ParameterMode::In;
    }
}

/// What `shapeParameters` gathers: the parameters of one subprogram, and which of them it has met.
struct ShapeSearch {
    tree_t body = nullptr;
    std::vector<bool> found;

    /// The constants met, whose values are searched as what names them is.
    std::set<tree_t> constants;
};

void noteParameter(tree_t reference, void* context) {
    auto& search = *static_cast<ShapeSearch*>(context);
    if (!tree_has_ref(reference)) return;
    // A bound that names a constant of the subprogram's is as static as the constant's value.
    tree_t declaration = tree_ref(reference);
    if (tree_kind(declaration) == T_CONST_DECL && tree_has_value(declaration)
        && search.constants.insert(declaration).second)
        tree_visit_only(tree_value(declaration), noteParameter, context, T_REF);
    if (tree_kind(declaration) != T_PARAM_DECL) return;
    // An array parameter is named in a bound only through an attribute of its bounds, which the
    // shape holds anyway.
    if (type_is_array(tree_type(tree_ref(reference)))) return;
    for (unsigned index = 0; index < tree_ports(search.body); ++index) {
        if (tree_port(search.body, index) == tree_ref(reference)) search.found[index] = true;
    }
}

/// Notes the parameters named in the bounds of `type` and of the subtypes it is declared through.
void searchType(type_t type, ShapeSearch& search) {
    // An element constraint is the element's, `slv_array_t(n - 1 downto 0)(width - 1 downto 0)`.
    if (type != nullptr && type_is_array(type)) searchType(type_elem(type), search);
    for (; type != nullptr && type_kind(type) == T_SUBTYPE; type = type_base(type)) {
        if (!type_has_constraint(type)) continue;
        tree_t constraint = type_constraint(type);
        for (unsigned index = 0; index < tree_ranges(constraint); ++index)
            tree_visit_only(tree_range(constraint, index), noteParameter, &search, T_REF);
    }
}

/// What `noteWanted` and `noteCall` gather: the parameters of one subprogram that reach what it
/// calls, and the variables they reach it through, whose assignments are searched in turn.
struct WantedSearch {
    tree_t body = nullptr;
    ShapeCache* cache = nullptr;
    std::vector<bool> wanted;
    std::vector<tree_t> variables;
};

void noteWanted(tree_t reference, void* context) {
    auto& search = *static_cast<WantedSearch*>(context);
    if (!tree_has_ref(reference)) return;
    tree_t declaration = tree_ref(reference);
    if (tree_kind(declaration) == T_VAR_DECL) {
        if (std::ranges::find(search.variables, declaration) == search.variables.end())
            search.variables.push_back(declaration);
        return;
    }
    if (tree_kind(declaration) != T_PARAM_DECL || type_is_array(tree_type(declaration))) return;
    for (unsigned index = 0; index < tree_ports(search.body); ++index) {
        if (tree_port(search.body, index) == declaration) search.wanted[index] = true;
    }
}

/// Notes what the actuals of `call` name, for each formal its callee's specialisations are made
/// for.
void noteCall(tree_t call, void* context) {
    auto& search = *static_cast<WantedSearch*>(context);
    if (!tree_has_ref(call)) return;
    tree_t declaration = tree_ref(call);
    tree_t callee = subprogramBody(declaration);
    if (callee == nullptr) return;
    const ShapeParameters& shape = shapeParameters(callee, *search.cache);
    for (unsigned index = 0; index < tree_params(call); ++index) {
        tree_t association = tree_param(call, index);
        // The formal it is associated with, or one past the last for none that is found.
        const unsigned formals = tree_ports(callee);
        unsigned formal = formals;
        if (tree_subkind(association) == P_POS) {
            formal = tree_pos(association);
        } else if (tree_t name = tree_name(association);
                   tree_kind(name) == T_REF && tree_has_ref(name)) {
            for (unsigned candidate = 0; candidate < formals; ++candidate) {
                if (tree_ref(name) == tree_port(callee, candidate)
                    || tree_ref(name) == tree_port(declaration, candidate))
                    formal = candidate;
            }
        }
        if (formal >= shape.required.size() || (!shape.required[formal] && !shape.wanted[formal]))
            continue;
        tree_visit_only(tree_value(association), noteWanted, &search, T_REF);
    }
}

/// Notes what the conditions of `statement`, an `if`, name.
void noteCondition(tree_t statement, void* context) {
    for (unsigned index = 0; index < tree_conds(statement); ++index) {
        tree_t branch = tree_cond(statement, index);
        if (tree_has_value(branch)) tree_visit_only(tree_value(branch), noteWanted, context, T_REF);
    }
}

/// Whether every value of `type` has the same bounds, a scalar's having none.
bool isStaticallyBounded(type_t type) {
    return !type_is_array(type) || !type_is_unconstrained(type);
}

void noteStatement(tree_t statement, void* context) {
    static_cast<std::vector<tree_t>*>(context)->push_back(statement);
}

/// Whether a variable of `type` is one whose value translation follows: an integer, an
/// enumeration value or a physical value, which a folder binds.
bool followable(type_t type) {
    type_t base = type_base_recur(type);
    return type_is_integer(base) || type_is_enum(base) || type_is_physical(base);
}

/// Whether `body` declares a subprogram, which may assign the variables it declares.
bool declaresSubprograms(tree_t body) {
    for (unsigned index = 0; index < tree_decls(body); ++index) {
        const tree_kind_t kind = tree_kind(tree_decl(body, index));
        if (kind == T_FUNC_BODY || kind == T_PROC_BODY) return true;
    }
    return false;
}

/// The values both `left` and `right` give a variable: where two paths meet, what is known of one
/// is known only if the other knows it too.
std::map<tree_t, std::int64_t> common(const std::map<tree_t, std::int64_t>& left,
                                      const std::map<tree_t, std::int64_t>& right) {
    std::map<tree_t, std::int64_t> both;
    for (const auto& [variable, value] : left) {
        const auto found = right.find(variable);
        if (found != right.end() && found->second == value) both.emplace(variable, value);
    }
    return both;
}

/// What `forgetAssignedIn` forgets the values of, and the folder it forgets them in.
struct Forgetting {
    const std::set<tree_t>* followed = nullptr;
    Folder* folder = nullptr;
};

void forgetReference(tree_t reference, void* context) {
    const auto& forgetting = *static_cast<Forgetting*>(context);
    if (tree_has_ref(reference) && forgetting.followed->contains(tree_ref(reference)))
        forgetting.folder->unbind(tree_ref(reference));
}

void forgetTarget(tree_t assignment, void* context) {
    tree_visit_only(tree_target(assignment), forgetReference, context, T_REF);
}

void forgetActuals(tree_t call, void* context) {
    tree_visit_only(call, forgetReference, context, T_REF);
}

} // namespace

const ShapeParameters& shapeParameters(tree_t body, ShapeCache& cache) {
    if (const auto known = cache.find(body); known != cache.end()) return known->second;

    ShapeSearch search{.body = body, .found = std::vector<bool>(tree_ports(body), false)};
    for (unsigned index = 0; index < tree_decls(body); ++index) {
        tree_t declaration = tree_decl(body, index);
        switch (tree_kind(declaration)) {
        // An array constant may take its bounds from its value. A scalar one that no bound names
        // may be computed as the subprogram runs, as `constant n : integer := count mod 8`.
        case T_CONST_DECL:
            if (tree_has_value(declaration) && !type_is_scalar(tree_type(declaration)))
                tree_visit_only(tree_value(declaration), noteParameter, &search, T_REF);
            searchType(tree_type(declaration), search);
            break;
        case T_VAR_DECL:
        case T_ALIAS:
        case T_SUBTYPE_DECL:
        case T_TYPE_DECL: searchType(tree_type(declaration), search); break;
        default: break;
        }
    }

    // Entered before what it calls is searched, so that a recursion through it finds what is
    // required and wants nothing more.
    ShapeParameters& shape = cache[body];
    shape.required = std::move(search.found);
    shape.wanted.assign(tree_ports(body), false);

    WantedSearch wanted{.body = body,
                        .cache = &cache,
                        .wanted = std::vector<bool>(tree_ports(body), false),
                        .variables = {}};
    tree_visit_only(body, noteCall, &wanted, T_FCALL);
    tree_visit_only(body, noteCall, &wanted, T_PCALL);

    // A scalar constant's value folds where its parameters' do, and a slice it bounds with it.
    for (unsigned index = 0; index < tree_decls(body); ++index) {
        tree_t declaration = tree_decl(body, index);
        if (tree_kind(declaration) == T_CONST_DECL && tree_has_value(declaration)
            && type_is_scalar(tree_type(declaration)))
            tree_visit_only(tree_value(declaration), noteWanted, &wanted, T_REF);
    }

    // Which `return` a function of an unconstrained type reaches gives its result's length,
    // `if choose then return a; else return b; end if;`.
    if (tree_kind(body) == T_FUNC_BODY && !isStaticallyBounded(type_result(tree_type(body))))
        tree_visit_only(body, noteCondition, &wanted, T_IF);

    // A variable an actual names is as static as what it is given, at its declaration and at
    // each assignment to it.
    std::vector<tree_t> assignments;
    if (!wanted.variables.empty()) tree_visit_only(body, noteStatement, &assignments, T_VAR_ASSIGN);
    for (std::size_t next = 0; next < wanted.variables.size(); ++next) {
        tree_t variable = wanted.variables[next];
        if (tree_has_value(variable))
            tree_visit_only(tree_value(variable), noteWanted, &wanted, T_REF);
        for (tree_t assignment : assignments) {
            tree_t target = tree_target(assignment);
            if (tree_kind(target) == T_REF && tree_has_ref(target) && tree_ref(target) == variable)
                tree_visit_only(tree_value(assignment), noteWanted, &wanted, T_REF);
        }
    }
    shape.wanted = std::move(wanted.wanted);
    return shape;
}

BodyTranslator::BodyTranslator(DefinitionScope& scope, tree_t statement, std::string name)
    : owner(scope), source(statement), folders{scope.folder()} {
    process.name = std::move(name);
    process.kind = eir::ProcessKind::Always;
    process.drivesSignals = true;
    // An association's copy of a converted port, the other kind of statement, is never postponed.
    process.postponed =
        tree_kind(statement) == T_PROCESS && (tree_flags(statement) & TREE_F_POSTPONED) != 0;
    process.location = owner.locate(statement);
}

BodyTranslator::BodyTranslator(DefinitionScope& scope, tree_t body, std::string name,
                               SubprogramBindings specialisation)
    : owner(scope),
      source(body),
      isProcess(false),
      parameterLayouts(std::move(specialisation.parameters)),
      folders{std::move(specialisation.folder)} {
    subprogram.name = std::move(name);
    subprogram.location = owner.locate(body);
}

// --- emission ---------------------------------------------------------------

std::uint32_t BodyTranslator::newRegister(eir::Type type) {
    body().registerTypes.push_back(type);
    return static_cast<std::uint32_t>(body().registerTypes.size() - 1);
}

std::uint32_t BodyTranslator::newBlock(std::string label) {
    eir::BasicBlock block;
    block.label = std::move(label);
    body().blocks.push_back(std::move(block));
    return static_cast<std::uint32_t>(body().blocks.size() - 1);
}

void BodyTranslator::selectBlock(std::uint32_t block) {
    current = block;
    elementOffsets.clear();
}

bool BodyTranslator::terminated() const {
    const std::vector<eir::Instruction>& instructions = body().blocks[current].instructions;
    return !instructions.empty() && eir::isTerminator(instructions.back().opcode);
}

void BodyTranslator::emit(const eir::Instruction& instruction) {
    eir::Instruction stamped = instruction;
    stamped.location = statementLocation;
    body().blocks[current].instructions.push_back(stamped);
}

void BodyTranslator::jump(std::uint32_t block) {
    if (!terminated())
        emit(eir::Instruction::make(eir::Opcode::Jump, {}, eir::Operand::block(block)));
}

std::uint32_t BodyTranslator::addConstant(const eir::BitVector& value) {
    body().constants.push_back(value);
    return static_cast<std::uint32_t>(body().constants.size() - 1);
}

std::uint32_t BodyTranslator::addString(std::string text) {
    body().strings.push_back(std::move(text));
    return static_cast<std::uint32_t>(body().strings.size() - 1);
}

std::uint32_t BodyTranslator::addSysCall(eir::SysTaskCall call) {
    body().sysCalls.push_back(std::move(call));
    return static_cast<std::uint32_t>(body().sysCalls.size() - 1);
}

BodyTranslator::Value BodyTranslator::constant(std::int64_t value, eir::Type type,
                                               type_t vhdlType) {
    const std::uint32_t reg = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(reg),
                                eir::Operand::constant(addConstant(encode(value, type)))));
    return Value{.reg = reg, .type = type, .vhdlType = vhdlType};
}

BodyTranslator::Value BodyTranslator::resize(const Value& value, std::uint32_t width) {
    if (value.type.bitWidth() == width) return value;
    const eir::Type type = eir::Type::bits(width, value.type.isSigned(), false);
    const std::uint32_t reg = newRegister(type);
    const eir::Opcode opcode =
        width > value.type.bitWidth() ? eir::Opcode::Extend : eir::Opcode::Truncate;
    emit(value.type.isSigned() ? eir::Instruction::makeSigned(opcode, eir::Operand::reg(reg),
                                                              eir::Operand::reg(value.reg))
                               : eir::Instruction::make(opcode, eir::Operand::reg(reg),
                                                        eir::Operand::reg(value.reg)));
    return Value{.reg = reg, .type = type, .vhdlType = value.vhdlType};
}

void BodyTranslator::noteRead(std::uint32_t objectIndex) {
    reads.insert(objectIndex);
}

void BodyTranslator::noteDriversIn(tree_t container) {
    if (!isProcess) return;
    std::vector<tree_t> targets;
    const auto collect = [](tree_t assignment, void* context) {
        static_cast<std::vector<tree_t>*>(context)->push_back(tree_target(assignment));
    };
    tree_visit_only(container, collect, &targets, T_SIGNAL_ASSIGN);
    tree_visit_only(container, collect, &targets, T_DUMMY_DRIVER);
    for (std::size_t next = 0; next < targets.size(); ++next) {
        tree_t target = targets[next];
        // `(a, b) <= ...` drives each name it is made of.
        if (tree_kind(target) == T_AGGREGATE) {
            for (unsigned index = 0; index < tree_assocs(target); ++index)
                targets.push_back(tree_value(tree_assoc(target, index)));
            continue;
        }
        if (const std::optional<Place> driven = drivenPrefix(target)) noteWrite(*driven);
    }
}

std::optional<BodyTranslator::Place> BodyTranslator::drivenPrefix(tree_t name) const {
    switch (tree_kind(name)) {
    case T_REF: {
        if (!tree_has_ref(name)) return std::nullopt;
        tree_t declaration = tree_ref(name);
        if (const auto alias = aliases.find(declaration); alias != aliases.end()) {
            if (alias->second.isVariable || alias->second.empty) return std::nullopt;
            return alias->second;
        }
        if (tree_kind(declaration) == T_ALIAS && tree_has_value(declaration))
            return drivenPrefix(tree_value(declaration));
        const std::optional<std::uint32_t> object = objectOf(declaration);
        if (!object) return std::nullopt;
        // A signal of a null range has no element to drive.
        const std::optional<Layout> layout = declaredLayout(declaration, folder());
        if (!layout) return std::nullopt;
        return Place{.objectIndex = *object, .layout = *layout};
    }

    case T_ARRAY_REF:
    case T_ARRAY_SLICE: {
        std::optional<Place> outer = drivenPrefix(tree_value(name));
        if (!outer || !outer->layout.isArray() || !outer->layout.inner.empty() || outer->offset)
            return outer;
        const Layout& array = outer->layout;
        Place part = *outer;
        part.whole = false;
        if (tree_kind(name) == T_ARRAY_REF) {
            // An index that is not static leaves the prefix the longest static one.
            if (tree_params(name) != 1) return outer;
            const std::optional<std::int64_t> index =
                folder().integer(tree_value(tree_param(name, 0)));
            const std::optional<Layout> element = elementLayout(array, folder());
            if (!index.has_value() || !element.has_value()) return outer;
            const std::int64_t position = index.value();
            // An assignment outside the array cannot succeed, so it drives nothing.
            if (position < array.index.low() || position > array.index.high()) return std::nullopt;
            part.layout = element.value();
            part.staticOffset = outer->staticOffset + array.bitOffset(position);
            return part;
        }
        const std::optional<Folder::Range> bounds = folder().range(tree_range(name, 0));
        if (bounds && bounds->length() == 0) return std::nullopt;
        if (!bounds || bounds->ascending != array.index.ascending) return outer;
        if (bounds->low() < array.index.low() || bounds->high() > array.index.high())
            return std::nullopt;
        const std::optional<Layout> slice = arrayLayout(*bounds, array.elementType, folder());
        if (!slice) return outer;
        part.layout = *slice;
        part.staticOffset = outer->staticOffset + array.bitOffset(bounds->right);
        return part;
    }

    case T_RECORD_REF: {
        std::optional<Place> outer = drivenPrefix(tree_value(name));
        if (!outer || !outer->layout.isRecord() || outer->offset || !tree_has_ref(name))
            return outer;
        const unsigned position = tree_pos(tree_ref(name));
        if (position >= outer->layout.fields.size()) return outer;
        Place field = *outer;
        field.whole = false;
        field.layout = outer->layout.fields[position];
        field.staticOffset = outer->staticOffset + outer->layout.fieldOffsets[position];
        return field;
    }

    default: return std::nullopt;
    }
}

bool BodyTranslator::designatesNothing(tree_t name) const {
    if (tree_kind(name) == T_REF || drivenPrefix(name)) return false;
    tree_t root = name;
    while (tree_kind(root) == T_ARRAY_REF || tree_kind(root) == T_ARRAY_SLICE
           || tree_kind(root) == T_RECORD_REF)
        root = tree_value(root);
    return tree_kind(root) == T_REF && tree_has_ref(root)
           && tree_kind(tree_ref(root)) == T_SIGNAL_DECL && objectOf(tree_ref(root)).has_value();
}

void BodyTranslator::noteWrite(const Place& place) {
    const std::uint32_t width = owner.definition().objects[place.objectIndex].type.bitWidth();
    if (place.offset && place.withinWidth != 0) {
        writes.push_back(eir::WriteExtent{.objectIndex = place.objectIndex,
                                          .lowBit = static_cast<std::uint32_t>(place.withinLow),
                                          .width = place.withinWidth});
        return;
    }
    if (place.whole || place.offset) {
        writes.push_back(eir::WriteExtent::whole(place.objectIndex, width));
        return;
    }
    writes.push_back(eir::WriteExtent{.objectIndex = place.objectIndex,
                                      .lowBit = static_cast<std::uint32_t>(place.staticOffset),
                                      .width = place.layout.storage.bitWidth()});
}

BodyTranslator::Value BodyTranslator::constantArray(const eir::BitVector& bits,
                                                    const Layout& layout, type_t vhdlType) {
    const std::uint32_t reg = newRegister(layout.storage);
    emit(eir::Instruction::make(eir::Opcode::LoadConstant, eir::Operand::reg(reg),
                                eir::Operand::constant(addConstant(bits))));
    Value value{.reg = reg, .type = layout.storage, .vhdlType = vhdlType};
    value.layout = layout;
    return value;
}

BodyTranslator::Value BodyTranslator::zeros(const Layout& layout, type_t vhdlType) {
    return constantArray(
        eir::BitVector::filled(layout.isNull() ? 1 : layout.storage.bitWidth(), eir::Logic::Zero),
        layout, vhdlType);
}

Folder::Ranges BodyTranslator::elementBoundsOf(type_t formalType, const Layout& actual) const {
    type_t element = type_elem(formalType);
    if (!type_is_array(element) || layoutFor(element)) return {};
    Folder::Ranges bounds;
    std::optional<Layout> each = actual;
    while (each->isArray() && each->inner.empty()) {
        each = elementLayout(*each, folder());
        if (!each || !each->isArray()) break;
        bounds.push_back(each->index);
    }
    return bounds;
}

std::optional<Layout> BodyTranslator::layoutFor(type_t type) const {
    return layoutOf(type, folder());
}

bool BodyTranslator::fail(tree_t where, std::string_view what) {
    owner.unsupported(where, what);
    return false;
}

std::optional<std::uint32_t> BodyTranslator::objectOf(tree_t declaration) const {
    if (formalPort != nullptr && declaration == formalPort) return formalObject;
    return owner.objectFor(declaration);
}

/// For as long as this lives, names and static values are those of the formal end of a port
/// association, when there is one: the formal port is `object` and its bounds fold in the
/// instantiated unit's generics.
class BodyTranslator::FormalEnd {
public:
    FormalEnd(BodyTranslator& reading, const FormalScope* scope, std::uint32_t object)
        : translator(reading), pushed(scope != nullptr) {
        if (!pushed) return;
        translator.folders.push_back(*scope->folder);
        translator.formalPort = scope->port;
        translator.formalObject = object;
    }

    FormalEnd(const FormalEnd&) = delete;
    FormalEnd& operator=(const FormalEnd&) = delete;

    ~FormalEnd() {
        if (!pushed) return;
        translator.folders.pop_back();
        translator.formalPort = nullptr;
    }

private:
    BodyTranslator& translator;
    bool pushed;
};

// --- the process --------------------------------------------------------------

std::optional<eir::Process> BodyTranslator::translate() {
    if (!canSuspend(source)) {
        owner.reportNeverWaits(source);
        return std::nullopt;
    }

    const std::uint32_t entry = newBlock("entry");
    selectBlock(entry);
    statementLocation = owner.locate(source);

    const unsigned declarations = tree_decls(source);
    for (unsigned index = 0; index < declarations; ++index) {
        if (!declare(tree_decl(source, index))) return std::nullopt;
    }

    const std::uint32_t loop = newBlock("process");
    jump(loop);
    selectBlock(loop);
    if (!statements(source)) return std::nullopt;
    jump(loop);

    body().readSet.assign(reads.begin(), reads.end());
    body().writeSet = writes;
    eir::normaliseWriteSet(body().writeSet);
    return std::move(process);
}

std::optional<eir::Process>
BodyTranslator::translateAssociation(tree_t target, tree_t value, std::uint32_t portObject,
                                     const Layout& portLayout, std::optional<eir::BitVector>* seed,
                                     const FormalScope* formal, bool formalIsTarget) {
    const Place port{.objectIndex = portObject, .layout = portLayout};
    // A port or a part of one, or either converted, connects the two sides directly; an
    // expression is a signal of its own, which a concurrent assignment drives a delta cycle later
    // (IEEE 1076 section 6.5.6.3).
    process.connectsPort =
        value == nullptr || tree_kind(value) == T_TYPE_CONV || tree_kind(value) == T_CONV_FUNC;
    if (!process.connectsPort) {
        const FormalEnd end(*this, formalIsTarget ? nullptr : formal, portObject);
        process.connectsPort = designatesStorage(value);
    }
    const std::uint32_t entry = newBlock("entry");
    selectBlock(entry);
    statementLocation = owner.locate(source);
    const std::uint32_t loop = newBlock("process");
    jump(loop);
    selectBlock(loop);

    std::optional<Place> to = port;
    if (target != nullptr) {
        const FormalEnd end(*this, formalIsTarget ? formal : nullptr, portObject);
        to = place(target);
    }
    if (!to) return std::nullopt;
    if (to->isVariable || to->offset || to->empty) {
        fail(target, "associating a port with this");
        return std::nullopt;
    }
    const std::uint32_t width = to->layout.storage.bitWidth();

    // What the value reads is what the process waits on: the whole of each object, which wakes it
    // for a change elsewhere in one too, and driving the same value again changes nothing.
    std::optional<Value> given;
    std::optional<eir::BitVector> start;
    if (value == nullptr) {
        given = read(port, nullptr);
        noteRead(portObject);
    } else {
        const FormalEnd end(*this, formalIsTarget ? nullptr : formal, portObject);
        start = constantBits(value, to->layout, folder());
        if (designatesStorage(value)) {
            const std::optional<Place> from = place(value);
            if (!from || from->isVariable || from->empty) {
                fail(value, "associating a port with this");
                return std::nullopt;
            }
            given = read(*from, nullptr);
            const std::optional<eir::BitVector>& initial =
                owner.definition().objects.at(from->objectIndex).initialValue;
            if (!from->offset && initial) {
                eir::BitVector bits(from->layout.storage.bitWidth());
                eir::bitops::partSelectAt(bits.mutableRef(), initial->ref(),
                                          static_cast<std::uint32_t>(from->staticOffset));
                start = std::move(bits);
            }
        } else {
            given = expression(value, &to->layout);
        }
    }
    if (!given) return std::nullopt;
    if (given->type.bitWidth() != width) {
        fail(value != nullptr ? value : target, "a port association of another length than its "
                                                "port");
        return std::nullopt;
    }
    if (seed != nullptr && seed->has_value() && start && start->width() == width) {
        eir::bitops::assignPartAt((*seed)->mutableRef(), start->ref(),
                                  static_cast<std::uint32_t>(to->staticOffset));
    }

    if (to->whole) {
        emit(eir::Instruction::make(
            eir::Opcode::Drive, {}, eir::Operand::object(to->objectIndex),
            eir::Operand::reg(given->reg),
            eir::Operand::reg(constant(0, eir::Type::bits(64, true, false), nullptr).reg)));
    } else {
        emit(eir::Instruction::make(
            eir::Opcode::DrivePart, {}, eir::Operand::object(to->objectIndex),
            eir::Operand::reg(given->reg), eir::Operand::reg(offsetRegister(*to))));
    }
    noteWrite(*to);

    std::vector<eir::SensitivityEntry> entries;
    entries.reserve(reads.size());
    for (const std::uint32_t object : reads)
        entries.push_back(eir::SensitivityEntry{.objectIndex = object});
    const auto list = static_cast<std::uint32_t>(process.eventLists.size());
    process.eventLists.push_back(std::move(entries));
    emit(eir::Instruction::make(eir::Opcode::WaitEvents, {}, eir::Operand::immediate(list),
                                eir::Operand::block(loop)));

    body().readSet.assign(reads.begin(), reads.end());
    body().writeSet = writes;
    eir::normaliseWriteSet(body().writeSet);
    return std::move(process);
}

std::optional<Layout> BodyTranslator::returnedLayout() const {
    // A return of another subprogram the body declares would be met too.
    if (declaresSubprograms(source)) return std::nullopt;
    std::vector<tree_t> returns;
    tree_visit_only(source, noteStatement, &returns, T_RETURN);
    std::optional<Layout> layout;
    for (tree_t statement : returns) {
        tree_t value = tree_has_value(statement) ? tree_value(statement) : nullptr;
        if (value == nullptr || tree_kind(value) != T_REF || !tree_has_ref(value))
            return std::nullopt;
        const auto local = locals.find(tree_ref(value));
        if (local == locals.end() || !local->second.layout.isArray()
            || local->second.layout.isNull())
            return std::nullopt;
        if (layout && layout->storage.bitWidth() != local->second.layout.storage.bitWidth())
            return std::nullopt;
        if (!layout) layout = local->second.layout;
    }
    return layout;
}

std::optional<BodyTranslator::Translated>
BodyTranslator::translateSubprogram(const std::function<void(const Layout& result)>& known) {
    const std::uint32_t entry = newBlock("entry");
    selectBlock(entry);
    statementLocation = owner.locate(source);

    // Each parameter is a register the call fills before the body starts.
    for (unsigned index = 0; index < tree_ports(source); ++index) {
        tree_t parameter = tree_port(source, index);
        const Layout& layout = parameterLayouts.at(index);
        const Value value{.reg = newRegister(layout.storage),
                          .type = layout.storage,
                          .vhdlType = tree_type(parameter),
                          .layout = layout};
        subprogram.parameters.push_back(
            eir::SubprogramParameter{.name = simpleName(tree_ident(parameter)),
                                     .mode = modeOf(parameter),
                                     .registerIndex = value.reg});
        locals[parameter] = value;
    }

    // A function whose result type has bounds of its own has its result register from the start;
    // one whose has not takes its first `return`'s.
    const auto resultIs = [&](const std::optional<Layout>& layout) {
        if (!layout) return;
        resultLayout = layout;
        subprogram.resultRegister = newRegister(layout->storage);
        subprogram.resultType = layout->storage;
        known(*layout);
    };
    if (tree_kind(source) == T_FUNC_BODY) resultIs(layoutFor(type_result(tree_type(source))));

    for (unsigned index = 0; index < tree_decls(source); ++index) {
        if (!declare(tree_decl(source, index))) return std::nullopt;
    }
    // Where every `return` names a variable, its bounds are known before any is reached, and a
    // call of the function in its own body has them.
    if (tree_kind(source) == T_FUNC_BODY && !resultLayout) resultIs(returnedLayout());
    if (!statements(source)) return std::nullopt;

    // Running off the end of a function is an error (IEEE 1076 section 4.2.1); off a procedure's,
    // a return.
    if (!terminated()) {
        if (tree_kind(source) == T_FUNC_BODY) {
            eir::SysTaskCall report;
            report.kind = eir::SysTaskKind::Report;
            report.location = owner.locate(source);
            report.arguments.push_back(eir::SysTaskArgument{
                .value = eir::Operand::reg(
                    constant(eir::SeverityFailure, eir::Type::bits(8, false, false), nullptr).reg),
                .type = eir::Type::bits(8, false, false)});
            report.formatIndex = addString("function " + simpleName(tree_ident(source))
                                           + " reached its end without a return");
            emit(eir::Instruction::make(eir::Opcode::SysTask, {},
                                        eir::Operand::sysCall(addSysCall(std::move(report)))));
        }
        closeDeclaredFiles(source);
        if (ownScratchMark) releaseScratch(*ownScratchMark);
        emit(eir::Instruction::make(eir::Opcode::Return));
    }
    if (tree_kind(source) == T_FUNC_BODY && !resultLayout) {
        fail(source, "a function that returns no value of a length known here");
        return std::nullopt;
    }

    body().readSet.assign(reads.begin(), reads.end());
    body().writeSet = writes;
    eir::normaliseWriteSet(body().writeSet);
    return Translated{.subprogram = std::move(subprogram), .result = resultLayout};
}

bool BodyTranslator::declare(tree_t declaration) {
    elementOffsets.clear();
    switch (tree_kind(declaration)) {
    case T_VAR_DECL:
    case T_CONST_DECL: {
        statementLocation = owner.locate(declaration);
        type_t type = tree_type(declaration);
        const std::optional<Layout> layout = layoutFor(type);
        if (!layout) {
            // One of a null range is its placeholder; its initial value has no elements either,
            // and assigning it does nothing.
            if (const std::optional<Layout> null = declaredNullLayout(declaration, folder())) {
                locals[declaration] =
                    constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *null, type);
                return true;
            }
            // A subprogram's string whose bounds only the run knows is held in scratch.
            if (const std::optional<bool> made = declareRunTimeString(declaration)) return *made;
            return fail(declaration, std::string("a variable of type ") + type_pp(type));
        }
        const eir::Type storage = layout->storage;
        if (!captureScalarBounds(type, declaration)) return false;

        // A variable starts at its initial value, or at its type's left bound (IEEE 1076 section
        // 14.4.2.5); a constant always has a value, static or not.
        std::optional<Value> initial;
        if (tree_has_value(declaration)) {
            initial = expression(tree_value(declaration), &*layout);
            if (!initial) return false;
        } else if (const auto bounds = dynamicScalarBounds.find(scalarConstraint(type));
                   bounds != dynamicScalarBounds.end()) {
            initial = bounds->second.left;
        } else {
            const std::optional<eir::BitVector> bits = defaultBits(type, *layout, folder());
            if (!bits)
                return fail(declaration, std::string("the initial value of a ") + type_pp(type));
            initial = constantArray(*bits, *layout, type);
        }
        if (initial->type.bitWidth() != storage.bitWidth() && layout->isComposite())
            return fail(declaration, "an initial value of another length than the variable");
        if (!layout->isComposite() && tree_has_value(declaration))
            checkScalar(*initial, type, tree_value(declaration));
        else if (!layout->isComposite() && dynamicScalarBounds.contains(scalarConstraint(type)))
            checkScalar(*initial, type, declaration);

        Value variable{.reg = newRegister(storage), .type = storage, .vhdlType = type};
        variable.layout = *layout;
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(variable.reg),
                                    eir::Operand::reg(resize(*initial, storage.bitWidth()).reg)));
        locals[declaration] = variable;

        // A subprogram's scalar starts at what it is given, which may fold; a process's does so
        // only the first time the process runs.
        tree_t declarer = inlined.empty() ? source : inlined.back().body;
        if (tree_kind(declaration) == T_VAR_DECL && (!isProcess || !inlined.empty())
            && !layout->isComposite() && followable(type) && !declaresSubprograms(declarer)) {
            followed.insert(declaration);
            const std::optional<std::int64_t> start =
                tree_has_value(declaration) ? folder().integer(tree_value(declaration))
                                            : folder().left(type);
            if (start)
                folders.back().bind(declaration, *start);
            else
                folders.back().unbind(declaration);
        }
        return true;
    }

    // An alias of storage designates what it names as the alias is declared, an element chosen
    // by a variable among it. One of anything else, a constant or a subprogram, is what it names
    // wherever it is used.
    case T_ALIAS: {
        if (!tree_has_value(declaration) || !designatesStorage(tree_value(declaration)))
            return true;
        // What is assigned through an alias does not name the variable, whose value is then
        // followed no further.
        if (!followed.empty()) {
            Forgetting forgetting{.followed = &followed, .folder = &folders.back()};
            tree_visit_only(tree_value(declaration), forgetReference, &forgetting, T_REF);
            tree_visit_only(
                tree_value(declaration),
                [](tree_t reference, void* context) {
                    if (tree_has_ref(reference))
                        static_cast<std::set<tree_t>*>(context)->erase(tree_ref(reference));
                },
                &followed, T_REF);
        }
        const std::optional<Place> aliased = aliasPlace(declaration);
        if (!aliased) return false;
        aliases[declaration] = *aliased;
        return true;
    }

    // A file not opened where it is declared makes nothing until something opens it, which is
    // what fails when it is not translated yet; a branch that folds away may never use it.
    case T_FILE_DECL: return declareFile(declaration);

    // Declarations that make nothing at run time; a subprogram is translated when called.
    case T_SUBTYPE_DECL: return captureScalarBounds(tree_type(declaration), declaration);
    case T_TYPE_DECL:
    case T_ATTR_DECL:
    case T_ATTR_SPEC:
    case T_USE:
    case T_FUNC_DECL:
    case T_PROC_DECL:
    case T_FUNC_BODY:
    case T_PROC_BODY: return true;

    default:
        return fail(declaration, withArticle(kindName(tree_kind(declaration))) + " in a process");
    }
}

bool BodyTranslator::statements(tree_t container) {
    const unsigned count = tree_stmts(container);
    for (unsigned index = 0; index < count; ++index) {
        // What follows an `exit` or a `next` cannot run, but it is still translated, into a block
        // nothing reaches, so that it is checked as everything else is.
        if (terminated()) selectBlock(newBlock("unreachable"));
        unreachableAfter = false;
        if (!statement(tree_stmt(container, index))) return false;
        // What follows an `if` whose condition folded and whose branch leaves is left out, as
        // the branches a folded condition rules out are: a guard for a case that cannot arise
        // is followed by code written for the others, a null array's `L(L'left)`.
        if (unreachableAfter) {
            unreachableAfter = false;
            for (unsigned later = index + 1; later < count; ++later)
                noteDriversIn(tree_stmt(container, later));
            break;
        }
    }
    return true;
}

bool BodyTranslator::statement(tree_t statement) {
    statementLocation = owner.locate(statement);
    elementOffsets.clear();
    switch (tree_kind(statement)) {
    case T_SIGNAL_ASSIGN: return signalAssignment(statement);
    case T_VAR_ASSIGN: return variableAssignment(statement);
    case T_IF: return ifStatement(statement);
    case T_CASE: return caseStatement(statement);
    case T_WHILE:
    case T_LOOP: return whileLoop(statement);
    case T_FOR: return forLoop(statement);
    case T_EXIT: return loopJump(statement, true);
    case T_NEXT: return loopJump(statement, false);
    case T_WAIT: return waitStatement(statement);
    case T_ASSERT: return assertion(statement);
    case T_REPORT: return report(statement);
    case T_PCALL: {
        // An `out` or `inout` actual is assigned by the procedure.
        const bool called = procedureCall(statement);
        Forgetting forgetting{.followed = &followed, .folder = &folders.back()};
        forgetActuals(statement, &forgetting);
        return called;
    }
    case T_RETURN: return returnStatement(statement);
    case T_NULL: return true;

    // What NVC leaves of an assignment it folded away, so that the process is still a driver of
    // the signal (IEEE 1076 section 14.7.2): a write it owns, with nothing to run.
    case T_DUMMY_DRIVER: {
        const std::optional<Place> target = place(tree_target(statement));
        if (!target) return false;
        if (!target->empty && !target->isVariable) noteWrite(*target);
        return true;
    }

    // A block of statements, VHDL-2019's sequential block, and what NVC leaves of a conditional
    // assignment whose condition it folded.
    case T_SEQUENCE:
        for (unsigned index = 0; index < tree_decls(statement); ++index) {
            if (!declare(tree_decl(statement, index))) return false;
        }
        return statements(statement);
    default: return fail(statement, "this " + statementName(tree_kind(statement)));
    }
}

bool BodyTranslator::signalAssignment(tree_t statement) {
    if (!isProcess) return fail(statement, "a signal assignment in a function");
    tree_t name = tree_target(statement);

    if (isMovingSlice(name)) return movingSignalAssignment(statement);

    // What is assigned: the one name, or each name of an aggregate with where its value lies in
    // what the aggregate is assigned.
    const bool aggregate = tree_kind(name) == T_AGGREGATE;
    std::vector<AggregatePart> parts;
    std::uint32_t width = 0;
    std::optional<Layout> expected;
    if (aggregate) {
        std::optional<AggregateTarget> target = aggregateTarget(name);
        if (!target) return false;
        parts = std::move(target->parts);
        width = target->width;
        expected = layoutFor(tree_type(name));
    } else {
        std::optional<Place> target = place(name);
        if (!target) return false;
        if (target->empty) return true;
        width = target->layout.storage.bitWidth();
        expected = target->layout;
        parts.push_back(AggregatePart{.place = std::move(*target), .offset = 0});
    }
    for (const AggregatePart& part : parts) {
        if (part.place.isVariable)
            return fail(name, "assigning a signal that is not declared by the architecture");
    }
    const unsigned count = tree_waveforms(statement);
    if (count == 0) return fail(statement, "an assignment with no waveform");

    const std::optional<bool> mechanism = isInertial(statement);
    if (!mechanism) return false;
    const bool inertial = *mechanism;

    // Each element of the waveform is a transaction of this process's driver of the signal. The
    // first replaces what the driver had pending from its time on; the rest are appended after
    // it, which is a transport assignment of each (IEEE 1076 section 10.5.2.2).
    const Place& single = parts.front().place;
    for (unsigned index = 0; index < count; ++index) {
        tree_t waveform = tree_waveform(statement, index);
        if (!tree_has_value(waveform)) return fail(waveform, "a null transaction");

        const std::optional<Value> value =
            expression(tree_value(waveform), expected ? &*expected : nullptr);
        if (!value) return false;
        if (!aggregate && !single.layout.isComposite())
            checkScalar(*value, tree_type(name), tree_value(waveform));
        if ((aggregate || single.layout.isComposite()) && value->type.bitWidth() != width) {
            std::string_view what = "the part";
            if (aggregate) {
                what = "the aggregate";
            } else if (single.whole) {
                what = "the signal";
            }
            failLength(waveform, value->type.bitWidth(), width, expected ? &*expected : nullptr,
                       what);
            continue;
        }
        const Value stored = resize(*value, width);

        std::optional<Value> after;
        if (tree_has_delay(waveform)) {
            after = delay(tree_delay(waveform));
            if (!after) return false;
        }
        for (const AggregatePart& part : parts) {
            if (part.place.empty) continue;
            const Value piece =
                aggregate ? bitsOf(stored, part.offset, part.place.layout.storage.bitWidth())
                          : stored;
            driveTarget(part.place, piece, after, inertial && index == 0);
        }
    }
    for (const AggregatePart& part : parts) {
        if (!part.place.empty) noteWrite(part.place);
    }
    return true;
}

std::optional<bool> BodyTranslator::isInertial(tree_t statement) {
    // NVC records the delay mechanism as the rejection limit: none, or the first element's own
    // delay, for the default inertial delay; zero for `transport`; anything else for an explicit
    // `reject ... inertial`, which needs a limit other than the delay and is not handled yet.
    if (!tree_has_reject(statement)) return true;
    tree_t reject = tree_reject(statement);
    tree_t first = tree_waveform(statement, 0);
    if (tree_has_delay(first) && reject == tree_delay(first)) return true;
    const std::optional<std::int64_t> limit = folder().integer(reject);
    const std::optional<std::int64_t> firstDelay = tree_has_delay(first)
                                                       ? folder().integer(tree_delay(first))
                                                       : std::optional<std::int64_t>(0);
    if (limit == 0) return false;
    if (limit && limit == firstDelay) return true;
    fail(reject, "a rejection limit other than the delay");
    return std::nullopt;
}

void BodyTranslator::driveTarget(const Place& target, const Value& value,
                                 const std::optional<Value>& after, bool rejects) {
    const eir::Type timeType = eir::Type::bits(64, true, false);
    if (target.whole) {
        const Value later = after.value_or(constant(0, timeType, nullptr));
        emit(eir::Instruction::make(rejects ? eir::Opcode::Drive : eir::Opcode::DriveTransport, {},
                                    eir::Operand::object(target.objectIndex),
                                    eir::Operand::reg(value.reg), eir::Operand::reg(later.reg)));
        return;
    }

    // An element or a slice with no delay: one transaction in the next delta cycle, which is the
    // same whether the assignment is inertial or transport.
    if (!after) {
        emit(eir::Instruction::make(
            eir::Opcode::DrivePart, {}, eir::Operand::object(target.objectIndex),
            eir::Operand::reg(value.reg), eir::Operand::reg(offsetRegister(target))));
        return;
    }

    // A part's offset and delay travel in one register: the offset low, the delay above it.
    const eir::Type pair = eir::Type::bits(128, false, false);
    const Value offset = resize(
        Value{.reg = offsetRegister(target),
              .type = target.offset ? target.offset->type : eir::Type::bits(32, false, false),
              .vhdlType = nullptr},
        128);
    const Value later = resize(*after, 128);
    const std::uint32_t shifted = newRegister(pair);
    emit(eir::Instruction::make(
        eir::Opcode::ShiftLeft, eir::Operand::reg(shifted), eir::Operand::reg(later.reg),
        eir::Operand::reg(constant(64, eir::Type::bits(32, false, false), nullptr).reg)));
    const std::uint32_t both = newRegister(pair);
    emit(eir::Instruction::make(eir::Opcode::Or, eir::Operand::reg(both),
                                eir::Operand::reg(offset.reg), eir::Operand::reg(shifted)));
    emit(eir::Instruction::make(rejects ? eir::Opcode::DrivePartAfter
                                        : eir::Opcode::DriveTransportPart,
                                {}, eir::Operand::object(target.objectIndex),
                                eir::Operand::reg(value.reg), eir::Operand::reg(both)));
}

std::optional<BodyTranslator::AggregateTarget> BodyTranslator::aggregateTarget(tree_t aggregate) {
    AggregateTarget result;
    const auto partOf = [this](tree_t name) -> std::optional<AggregateTarget> {
        if (tree_kind(name) == T_AGGREGATE) return aggregateTarget(name);
        std::optional<Place> named = place(name);
        if (!named) return std::nullopt;
        const std::uint32_t width = named->empty ? 0 : named->layout.storage.bitWidth();
        AggregateTarget one;
        one.parts.push_back(AggregatePart{.place = std::move(*named), .offset = 0});
        one.width = width;
        return one;
    };
    const auto append = [&result](AggregateTarget&& part, std::uint32_t offset) {
        for (AggregatePart& each : part.parts) {
            each.offset += offset;
            result.parts.push_back(std::move(each));
        }
    };

    if (type_is_record(tree_type(aggregate))) {
        const std::optional<Layout> layout = layoutFor(tree_type(aggregate));
        if (!layout) {
            fail(aggregate, "an aggregate target of this record");
            return std::nullopt;
        }
        std::size_t next = 0;
        for (unsigned index = 0; index < tree_assocs(aggregate); ++index) {
            tree_t association = tree_assoc(aggregate, index);
            std::size_t position = 0;
            if (tree_subkind(association) == A_POS) {
                position = next++;
            } else if (tree_subkind(association) == A_NAMED
                       && tree_kind(tree_name(association)) == T_REF
                       && tree_has_ref(tree_name(association))
                       && tree_kind(tree_ref(tree_name(association))) == T_FIELD_DECL) {
                position = tree_pos(tree_ref(tree_name(association)));
            } else {
                fail(association, "this element of an aggregate target");
                return std::nullopt;
            }
            if (position >= layout->fields.size()) {
                fail(association, "an aggregate target with more elements than fields");
                return std::nullopt;
            }
            std::optional<AggregateTarget> part = partOf(tree_value(association));
            if (!part) return std::nullopt;
            append(std::move(*part), static_cast<std::uint32_t>(layout->fieldOffsets[position]));
        }
        result.width = layout->storage.bitWidth();
        return result;
    }

    // An array's names in order from its left, which is its highest bits; each an element, or in
    // VHDL-2008 a slice of the aggregate's own type.
    std::vector<AggregateTarget> elements;
    for (unsigned index = 0; index < tree_assocs(aggregate); ++index) {
        tree_t association = tree_assoc(aggregate, index);
        if (tree_subkind(association) != A_POS && tree_subkind(association) != A_CONCAT) {
            fail(association, "an aggregate target naming its elements' indices");
            return std::nullopt;
        }
        std::optional<AggregateTarget> part = partOf(tree_value(association));
        if (!part) return std::nullopt;
        result.width += part->width;
        elements.push_back(std::move(*part));
    }
    std::uint32_t top = result.width;
    for (AggregateTarget& element : elements) {
        top -= element.width;
        append(std::move(element), top);
    }
    return result;
}

BodyTranslator::Value BodyTranslator::bitsOf(const Value& value, std::uint32_t offset,
                                             std::uint32_t width) {
    const eir::Type type = eir::Type::bits(width, false, false);
    const std::uint32_t bits = newRegister(type);
    emit(eir::Instruction::make(
        eir::Opcode::PartSelect, eir::Operand::reg(bits), eir::Operand::reg(value.reg),
        eir::Operand::reg(constant(offset, eir::Type::bits(32, false, false), nullptr).reg)));
    return Value{.reg = bits, .type = type, .vhdlType = nullptr};
}

bool BodyTranslator::variableAssignment(tree_t statement) {
    tree_t name = tree_target(statement);
    if (tree_kind(name) == T_ARRAY_REF || tree_kind(name) == T_ARRAY_SLICE) {
        if (const Value* string = runTimeString(tree_value(name)))
            return runTimeStringAssignment(name, *string, tree_value(statement));
    }
    if (tree_kind(name) == T_AGGREGATE) {
        // Every part is taken from the value before any is assigned, so `(a, b) := (b, a)` swaps.
        const std::optional<AggregateTarget> target = aggregateTarget(name);
        if (!target) return false;
        const std::optional<Layout> expected = layoutFor(tree_type(name));
        const std::optional<Value> value =
            expression(tree_value(statement), expected ? &*expected : nullptr);
        if (!value) return false;
        if (value->type.bitWidth() != target->width) {
            const std::optional<Layout> layout = layoutFor(tree_type(name));
            failLength(name, value->type.bitWidth(), target->width, layout ? &*layout : nullptr,
                       "the aggregate");
            return true;
        }
        std::vector<Value> pieces;
        pieces.reserve(target->parts.size());
        for (const AggregatePart& part : target->parts) {
            pieces.push_back(part.place.empty ? *value
                                              : bitsOf(*value, part.offset,
                                                       part.place.layout.storage.bitWidth()));
        }
        for (std::size_t index = 0; index < target->parts.size(); ++index) {
            const Place& part = target->parts[index].place;
            if (part.empty) continue;
            if (!part.isVariable)
                return fail(name, "assigning a variable that is not declared by the process");
            assignVariable(part, pieces[index]);
        }
        Forgetting forgetting{.followed = &followed, .folder = &folders.back()};
        tree_visit_only(name, forgetReference, &forgetting, T_REF);
        return true;
    }

    if (tree_kind(name) == T_ARRAY_SLICE && !folder().range(tree_range(name, 0)))
        return movingSliceAssignment(statement);
    const std::optional<Place> target = place(name);
    if (!target) return false;
    if (target->empty) return true;
    if (!target->isVariable)
        return fail(name, "assigning a variable that is not declared by the process");

    const std::optional<Value> value = expression(tree_value(statement), &target->layout);
    if (!value) return false;
    if (!target->layout.isComposite()) checkScalar(*value, tree_type(name), tree_value(statement));
    const std::uint32_t width = target->layout.storage.bitWidth();
    if (target->layout.isComposite() && value->type.bitWidth() != width) {
        failLength(name, value->type.bitWidth(), width, &target->layout, "the variable");
        return true;
    }
    assignVariable(*target, resize(*value, width));

    // A followed variable holds what it is assigned where that folds, with what it held before.
    if (tree_kind(name) == T_REF && tree_has_ref(name) && followed.contains(tree_ref(name))) {
        if (const std::optional<std::int64_t> known = folder().integer(tree_value(statement)))
            folders.back().bind(tree_ref(name), *known);
        else
            folders.back().unbind(tree_ref(name));
    }
    return true;
}

BodyTranslator::KnownValues BodyTranslator::knownValues() const {
    KnownValues known;
    for (tree_t variable : followed) {
        if (const std::optional<std::int64_t> value = folder().boundValue(variable))
            known.emplace(variable, *value);
    }
    return known;
}

void BodyTranslator::restoreKnownValues(const KnownValues& known) {
    for (tree_t variable : followed) {
        if (const auto found = known.find(variable); found != known.end())
            folders.back().bind(variable, found->second);
        else
            folders.back().unbind(variable);
    }
}

void BodyTranslator::forgetAssignedIn(tree_t statement) {
    if (followed.empty()) return;
    Forgetting forgetting{.followed = &followed, .folder = &folders.back()};
    tree_visit_only(statement, forgetTarget, &forgetting, T_VAR_ASSIGN);
    tree_visit_only(statement, forgetActuals, &forgetting, T_PCALL);
}

void BodyTranslator::assignVariable(const Place& target, const Value& value) {
    if (target.isShared) {
        const eir::Operand object = eir::Operand::object(target.objectIndex);
        if (target.whole) {
            emit(eir::Instruction::make(eir::Opcode::Store, {}, object,
                                        eir::Operand::reg(value.reg)));
        } else {
            emit(eir::Instruction::make(eir::Opcode::StorePart, {}, object,
                                        eir::Operand::reg(value.reg),
                                        eir::Operand::reg(offsetRegister(target))));
        }
        noteWrite(target);
        return;
    }
    if (target.whole) {
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(target.variable.reg),
                                    eir::Operand::reg(value.reg)));
    } else {
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(target.variable.reg),
                                    eir::Operand::reg(value.reg),
                                    eir::Operand::reg(offsetRegister(target))));
    }
}

bool BodyTranslator::ifStatement(tree_t statement) {
    const std::uint32_t join = newBlock("if-join");

    // Every branch starts from what the variables held before, and the join knows what every
    // path that reaches it agrees on.
    const KnownValues before = knownValues();
    std::optional<KnownValues> joined;
    const auto arrive = [&] {
        if (terminated()) return;
        KnownValues here = knownValues();
        joined = joined ? common(*joined, here) : std::move(here);
    };
    bool fallsThrough = true;

    // Whether any branch is chosen at run time. When none is, the branch chosen here is the only
    // way on, and if it leaves the sequence the statements after the `if` cannot run.
    bool chosenAtRunTime = false;
    const auto leavesSequence = [&] { return !chosenAtRunTime && terminated(); };

    const unsigned count = tree_conds(statement);
    for (unsigned index = 0; index < count; ++index) {
        tree_t branch = tree_cond(statement, index);
        if (!tree_has_value(branch)) {
            if (!statements(branch)) return false;
            unreachableAfter = leavesSequence();
            arrive();
            jump(join);
            fallsThrough = false;
            break;
        }

        statementLocation = owner.locate(branch);

        // A condition known statically chooses its branch here, as a generate statement's does:
        // in a subprogram specialised for its bounds, that is how a guard for a case that cannot
        // arise leaves nothing behind.
        if (const std::optional<std::int64_t> known = folder().integer(tree_value(branch))) {
            if (*known == 0) {
                noteDriversIn(branch);
                continue;
            }
            if (!statements(branch)) return false;
            unreachableAfter = leavesSequence();
            arrive();
            jump(join);
            fallsThrough = false;
            // Nor does any branch after the one chosen run.
            for (unsigned later = index + 1; later < count; ++later)
                noteDriversIn(tree_cond(statement, later));
            break;
        }

        chosenAtRunTime = true;
        const std::optional<Value> condition = expression(tree_value(branch));
        if (!condition) return false;
        const std::uint32_t taken = newBlock("if-then");
        const std::uint32_t next = newBlock("if-else");
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                    eir::Operand::block(taken), eir::Operand::block(next)));
        selectBlock(taken);
        if (!statements(branch)) return false;
        arrive();
        jump(join);
        selectBlock(next);
        restoreKnownValues(before);
    }
    if (fallsThrough) arrive();
    jump(join);
    selectBlock(join);
    restoreKnownValues(joined.value_or(before));
    return true;
}

bool BodyTranslator::coverChoice(const Value& selector, tree_t choice, CoveredChoices& covered) {
    const auto twice = [&] {
        owner.illegal(choice, "an earlier choice of this case statement covers the same value");
        return false;
    };
    if (selector.layout.isArray()) {
        if (!tree_has_name(choice)) return true;
        std::optional<eir::BitVector> bits =
            constantBits(tree_name(choice), selector.layout, folder());
        if (!bits) return true;
        if (std::ranges::find(covered.arrays, *bits) != covered.arrays.end()) return twice();
        covered.arrays.push_back(std::move(*bits));
        return true;
    }

    std::optional<Folder::Range> span;
    if (tree_has_name(choice)) {
        if (const std::optional<std::int64_t> value = folder().integer(tree_name(choice)))
            span = Folder::Range{.left = *value, .right = *value, .ascending = true};
    } else if (tree_ranges(choice) == 1) {
        span = folder().range(tree_range(choice, 0));
    }
    if (!span) covered.complete = false;
    if (!span || span->length() == 0) return true;
    for (const Folder::Range& earlier : covered.scalars) {
        if (span->low() <= earlier.high() && earlier.low() <= span->high()) return twice();
    }
    covered.scalars.push_back(*span);
    return true;
}

bool BodyTranslator::coversEvery(const Value& selector, const CoveredChoices& covered) {
    if (!covered.complete || selector.layout.isArray()) return true;
    const std::optional<Folder::Range> values = folder().rangeOf(selector.vhdlType);
    if (!values) return true;
    // No two choices cover the same value, so what they cover of the type is a sum.
    std::int64_t missing = values->length();
    for (const Folder::Range& span : covered.scalars) {
        const std::int64_t low = std::max(span.low(), values->low());
        const std::int64_t high = std::min(span.high(), values->high());
        if (low <= high) missing -= high - low + 1;
    }
    return missing <= 0;
}

std::optional<BodyTranslator::Value> BodyTranslator::choiceTest(const Value& selector,
                                                                tree_t choice) {
    if (tree_has_name(choice)) {
        const std::optional<Value> value =
            expression(tree_name(choice), selector.layout.isArray() ? &selector.layout : nullptr);
        if (!value) return std::nullopt;
        if (selector.layout.isArray() && value->type.bitWidth() != selector.type.bitWidth()) {
            fail(choice, "a choice of another length than the case selector");
            return std::nullopt;
        }
        return Value{
            .reg = compare(eir::Opcode::Equal, selector, resize(*value, selector.type.bitWidth())),
            .type = eir::Type::bits(1, false, false),
            .vhdlType = nullptr};
    }

    if (tree_ranges(choice) == 1 && !selector.layout.isArray()) {
        const std::optional<Folder::Range> range = folder().range(tree_range(choice, 0));
        if (!range) {
            fail(choice, "a choice whose range is not static");
            return std::nullopt;
        }
        const Value low = constant(range->low(), selector.type, selector.vhdlType);
        const Value high = constant(range->high(), selector.type, selector.vhdlType);
        const std::uint32_t above = compare(eir::Opcode::LessEqual, low, selector);
        const std::uint32_t below = compare(eir::Opcode::LessEqual, selector, high);
        const std::uint32_t both = newRegister(eir::Type::bits(1, false, false));
        emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(both),
                                    eir::Operand::reg(above), eir::Operand::reg(below)));
        return Value{.reg = both, .type = eir::Type::bits(1, false, false), .vhdlType = nullptr};
    }

    fail(choice, "this kind of choice");
    return std::nullopt;
}

bool BodyTranslator::caseStatement(tree_t statement) {
    const std::optional<Value> selector = expression(tree_value(statement));
    if (!selector) return false;
    const bool discrete = selector->type.isBits() && !selector->layout.isArray()
                          && type_is_discrete(selector->vhdlType);
    const bool characters =
        selector->layout.isArray() && type_is_enum(selector->layout.elementType);
    if (!discrete && !characters)
        return fail(statement, "a case statement whose selector is not discrete or an array of "
                               "enumeration values");

    // A chain of tests in the order the alternatives are written. The choices of a case statement
    // cover every value once and only once (IEEE 1076 section 10.9), so the order changes nothing
    // but how many tests a value passes on the way. NVC checks that of the choices it knows, and
    // this of those that take a generic's value.
    CoveredChoices covered;
    const std::uint32_t join = newBlock("case-join");
    const KnownValues before = knownValues();
    std::optional<KnownValues> joined;
    const auto arrive = [&] {
        if (terminated()) return;
        KnownValues here = knownValues();
        joined = joined ? common(*joined, here) : std::move(here);
    };
    const unsigned alternatives = tree_stmts(statement);
    for (unsigned index = 0; index < alternatives; ++index) {
        tree_t alternative = tree_stmt(statement, index);
        const std::uint32_t body = newBlock("case-item");
        const unsigned choices = tree_choices(alternative);
        for (unsigned choiceIndex = 0; choiceIndex < choices; ++choiceIndex) {
            tree_t choice = tree_choice(alternative, choiceIndex);
            const bool others = !tree_has_name(choice) && tree_ranges(choice) == 0;
            if (others) {
                covered.complete = false;
                jump(body);
                break;
            }
            if (!coverChoice(*selector, choice, covered)) return false;
            const std::optional<Value> test = choiceTest(*selector, choice);
            if (!test) return false;
            const std::uint32_t next = newBlock("case-test");
            emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(test->reg),
                                        eir::Operand::block(body), eir::Operand::block(next)));
            selectBlock(next);
        }
        const std::uint32_t untested = current;

        selectBlock(body);
        if (!statements(alternative)) return false;
        arrive();
        jump(join);
        selectBlock(untested);
        restoreKnownValues(before);
    }
    if (!coversEvery(*selector, covered)) {
        owner.illegal(statement, std::format("the choices of this case statement do not cover "
                                             "every value of {}, and it has no others",
                                             type_pp(selector->vhdlType)));
        return false;
    }
    // What no choice matched, which only a case without `others` leaves reachable here.
    arrive();
    jump(join);
    selectBlock(join);
    restoreKnownValues(joined.value_or(before));
    return true;
}

bool BodyTranslator::whileLoop(tree_t statement) {
    const std::uint32_t head = newBlock("loop-head");
    const std::uint32_t body = newBlock("loop-body");
    const std::uint32_t exit = newBlock("loop-exit");
    jump(head);

    // An iteration starts from what the last left, so what the loop assigns is known nowhere in
    // it, nor after it.
    forgetAssignedIn(statement);
    const KnownValues entry = knownValues();

    selectBlock(head);
    if (tree_kind(statement) == T_WHILE && tree_has_value(statement)) {
        const std::optional<Value> condition = expression(tree_value(statement));
        if (!condition) return false;
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                    eir::Operand::block(body), eir::Operand::block(exit)));
    } else {
        jump(body);
    }

    selectBlock(body);
    loops.push_back(Loop{.label = tree_has_ident(statement) ? tree_ident(statement) : nullptr,
                         .exitBlock = exit,
                         .nextBlock = head});
    const bool translated = statements(statement);
    loops.pop_back();
    if (!translated) return false;
    jump(head);

    selectBlock(exit);
    restoreKnownValues(entry);
    return true;
}

bool BodyTranslator::forLoop(tree_t statement) {
    if (tree_decls(statement) != 1 || tree_ranges(statement) != 1)
        return fail(statement, "this form of for loop");
    tree_t parameter = tree_decl(statement, 0);
    type_t type = tree_type(parameter);
    const std::optional<eir::Type> storage = scalarStorage(type);
    if (!storage) return fail(statement, std::string("a loop over ") + type_pp(type));

    // The bounds are evaluated once, before the first iteration (IEEE 1076 section 10.10). An
    // attribute's range, `v'range`, has bounds the adapter has folded.
    tree_t range = tree_range(statement, 0);

    // A static null range runs nothing, and what it would run, `rv(i) := ...` of an array as null
    // as it is, is not translated, though the process drives what it assigns all the same; unless
    // it calls a procedure, which may drive what only its translation shows.
    if (const std::optional<Folder::Range> folded = folder().range(range);
        folded && folded->length() == 0
        && tree_visit_only(statement, nullptr, nullptr, T_PCALL) == 0) {
        noteDriversIn(statement);
        return true;
    }

    // A slice whose bounds move with the parameter, `d(4*i+3 downto 4*i)`, has a length only each
    // iteration's value shows, so a loop with one is unrolled, each iteration with its value.
    if (const std::optional<Folder::Range> folded = folder().range(range);
        folded && folded->length() <= MaxUnrolledIterations && slicesMoveWith(statement, parameter))
        return unrolledLoop(statement, parameter, *folded);

    bool ascending = tree_subkind(range) == RANGE_TO;
    std::optional<Value> left;
    std::optional<Value> right;
    if (tree_subkind(range) == RANGE_TO || tree_subkind(range) == RANGE_DOWNTO) {
        left = expression(tree_left(range));
        right = expression(tree_right(range));
    } else if (const Value* string = runTimeStringRange(range)) {
        // `s'range` or `s'reverse_range` of a string of run-time length, whose bounds the kernel
        // holds.
        const bool reversed = tree_subkind(tree_value(range)) == ATTR_REVERSE_RANGE;
        const StringBounds bounds = stringBounds(*string, range);
        ascending = string->layout.index.ascending != reversed;
        left = reversed ? bounds.right : bounds.left;
        right = reversed ? bounds.left : bounds.right;
    } else {
        const std::optional<Folder::Range> folded = folder().range(range);
        if (!folded) return fail(range, "a loop over a range that is not static");
        ascending = folded->ascending;
        left = constant(folded->left, *storage, type);
        right = constant(folded->right, *storage, type);
    }
    if (!left || !right) return false;
    // Copied, since a bound naming a variable is that variable's register, which the body may
    // assign without moving the range.
    const Value first = resize(*left, storage->bitWidth());
    const Value last{.reg = newRegister(*storage), .type = *storage, .vhdlType = type};
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(last.reg),
                                eir::Operand::reg(resize(*right, storage->bitWidth()).reg)));

    const Value index{.reg = newRegister(*storage), .type = *storage, .vhdlType = type};
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(index.reg),
                                eir::Operand::reg(first.reg)));

    // The bounds were taken with what the variables held before; an iteration starts from what
    // the last left.
    forgetAssignedIn(statement);
    const KnownValues entry = knownValues();

    // A null range runs no iteration at all. Otherwise the loop runs from the left bound and stops
    // after the right one, testing for the last value before stepping rather than after, so that a
    // range ending at the type's last value does not step past it.
    const std::uint32_t body = newBlock("for-body");
    const std::uint32_t step = newBlock("for-step");
    const std::uint32_t advance = newBlock("for-advance");
    const std::uint32_t exit = newBlock("for-exit");
    const std::uint32_t empty = ascending ? compare(eir::Opcode::LessThan, last, first)
                                          : compare(eir::Opcode::LessThan, first, last);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(empty),
                                eir::Operand::block(exit), eir::Operand::block(body)));

    selectBlock(body);
    locals[parameter] = index;
    if (const std::optional<Folder::Range> folded = folder().range(range))
        loopRanges[parameter] = *folded;
    else
        loopRanges.erase(parameter);
    loops.push_back(Loop{.label = tree_has_ident(statement) ? tree_ident(statement) : nullptr,
                         .exitBlock = exit,
                         .nextBlock = step});
    const bool translated = statements(statement);
    loops.pop_back();
    loopRanges.erase(parameter);
    if (!translated) return false;
    jump(step);

    selectBlock(step);
    const std::uint32_t done = compare(eir::Opcode::Equal, index, last);
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(done),
                                eir::Operand::block(exit), eir::Operand::block(advance)));

    selectBlock(advance);
    const Value one = constant(1, *storage, type);
    const std::uint32_t stepped = newRegister(*storage);
    emit(eir::Instruction::make(ascending ? eir::Opcode::Add : eir::Opcode::Subtract,
                                eir::Operand::reg(stepped), eir::Operand::reg(index.reg),
                                eir::Operand::reg(one.reg)));
    emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(index.reg),
                                eir::Operand::reg(stepped)));
    jump(body);

    selectBlock(exit);
    restoreKnownValues(entry);
    return true;
}

bool BodyTranslator::slicesMoveWith(tree_t loop, tree_t parameter) {
    std::vector<tree_t> slices;
    tree_visit_only(
        loop,
        [](tree_t slice, void* context) {
            static_cast<std::vector<tree_t>*>(context)->push_back(slice);
        },
        &slices, T_ARRAY_SLICE);

    struct Search {
        tree_t parameter;
        bool found;
    };

    Search search{.parameter = parameter, .found = false};
    for (tree_t slice : slices) {
        tree_visit_only(
            tree_range(slice, 0),
            [](tree_t reference, void* context) {
                auto* searching = static_cast<Search*>(context);
                if (tree_has_ref(reference) && tree_ref(reference) == searching->parameter)
                    searching->found = true;
            },
            &search, T_REF);
        if (search.found) return true;
    }
    return false;
}

bool BodyTranslator::unrolledLoop(tree_t statement, tree_t parameter, const Folder::Range& range) {
    // Each iteration is translated in a folder of its own, which goes with it; what the loop
    // assigns is forgotten here, so that it is not known in an iteration after the first, nor
    // after the loop.
    forgetAssignedIn(statement);
    const std::uint32_t exit = newBlock("for-exit");
    ident_t label = tree_has_ident(statement) ? tree_ident(statement) : nullptr;
    for (std::int64_t offset = 0; offset < range.length(); ++offset) {
        const std::int64_t value = range.ascending ? range.left + offset : range.left - offset;
        const std::uint32_t next = newBlock("for-next");
        Folder bound = folder();
        bound.bind(parameter, value);
        folders.push_back(std::move(bound));
        loops.push_back(Loop{.label = label, .exitBlock = exit, .nextBlock = next});
        const bool translated = statements(statement);
        loops.pop_back();
        folders.pop_back();
        if (!translated) return false;
        jump(next);
        selectBlock(next);
    }
    jump(exit);
    selectBlock(exit);
    return true;
}

bool BodyTranslator::loopJump(tree_t statement, bool isExit) {
    // An unlabelled `exit` or `next` leaves the innermost loop; a labelled one the loop of that
    // label, which may be further out.
    auto target = loops.rbegin();
    if (tree_has_ident2(statement)) {
        ident_t label = tree_ident2(statement);
        target = std::ranges::find_if(loops.rbegin(), loops.rend(),
                                      [label](const Loop& loop) { return loop.label == label; });
    }
    if (target == loops.rend()) return fail(statement, "an exit or next outside its loop");
    const std::uint32_t destination = isExit ? target->exitBlock : target->nextBlock;

    if (!tree_has_value(statement)) {
        jump(destination);
        return true;
    }
    const std::optional<Value> condition = expression(tree_value(statement));
    if (!condition) return false;
    const std::uint32_t stay = newBlock(isExit ? "exit-not-taken" : "next-not-taken");
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                eir::Operand::block(destination), eir::Operand::block(stay)));
    selectBlock(stay);
    return true;
}

bool BodyTranslator::waitStatement(tree_t statement) {
    if (!isProcess) return fail(statement, "a wait in a function");
    // Suspending releases the kernel's scratch, and with it the strings a subprogram holds.
    if (scratchHeld > 0)
        return fail(statement, "a wait in a subprogram holding a string of run-time length");
    const bool hasDelay = tree_has_delay(statement);
    const bool hasCondition = tree_has_value(statement);
    const unsigned triggerCount = tree_triggers(statement);

    if (hasDelay && triggerCount == 0 && !hasCondition) {
        const std::optional<Value> amount = delay(tree_delay(statement));
        if (!amount) return false;
        const std::uint32_t resume = newBlock("after-wait");
        emit(eir::Instruction::make(eir::Opcode::WaitTime, {}, eir::Operand::reg(amount->reg),
                                    eir::Operand::block(resume)));
        selectBlock(resume);
        return true;
    }

    // `wait;`, `wait on`, and `wait until`, which is a `wait on` what its condition reads repeated
    // until the condition holds (IEEE 1076 section 10.2). NVC fills in the sensitivity of a `wait
    // until` that names none.
    std::vector<eir::SensitivityEntry> entries;
    for (unsigned index = 0; index < triggerCount; ++index) {
        tree_t trigger = tree_trigger(statement, index);
        // An element outside its signal's bounds, which NVC lists for `when N = 0 or s(0) = '1'`
        // of a null `s`, never changes.
        if (designatesNothing(trigger)) continue;
        const std::optional<Place> watched = place(trigger);
        if (!watched) return false;
        if (watched->isVariable)
            return fail(trigger, "waiting on something that is not a signal of the architecture");
        if (watched->offset)
            return fail(trigger, "waiting on an element a signal selects at run time");
        noteRead(watched->objectIndex);
        eir::SensitivityEntry entry{.objectIndex = watched->objectIndex};
        if (!watched->whole) {
            entry.lowBit = static_cast<std::uint32_t>(watched->staticOffset);
            entry.width = watched->layout.storage.bitWidth();
        }
        entries.push_back(entry);
    }
    if (hasCondition && entries.empty() && !hasDelay)
        return fail(statement, "a wait until whose condition reads no signal");

    // With a timeout too, each suspension waits for what is left of it, and a resumption at its
    // end is the timeout, which ends the wait whatever the condition (IEEE 1076 section 10.2).
    const eir::Type timeType = eir::Type::bits(64, true, false);
    const auto readTime = [&] {
        const Value now{.reg = newRegister(timeType), .type = timeType, .vhdlType = nullptr};
        emit(eir::Instruction::make(eir::Opcode::ReadTime, eir::Operand::reg(now.reg)));
        return now;
    };
    std::optional<Value> deadline;
    if (hasDelay) {
        const std::optional<Value> amount = delay(tree_delay(statement));
        if (!amount) return false;
        const Value start = readTime();
        deadline = Value{.reg = newRegister(timeType), .type = timeType, .vhdlType = nullptr};
        emit(eir::Instruction::make(eir::Opcode::Add, eir::Operand::reg(deadline->reg),
                                    eir::Operand::reg(start.reg),
                                    eir::Operand::reg(resize(*amount, 64).reg)));
    }

    const auto list = static_cast<std::uint32_t>(process.eventLists.size());
    process.eventLists.push_back(std::move(entries));
    const std::uint32_t suspend = newBlock("wait");
    const std::uint32_t timed = hasDelay ? newBlock("wait-timed") : 0;
    const std::uint32_t test = hasCondition ? newBlock("wait-test") : 0;
    const std::uint32_t resume = newBlock("after-wait");
    std::uint32_t woken = hasCondition ? test : resume;
    if (hasDelay) woken = timed;
    jump(suspend);
    selectBlock(suspend);
    if (deadline) {
        const Value now = readTime();
        const std::uint32_t left = newRegister(timeType);
        emit(eir::Instruction::make(eir::Opcode::Subtract, eir::Operand::reg(left),
                                    eir::Operand::reg(deadline->reg), eir::Operand::reg(now.reg)));
        emit(eir::Instruction::make(eir::Opcode::WaitEventsFor, {}, eir::Operand::immediate(list),
                                    eir::Operand::block(woken), eir::Operand::reg(left)));
        selectBlock(timed);
        const std::uint32_t early = compare(eir::Opcode::LessThan, readTime(), *deadline);
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(early),
                                    eir::Operand::block(hasCondition ? test : resume),
                                    eir::Operand::block(resume)));
    } else {
        emit(eir::Instruction::make(eir::Opcode::WaitEvents, {}, eir::Operand::immediate(list),
                                    eir::Operand::block(woken)));
    }
    if (hasCondition) {
        selectBlock(test);
        const std::optional<Value> condition = expression(tree_value(statement));
        if (!condition) return false;
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                    eir::Operand::block(resume), eir::Operand::block(suspend)));
    }
    selectBlock(resume);
    return true;
}

bool BodyTranslator::assertion(tree_t statement) {
    const std::optional<Value> condition = expression(tree_value(statement));
    if (!condition) return false;

    const std::uint32_t failed = newBlock("assert-fail");
    const std::uint32_t join = newBlock("assert-join");
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(condition->reg),
                                eir::Operand::block(join), eir::Operand::block(failed)));

    selectBlock(failed);
    std::optional<Value> severity;
    if (tree_has_severity(statement)) {
        severity = expression(tree_severity(statement));
        if (!severity) return false;
    }
    // An assertion's default severity is error, and its default message the standard's own
    // (IEEE 1076 section 10.3).
    if (!severity)
        severity = constant(eir::SeverityError, eir::Type::bits(8, false, false), nullptr);
    if (!emitReport(statement, *severity,
                    tree_has_message(statement) ? tree_message(statement) : nullptr,
                    "Assertion violation."))
        return false;
    jump(join);
    selectBlock(join);
    return true;
}

bool BodyTranslator::report(tree_t statement) {
    std::optional<Value> severity;
    if (tree_has_severity(statement)) {
        severity = expression(tree_severity(statement));
        if (!severity) return false;
    } else {
        severity = constant(eir::SeverityNote, eir::Type::bits(8, false, false), nullptr);
    }
    return emitReport(statement, *severity, tree_message(statement), "");
}

bool BodyTranslator::emitReport(tree_t where, const Value& severity, tree_t message,
                                std::string_view fallback) {
    eir::SysTaskCall call;
    call.kind = eir::SysTaskKind::Report;
    call.location = owner.locate(where);
    call.arguments.push_back(
        eir::SysTaskArgument{.value = eir::Operand::reg(severity.reg), .type = severity.type});

    std::string format;
    if (message != nullptr) {
        if (!messageParts(message, format, call.arguments)) return false;
    } else {
        format = fallback;
    }
    call.formatIndex = addString(std::move(format));
    emit(eir::Instruction::make(eir::Opcode::SysTask, {},
                                eir::Operand::sysCall(addSysCall(std::move(call)))));
    releaseMessageScratch();
    return true;
}

std::optional<BodyTranslator::Value> BodyTranslator::characterString(tree_t operand,
                                                                     type_t string) {
    // Each element's literal, the character it is, in a string as long as the vector (IEEE 1076
    // section 5.7): the literals' characters are a table the element's code picks from.
    const std::optional<Value> array = this->expression(operand);
    if (!array) return std::nullopt;
    type_t element = array->layout.elementType;
    if (!array->layout.isArray() || !array->layout.inner.empty() || element == nullptr
        || !type_is_enum(element)) {
        fail(operand, "a to_string of this array");
        return std::nullopt;
    }
    type_t base = type_base_recur(element);
    const unsigned count = type_enum_literals(base);
    eir::BitVector table = eir::BitVector::filled(count * 8, eir::Logic::Zero);
    for (unsigned code = 0; code < count; ++code) {
        const std::string_view literal = istr(tree_ident(type_enum_literal(base, code)));
        if (literal.size() != 3 || literal.front() != '\'') {
            fail(operand, "a to_string of an array whose elements are not characters");
            return std::nullopt;
        }
        eir::bitops::assignPartAt(
            table.mutableRef(),
            eir::BitVector::fromUInt64(static_cast<unsigned char>(literal[1]), 8).ref(),
            static_cast<std::uint64_t>(code) * 8);
    }
    const Layout tableLayout{.storage = eir::Type::bits(table.width(), false, false)};
    const Value characters = constantArray(table, tableLayout, nullptr);

    const Layout& layout = array->layout;
    const auto length = static_cast<std::uint32_t>(layout.index.length());

    // A null array's is the null string.
    if (layout.isNull()) {
        const std::optional<Layout> none = nullLayout(
            Folder::Range{.left = 1, .right = 0, .ascending = true}, type_elem(string), folder());
        if (none) return constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *none, string);
    }
    const std::optional<Layout> held = arrayLayout(
        Folder::Range{.left = 1, .right = length, .ascending = true}, type_elem(string), folder());
    if (!held) {
        fail(operand, "a to_string of this array");
        return std::nullopt;
    }
    const Layout& stringLayout = *held;
    Value result =
        constantArray(eir::BitVector::filled(length * 8, eir::Logic::Zero), stringLayout, string);
    const eir::Type byte = eir::Type::bits(8, false, false);
    const eir::Type offsetType = eir::Type::bits(32, false, false);
    for (std::uint32_t position = 0; position < length; ++position) {
        // The left element is highest in both, so element and character share their offset.
        const std::int64_t from =
            static_cast<std::int64_t>(length - 1 - position) * layout.elementBits;
        const std::uint32_t code = newRegister(eir::Type::bits(layout.elementBits, false, false));
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(code),
                                    eir::Operand::reg(array->reg),
                                    eir::Operand::reg(constant(from, offsetType, nullptr).reg)));
        const Value at = resize(Value{.reg = code,
                                      .type = eir::Type::bits(layout.elementBits, false, false),
                                      .vhdlType = nullptr},
                                32);
        const std::uint32_t scaled = newRegister(offsetType);
        emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(scaled),
                                    eir::Operand::reg(at.reg),
                                    eir::Operand::reg(constant(8, offsetType, nullptr).reg)));
        const std::uint32_t character = newRegister(byte);
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(character),
                                    eir::Operand::reg(characters.reg), eir::Operand::reg(scaled)));
        const std::int64_t to = static_cast<std::int64_t>(length - 1 - position) * 8;
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(character),
                                    eir::Operand::reg(constant(to, offsetType, nullptr).reg)));
    }
    result.layout = stringLayout;
    return result;
}

std::optional<BodyTranslator::Value> BodyTranslator::digitString(tree_t expression,
                                                                 unsigned bitsPerDigit) {
    tree_t operand = tree_value(tree_param(expression, 0));
    const std::optional<Value> array = this->expression(operand);
    if (!array) return std::nullopt;
    const Layout& layout = array->layout;
    if (!layout.isArray() || !layout.inner.empty()) {
        fail(expression, "a to_hstring or to_ostring of this array");
        return std::nullopt;
    }
    const auto bits = static_cast<std::uint32_t>(layout.isNull() ? 0 : layout.index.length());
    const std::uint32_t length = (bits + bitsPerDigit - 1) / bitsPerDigit;

    // A null vector's is the null string.
    if (length == 0) {
        const std::optional<Layout> none =
            nullLayout(Folder::Range{.left = 1, .right = 0, .ascending = true},
                       type_elem(tree_type(expression)), folder());
        if (!none) {
            fail(expression, "a to_hstring or to_ostring of this array");
            return std::nullopt;
        }
        return constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *none,
                             tree_type(expression));
    }
    const std::optional<Layout> string =
        arrayLayout(Folder::Range{.left = 1, .right = length, .ascending = true},
                    type_elem(tree_type(expression)), folder());
    if (!string) {
        fail(expression, "a to_hstring or to_ostring of this array");
        return std::nullopt;
    }

    // The digits' characters, the one for a value at that value's byte.
    constexpr std::string_view Digits = "0123456789ABCDEF";
    eir::BitVector table = eir::BitVector::filled(Digits.size() * 8, eir::Logic::Zero);
    for (std::size_t value = 0; value < Digits.size(); ++value) {
        eir::bitops::assignPartAt(
            table.mutableRef(),
            eir::BitVector::fromUInt64(static_cast<unsigned char>(Digits[value]), 8).ref(),
            static_cast<std::uint64_t>(value) * 8);
    }
    const Value characters = constantArray(
        table, Layout{.storage = eir::Type::bits(table.width(), false, false)}, nullptr);

    Value result = constantArray(eir::BitVector::filled(length * 8, eir::Logic::Zero), *string,
                                 tree_type(expression));
    const eir::Type offsetType = eir::Type::bits(32, false, false);
    const eir::Type digitType = eir::Type::bits(bitsPerDigit, false, false);
    const std::uint32_t pad = (bitsPerDigit - (bits % bitsPerDigit)) % bitsPerDigit;
    for (std::uint32_t position = 0; position < length; ++position) {
        // The digit's bits, the first of them highest; a bit before the vector's left end is a
        // '0' of the padding. A `bit` is its code, so an element's lowest bit is its value.
        const Value digit = constantArray(eir::BitVector::filled(bitsPerDigit, eir::Logic::Zero),
                                          Layout{.storage = digitType}, nullptr);
        for (std::uint32_t place = 0; place < bitsPerDigit; ++place) {
            const std::uint32_t padded = (position * bitsPerDigit) + place;
            if (padded < pad) continue;
            const std::uint32_t element = padded - pad;
            const std::int64_t from =
                static_cast<std::int64_t>(bits - 1 - element) * layout.elementBits;
            const std::uint32_t bit = newRegister(eir::Type::bits(1, false, false));
            emit(eir::Instruction::make(
                eir::Opcode::PartSelect, eir::Operand::reg(bit), eir::Operand::reg(array->reg),
                eir::Operand::reg(constant(from, offsetType, nullptr).reg)));
            emit(eir::Instruction::make(
                eir::Opcode::SplicePart, eir::Operand::reg(digit.reg), eir::Operand::reg(bit),
                eir::Operand::reg(constant(bitsPerDigit - 1 - place, offsetType, nullptr).reg)));
        }
        const Value at = resize(digit, 32);
        const std::uint32_t scaled = newRegister(offsetType);
        emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(scaled),
                                    eir::Operand::reg(at.reg),
                                    eir::Operand::reg(constant(8, offsetType, nullptr).reg)));
        const std::uint32_t character = newRegister(eir::Type::bits(8, false, false));
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(character),
                                    eir::Operand::reg(characters.reg), eir::Operand::reg(scaled)));
        const std::int64_t to = static_cast<std::int64_t>(length - 1 - position) * 8;
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(character),
                                    eir::Operand::reg(constant(to, offsetType, nullptr).reg)));
    }
    result.layout = *string;
    return result;
}

bool BodyTranslator::enumerationImage(tree_t operand, std::string& format,
                                      std::vector<eir::SysTaskArgument>& arguments, bool quoted) {
    // A table of the literals' images, each in as many bytes as the longest and right-aligned
    // behind NULs, which `%s` passes over; the value picks its entry (IEEE 1076 section 16.2.2:
    // an identifier's image is in lower case, a character literal's has its quotes).
    type_t base = type_base_recur(tree_type(operand));
    const unsigned count = type_enum_literals(base);
    std::vector<std::string> images;
    std::size_t longest = 1;
    for (unsigned index = 0; index < count; ++index) {
        tree_t literal = type_enum_literal(base, index);
        const std::string_view name = istr(tree_ident(literal));
        if (!name.starts_with('\''))
            images.push_back(simpleName(tree_ident(literal)));
        else
            images.emplace_back(quoted ? name : name.substr(1, name.size() - 2));
        longest = std::max(longest, images.back().size());
    }
    const auto entryBits = static_cast<std::uint32_t>(longest * 8);
    eir::BitVector table = eir::BitVector::filled(entryBits * count, eir::Logic::Zero);
    for (unsigned index = 0; index < count; ++index) {
        const std::string& image = images[index];
        for (std::size_t at = 0; at < image.size(); ++at) {
            const std::size_t fromRight = image.size() - 1 - at;
            eir::bitops::assignPartAt(
                table.mutableRef(),
                eir::BitVector::fromUInt64(static_cast<unsigned char>(image[at]), 8).ref(),
                (static_cast<std::uint64_t>(index) * entryBits) + (fromRight * 8));
        }
    }
    const std::optional<Value> value = expression(operand);
    if (!value) return false;
    const eir::Type offsetType = eir::Type::bits(64, false, false);
    const Value position = resize(*value, 64);
    const std::uint32_t offset = newRegister(offsetType);
    emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(offset),
                                eir::Operand::reg(position.reg),
                                eir::Operand::reg(constant(entryBits, offsetType, nullptr).reg)));
    const Layout tableLayout{.storage = eir::Type::bits(table.width(), false, false)};
    const Value all = constantArray(table, tableLayout, nullptr);
    const eir::Type entry = eir::Type::bits(entryBits, false, false);
    const std::uint32_t image = newRegister(entry);
    emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(image),
                                eir::Operand::reg(all.reg), eir::Operand::reg(offset)));
    format += "%s";
    arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(image), .type = entry});
    return true;
}

std::optional<std::string> BodyTranslator::staticText(tree_t expression) const {
    type_t type = tree_type(expression);
    if (!type_is_array(type)) return std::nullopt;
    const std::optional<Folder::Range> bounds = constantBounds(expression, type, folder());
    if (!bounds) return std::nullopt;
    if (bounds->length() == 0) return std::string();
    const std::optional<Layout> layout = arrayLayout(*bounds, type_elem(type), folder());
    if (!layout || layout->elementBits != 8) return std::nullopt;
    const std::optional<eir::BitVector> bits = constantBits(expression, *layout, folder());
    if (!bits) return std::nullopt;
    std::string text;
    for (std::uint32_t at = bits->width(); at >= 8; at -= 8) {
        eir::BitVector one(8);
        eir::bitops::partSelectAt(one.mutableRef(), bits->ref(), at - 8);
        text += static_cast<char>(one.ref().toUInt64());
    }
    return text;
}

bool BodyTranslator::measuredImage(tree_t operand, tree_t detail, bool isTime, std::string& format,
                                   std::vector<eir::SysTaskArgument>& arguments) {
    if (!messageScratch) messageScratch = scratchMark();
    const std::optional<Value> value = expression(operand);
    if (!value) return false;

    // `to_string(r, "%3.2f")`.
    std::optional<std::string> conversion;
    if (detail != nullptr && type_is_array(tree_type(detail))) {
        conversion = staticText(detail);
        if (!conversion || !formattedReal(0.0, *conversion))
            return fail(detail, "a format of a real that is not a static `%` and its conversion");
        detail = nullptr;
    }
    const eir::Type word = eir::Type::bits(64, true, false);
    const std::optional<Value> given = detail == nullptr
                                           ? std::optional(constant(isTime ? 1 : 0, word, nullptr))
                                           : expression(detail);
    if (!given) return false;
    const Value shown = resize(*given, word.bitWidth());
    eir::SysTaskCall call;
    call.kind = isTime ? eir::SysTaskKind::TimeImage : eir::SysTaskKind::RealImage;
    call.location = owner.locate(operand);
    call.arguments = {
        eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type},
        eir::SysTaskArgument{.value = eir::Operand::reg(shown.reg), .type = shown.type}};
    if (conversion) call.formatIndex = addString(std::move(*conversion));
    const Value made = systemFunction(std::move(call), eir::Type::bits(64, false, false));
    format += "%s";
    arguments.push_back(
        eir::SysTaskArgument{.value = eir::Operand::reg(made.reg), .type = eir::Type::string()});
    return true;
}

bool BodyTranslator::messageParts(tree_t message, std::string& format,
                                  std::vector<eir::SysTaskArgument>& arguments) {
    while (tree_kind(message) == T_QUALIFIED) message = tree_value(message);

    // A string of run-time length is its characters, which the kernel holding it shows; a slice
    // of one known here whose length the run gives is copied there until it has.
    if (runTimeString(message) != nullptr || isRunTimeSlice(message)) {
        const std::optional<Value> string = scratchActual(message, messageScratch);
        if (!string) return false;
        format += "%s";
        arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(string->reg),
                                                 .type = eir::Type::string()});
        return true;
    }

    // A message that is static, a design's banner of its configuration say, is its text, whatever
    // functions of generics built it.
    if (tree_kind(message) != T_STRING) {
        if (const std::optional<std::string> text = staticText(message)) {
            for (const char character : *text) {
                if (character == '%') format += '%';
                format += character;
            }
            return true;
        }
    }

    // What a function of the design makes of the images of its arguments, built in a line of its
    // own.
    if (buildsString(message)) {
        if (!messageScratch) messageScratch = scratchMark();
        const std::optional<Value> built = builtToScratch(message);
        if (!built) return false;
        format += "%s";
        arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(built->reg),
                                                 .type = eir::Type::string()});
        return true;
    }

    // `to_hstring` and its like of a slice of run-time length.
    if (const std::optional<unsigned> digit = movingDigits(message)) {
        if (!messageScratch) messageScratch = scratchMark();
        const std::optional<Value> digits =
            movingDigitsToScratch(message, tree_value(tree_param(message, 0)), *digit);
        if (!digits) return false;
        format += "%s";
        arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(digits->reg),
                                                 .type = eir::Type::string()});
        return true;
    }

    // The characters a line holds, `l.all`.
    if (isDereferencedLine(message)) {
        if (!messageScratch) messageScratch = scratchMark();
        const std::optional<Value> line = expression(tree_value(message));
        if (!line) return false;
        eir::SysTaskCall call;
        call.kind = eir::SysTaskKind::LineText;
        call.location = owner.locate(message);
        call.arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(line->reg), .type = line->type});
        const Value made = systemFunction(std::move(call), eir::Type::bits(64, false, false));
        format += "%s";
        arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(made.reg),
                                                 .type = eir::Type::string()});
        return true;
    }

    switch (tree_kind(message)) {
    case T_STRING: {
        const unsigned count = tree_chars(message);
        for (unsigned index = 0; index < count; ++index) {
            // Each character is a reference to a literal of `character`, whose position is its
            // code: a graphic one's and a control one's, `lf` say, which is named without quotes.
            tree_t literal = tree_char(message, index);
            const char character =
                tree_has_ref(literal) ? static_cast<char>(tree_pos(tree_ref(literal))) : '?';
            if (character == '%') format += '%';
            format += character;
        }
        return true;
    }

    case T_REF:
        // A single character, as in `"a" & lf`, or a constant string.
        if (tree_has_ref(message) && tree_kind(tree_ref(message)) == T_ENUM_LIT) {
            const std::string_view literal = istr(tree_ident(tree_ref(message)));
            if (literal.size() == 3) {
                if (literal[1] == '%') format += '%';
                format += literal[1];
                return true;
            }
        }
        break;

    // NVC's simplification turns a chain of `&` into one aggregate of the pieces: whole arrays to
    // concatenate, and single characters by position.
    case T_AGGREGATE: {
        const unsigned count = tree_assocs(message);
        for (unsigned index = 0; index < count; ++index) {
            tree_t piece = tree_assoc(message, index);
            if (tree_subkind(piece) != A_CONCAT && tree_subkind(piece) != A_POS) {
                return fail(piece, "a message aggregate with named or ranged elements");
            }
            if (!messageParts(tree_value(piece), format, arguments)) return false;
        }
        return true;
    }

    case T_FCALL: {
        if (!tree_has_ref(message)) break;
        const auto kind = static_cast<subprogram_kind_t>(tree_subkind(tree_ref(message)));
        if (kind == S_CONCAT && tree_params(message) == 2) {
            return messageParts(tree_value(tree_param(message, 0)), format, arguments)
                   && messageParts(tree_value(tree_param(message, 1)), format, arguments);
        }
        if (kind == S_TO_STRING && tree_params(message) == 1) {
            tree_t operand = tree_value(tree_param(message, 0));
            if (type_is_enum(tree_type(operand)))
                return enumerationImage(operand, format, arguments, false);
            if (type_is_real(tree_type(operand)))
                return measuredImage(operand, nullptr, false, format, arguments);
            if (!isSignedScalar(tree_type(operand))) break;
            const std::optional<Value> value = expression(operand);
            if (!value) return false;
            format += type_is_physical(tree_type(operand)) ? "%0d fs" : "%0d";
            arguments.push_back(
                eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
            return true;
        }
        if ((kind == S_TO_STRING_TIME || kind == S_TO_STRING_REAL_DIGITS
             || kind == S_TO_STRING_REAL_FORMAT)
            && tree_params(message) == 2) {
            return measuredImage(tree_value(tree_param(message, 0)),
                                 tree_value(tree_param(message, 1)), kind == S_TO_STRING_TIME,
                                 format, arguments);
        }
        break;
    }

    case T_ATTR_REF: {
        if (tree_subkind(message) == ATTR_PATH_NAME || tree_subkind(message) == ATTR_INSTANCE_NAME)
            return pathName(message, tree_subkind(message) == ATTR_INSTANCE_NAME, format,
                            arguments);
        if (tree_subkind(message) != ATTR_IMAGE || tree_params(message) != 1) break;
        tree_t operand = tree_value(tree_param(message, 0));
        if (type_is_enum(tree_type(operand))) return enumerationImage(operand, format, arguments);
        if (type_is_real(tree_type(operand)))
            return measuredImage(operand, nullptr, false, format, arguments);
        if (!isSignedScalar(tree_type(operand))) break;
        const std::optional<Value> value = expression(operand);
        if (!value) return false;
        // A physical value's image is in its primary unit, which for `time` is fs.
        format += type_is_physical(tree_type(operand)) ? "%0d fs" : "%0d";
        arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
        return true;
    }

    default: break;
    }

    // Any other string, a function's result say, or character is its characters' codes, which
    // `%s` shows as they are, the left one first.
    type_t type = tree_type(message);
    type_t character = type_is_array(type) ? type_elem(type) : type;
    if (type_is_enum(character)
        && type_ident(type_base_recur(character)) == ident_new("STD.STANDARD.CHARACTER")) {
        const std::optional<Value> value = expression(message);
        if (!value) return false;
        format += "%s";
        arguments.push_back(
            eir::SysTaskArgument{.value = eir::Operand::reg(value->reg), .type = value->type});
        return true;
    }
    return fail(message, "a message built other than from strings, characters and the 'image of "
                         "scalars");
}

bool BodyTranslator::pathName(tree_t attribute, bool instanceName, std::string& format,
                              std::vector<eir::SysTaskArgument>& arguments) {
    const std::string_view what = instanceName ? "'instance_name" : "'path_name";
    tree_t prefix = tree_name(attribute);
    tree_t named = tree_kind(prefix) == T_REF && tree_has_ref(prefix) ? tree_ref(prefix) : nullptr;
    if (named == nullptr) return fail(attribute, std::format("the {} of this", what));

    // Where the prefix is declared: in this process, after its label, or in a region of the
    // definition, which a label of one is itself.
    const bool inProcess = isProcess && tree_kind(source) == T_PROCESS;
    const auto declaredHere = [&] {
        for (unsigned index = 0; index < tree_decls(source); ++index) {
            if (tree_decl(source, index) == named) return true;
        }
        return false;
    };
    std::optional<std::string> where;
    bool isRegion = false;
    if (inProcess && (named == source || declaredHere())) {
        where = owner.regionOf(source);
        isRegion = named == source;
    } else {
        where = owner.regionOf(named);
        switch (tree_kind(named)) {
        case T_ENTITY:
        case T_ARCH:
        case T_BLOCK:
        case T_FOR_GENERATE:
        case T_IF_GENERATE:
        case T_CASE_GENERATE:
        case T_COND_STMT:
        case T_PROCESS: isRegion = true; break;
        default: break;
        }
    }
    if (!where) {
        // GHDL, the reference, cannot name an instance's label.
        if (tree_kind(named) == T_INSTANCE)
            return fail(attribute, std::format("the {} of an instance's label", what));
        return fail(attribute,
                    std::format("the {} of something a package or a subprogram declares", what));
    }
    std::string tail = std::move(*where);
    if (!isRegion) tail += simpleName(tree_ident(named));

    if (!messageScratch) messageScratch = scratchMark();
    eir::SysTaskCall call;
    call.kind = eir::SysTaskKind::PathName;
    call.location = owner.locate(attribute);
    call.formatIndex = addString(std::move(tail));
    const Value form = constant(instanceName ? 1 : 0, eir::Type::bits(1, false, false), nullptr);
    call.arguments.push_back(
        eir::SysTaskArgument{.value = eir::Operand::reg(form.reg), .type = form.type});
    const Value made = systemFunction(std::move(call), eir::Type::bits(64, false, false));
    format += "%s";
    arguments.push_back(
        eir::SysTaskArgument{.value = eir::Operand::reg(made.reg), .type = eir::Type::string()});
    return true;
}

bool BodyTranslator::procedureCall(tree_t statement) {
    if (!tree_has_ref(statement)) return fail(statement, "this procedure call");
    tree_t declaration = tree_ref(statement);
    if (const std::optional<bool> native = nativeProcedure(statement, declaration)) return *native;
    if (!tree_has_ident2(declaration)) return fail(statement, "this predefined procedure");
    if (const std::optional<bool> divided = nativeDivision(statement, declaration)) return *divided;
    ident_t name = tree_ident2(declaration);

    // `std.env.stop` and `std.env.finish` end the simulation; a status is not acted on yet.
    if (names(name, "STD.ENV.FINISH") || names(name, "STD.ENV.STOP")) {
        eir::SysTaskCall call;
        call.kind = eir::SysTaskKind::Finish;
        call.location = owner.locate(statement);
        emit(eir::Instruction::make(eir::Opcode::SysTask, {},
                                    eir::Operand::sysCall(addSysCall(std::move(call)))));
        return true;
    }
    if (std::string_view(istr(tree_ident(declaration))).ends_with("WRITE")) {
        const std::optional<std::vector<tree_t>> actuals = actualsOf(statement, declaration);
        if (!actuals) return false;
        if (const std::optional<bool> written = movingWrite(statement, declaration, *actuals))
            return *written;
    }
    return callSubprogram(statement, declaration).has_value();
}

bool BodyTranslator::returnStatement(tree_t statement) {
    // In an inlined subprogram, a return leaves its result where the call reads it and goes on
    // after the call; or, for a string written to a line, writes its parts into the line.
    const std::optional<std::uint32_t> lineSink =
        inlined.empty() ? std::nullopt : inlined.back().lineSink;
    if (lineSink && tree_has_value(statement)) {
        const std::uint32_t sink = *lineSink;
        const std::uint32_t exit = inlined.back().exitBlock;
        if (!appendToLine(tree_value(statement), sink)) return false;
        jump(exit);
        return true;
    }
    if (!inlined.empty()) {
        if (tree_has_value(statement)) {
            // The value may inline calls of its own, which grow `inlined` while it is translated,
            // so the frame is looked up again afterwards.
            std::optional<Layout> context;
            if (const std::optional<Value>& made = inlined.back().result) context = made->layout;
            const std::optional<Value> value =
                expression(tree_value(statement), context ? &*context : nullptr);
            if (!value) return false;
            if (tree_kind(inlined.back().body) == T_FUNC_BODY)
                checkScalar(*value, type_result(tree_type(inlined.back().body)),
                            tree_value(statement));
            Value result = *value;
            if (const std::optional<Value>& made = inlined.back().result) {
                result = *made;
            } else {
                result.reg = newRegister(value->type);
                inlined.back().result = result;
            }
            if (result.type.bitWidth() != value->type.bitWidth())
                return fail(statement, "a return of another length than the function's others");
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result.reg),
                                        eir::Operand::reg(value->reg)));
        }
        jump(inlined.back().exitBlock);
        return true;
    }
    if (isProcess) return fail(statement, "a return outside a subprogram");

    if (tree_has_value(statement)) {
        const std::optional<Value> value =
            expression(tree_value(statement), resultLayout ? &*resultLayout : nullptr);
        if (!value) return false;
        checkScalar(*value, type_result(tree_type(source)), tree_value(statement));
        if (!resultLayout) {
            resultLayout =
                value->layout.isComposite() ? value->layout : Layout{.storage = value->type};
            subprogram.resultRegister = newRegister(value->type);
            subprogram.resultType = value->type;
        }
        if (resultLayout.value_or(Layout{}).storage.bitWidth() != value->type.bitWidth())
            return fail(statement, "a return of another length than the function's others");
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(subprogram.resultRegister),
                                    eir::Operand::reg(resize(*value, value->type.bitWidth()).reg)));
    }
    closeDeclaredFiles(source);
    if (ownScratchMark) releaseScratch(*ownScratchMark);
    emit(eir::Instruction::make(eir::Opcode::Return));
    return true;
}

std::optional<std::vector<tree_t>> BodyTranslator::actualsOf(tree_t call, tree_t declaration) {
    const unsigned formals = tree_ports(declaration);
    std::vector<tree_t> actuals(formals, nullptr);
    for (unsigned index = 0; index < tree_params(call); ++index) {
        tree_t association = tree_param(call, index);
        std::optional<unsigned> formal;
        if (tree_subkind(association) == P_POS) {
            formal = tree_pos(association);
        } else {
            tree_t name = tree_name(association);
            if (tree_kind(name) != T_REF || !tree_has_ref(name)) {
                fail(association, "associating part of a parameter, or through a conversion");
                return std::nullopt;
            }
            for (unsigned candidate = 0; candidate < formals; ++candidate) {
                if (tree_port(declaration, candidate) == tree_ref(name)) formal = candidate;
            }
        }
        const unsigned position = formal.value_or(formals);
        if (position >= formals) {
            fail(association, "this parameter association");
            return std::nullopt;
        }
        // An `open` actual, which NVC also leaves for a parameter it gives no actual, takes the
        // default as a missing one does.
        if (tree_kind(tree_value(association)) != T_OPEN)
            actuals[position] = tree_value(association);
    }
    for (unsigned index = 0; index < formals; ++index) {
        if (actuals[index] != nullptr) continue;
        tree_t formal = tree_port(declaration, index);
        if (!tree_has_value(formal)) {
            fail(call, "a call that leaves out a parameter with no default");
            return std::nullopt;
        }
        actuals[index] = tree_value(formal);
    }
    return actuals;
}

std::optional<BodyTranslator::Value> BodyTranslator::callSubprogram(tree_t call,
                                                                    tree_t declaration) {
    // A foreign one's body only stands in for what NVC's runtime does, and running it would give
    // what it stands in with.
    if (isForeign(declaration)) {
        fail(call,
             std::string("a call of the foreign subprogram ") + istr(tree_ident2(declaration)));
        return std::nullopt;
    }
    tree_t calleeBody = subprogramBody(declaration);
    if (calleeBody == nullptr) {
        fail(call, std::string("a call of ") + istr(tree_ident2(declaration))
                       + ", whose body has not been analysed");
        return std::nullopt;
    }
    const std::optional<std::vector<tree_t>> actuals = actualsOf(call, declaration);
    if (!actuals) return std::nullopt;

    if (const std::optional<Native> native = nativeOf(declaration)) {
        NativeResult taken = nativeCall(call, declaration, *actuals, *native);
        if (taken.handled) return std::move(taken.value);
    }

    // A procedure may wait and assign signals, and a subprogram may take a signal and read its
    // attributes, neither of which a body of its own can do; nor can it reach the variables of
    // the process that declares it, or open a file it is given. Those are inlined.
    bool inlineIt = tree_kind(calleeBody) == T_PROC_BODY;
    for (unsigned index = 0; index < tree_ports(declaration); ++index) {
        tree_t formal = tree_port(declaration, index);
        inlineIt = inlineIt || tree_class(formal) == C_SIGNAL || type_is_file(tree_type(formal));
    }
    // An association's copy, the other kind of process, declares nothing.
    if (isProcess && tree_kind(source) == T_PROCESS) {
        for (unsigned index = 0; index < tree_decls(source); ++index)
            inlineIt = inlineIt || tree_decl(source, index) == calleeBody;
    }

    // A pure function that is one `return` of an expression is cheaper inlined than called, which
    // costs more than the expression: std_logic_1164's operators on a std_ulogic are each a table
    // looked up, and a design calls them for every element of every vector it computes. One
    // already being inlined is called instead, which a recursion through it needs.
    if (tree_kind(calleeBody) == T_FUNC_BODY && (tree_flags(calleeBody) & TREE_F_IMPURE) == 0
        && tree_decls(calleeBody) == 0 && tree_stmts(calleeBody) == 1
        && tree_kind(tree_stmt(calleeBody, 0)) == T_RETURN
        && tree_has_value(tree_stmt(calleeBody, 0))
        && std::ranges::none_of(inlined,
                                [&](const Inlined& frame) { return frame.body == calleeBody; }))
        inlineIt = true;

    // Nor can a body of its own take a null array, which has no bits to pass; inlined, it is its
    // bounds, which is all its uses can fold to.
    for (tree_t actual : *actuals) {
        if (!type_is_array(tree_type(actual))) continue;
        const std::optional<Folder::Range> bounds = folder().boundsOf(actual);
        inlineIt = inlineIt || (bounds && bounds->length() == 0);
    }
    if (inlineIt) return inlineCall(call, declaration, calleeBody, *actuals);

    // Every parameter of a function is `in`, so each actual is a value. A string whose length only
    // the run knows is passed in scratch, a slice's copy made for the call and released after it,
    // to a body made for any length.
    Shape shape;
    std::vector<Value> values;
    std::optional<Value> mark;
    for (unsigned index = 0; index < actuals->size(); ++index) {
        tree_t formal = tree_port(declaration, index);
        type_t formalType = tree_type(formal);
        if (passesInScratch((*actuals)[index], formalType)) {
            const std::optional<Value> string = scratchActual((*actuals)[index], mark);
            if (!string) return std::nullopt;
            shape.bounds.emplace_back();
            shape.elementBounds.emplace_back();
            shape.values.emplace_back();
            shape.runTimeStrings.emplace_back(string->layout.index.ascending);
            values.push_back(*string);
            continue;
        }
        shape.runTimeStrings.emplace_back();
        const std::optional<Layout> constrained = layoutFor(formalType);
        std::optional<Value> value =
            expression((*actuals)[index], constrained ? &*constrained : nullptr);
        if (!value) return std::nullopt;
        if (constrained && !constrained->isComposite())
            checkScalar(*value, formalType, (*actuals)[index]);
        if (type_is_array(formalType) && !constrained && !value->layout.isArray()) {
            fail((*actuals)[index], "an actual whose bounds are not known here");
            return std::nullopt;
        }
        // A null array that shows only once it is computed, `unsigned(v(0 downto 1))`.
        if (type_is_array(formalType) && !constrained && value->layout.isNull())
            return inlineCall(call, declaration, calleeBody, *actuals);
        shape.bounds.push_back(type_is_array(formalType) && !constrained
                                   ? std::optional(value->layout.index)
                                   : std::nullopt);
        shape.elementBounds.push_back(type_is_array(formalType) && !constrained
                                          ? elementBoundsOf(formalType, value->layout)
                                          : Folder::Ranges{});
        shape.values.push_back(type_is_array(formalType) ? std::nullopt
                                                         : folder().integer((*actuals)[index]));
        values.push_back(*value);
    }

    std::optional<Value> result = emitCallSite(call, declaration, *actuals, shape, values, {});
    if (mark) releaseScratch(*mark);
    return result;
}

std::optional<BodyTranslator::Value>
BodyTranslator::emitCallSite(tree_t call, tree_t declaration, const std::vector<tree_t>& actuals,
                             const Shape& shape, const std::vector<Value>& values,
                             std::optional<std::uint32_t> resultRegister) {
    const std::optional<Callee> found = owner.callee(declaration, shape, call);
    if (!found) return std::nullopt;
    const Callee& callee = *found;

    eir::CallSite site{.definition = callee.definition,
                       .subprogram = callee.name,
                       .arguments = {},
                       .result = eir::Operand::none(),
                       .location = owner.locate(call)};
    for (std::size_t index = 0; index < values.size(); ++index) {
        const Layout& parameter = callee.parameters.at(index);
        if (parameter.isComposite()
            && values[index].type.bitWidth() != parameter.storage.bitWidth()) {
            fail(actuals[index], "an actual of another length than its parameter");
            return std::nullopt;
        }
        site.arguments.push_back(
            eir::Operand::reg(resize(values[index], parameter.storage.bitWidth()).reg));
    }

    Value result{.reg = 0, .type = eir::Type::voidType(), .vhdlType = nullptr};
    if (const std::optional<Layout>& returned = callee.result) {
        const Layout layout = *returned;
        result = Value{.reg = resultRegister ? *resultRegister : newRegister(layout.storage),
                       .type = layout.storage,
                       .vhdlType = tree_has_type(call) ? tree_type(call) : nullptr,
                       .layout = layout};
        site.result = eir::Operand::reg(result.reg);
    }
    const auto index = static_cast<std::uint32_t>(body().calls.size());
    body().calls.push_back(std::move(site));
    emit(eir::Instruction::make(eir::Opcode::Call, {}, eir::Operand::call(index)));
    return result;
}

std::optional<BodyTranslator::Value>
BodyTranslator::inlineCall(tree_t call, tree_t declaration, tree_t calleeBody,
                           const std::vector<tree_t>& actuals) {
    // Taken before the actuals, whose own calls may be inlined.
    const std::optional<std::uint32_t> sinkOfThis = std::exchange(nextLineSink, std::nullopt);
    for (const Inlined& frame : inlined) {
        if (frame.body == calleeBody) {
            fail(call, "a recursive call of a subprogram that has to be inlined");
            return std::nullopt;
        }
    }

    // The formals are the body's own, which its statements name; the actuals are in the order of
    // the declaration's, which is the same.
    const bool pure =
        tree_kind(calleeBody) == T_FUNC_BODY && (tree_flags(calleeBody) & TREE_F_IMPURE) == 0;
    Folder bindings = folder();
    std::vector<std::pair<Value, Place>> copyBack;
    // A string whose length only the run knows is the parameter, in scratch: its own, or a slice's
    // copy, which an `out` or `inout` parameter writes back as the subprogram returns. A wait in
    // the subprogram would release the copies.
    std::optional<Value> mark;
    std::vector<std::pair<Value, tree_t>> slicesBack;
    // Bound once every actual is evaluated, since an actual may call the same subprogram, inlined
    // too, which binds the same formals while it is.
    std::vector<std::pair<tree_t, Value>> parameters;
    std::vector<std::pair<tree_t, Place>> signals;
    for (unsigned index = 0; index < tree_ports(calleeBody); ++index) {
        tree_t formal = tree_port(calleeBody, index);
        tree_t actual = actuals.at(index);
        type_t formalType = tree_type(formal);
        const bool unconstrained = type_is_array(formalType) && !layoutFor(formalType);

        if (tree_class(formal) == C_SIGNAL) {
            const std::optional<Place> signal = place(actual);
            if (!signal) return std::nullopt;
            if (signal->isVariable) {
                fail(actual, "a signal parameter whose actual is not a signal");
                return std::nullopt;
            }
            if (unconstrained) bindings.bindBounds(formal, signal->layout.index);
            signals.emplace_back(formal, *signal);
            continue;
        }

        // A file is its actual's, which opening or closing it here opens or closes.
        if (type_is_file(formalType)) {
            const std::optional<Value> file = fileDescriptor(actual);
            if (!file) return std::nullopt;
            parameters.emplace_back(formal, *file);
            continue;
        }

        const eir::ParameterMode mode = modeOf(formal);
        if (passesInScratch(actual, formalType)) {
            if (!mark && runTimeString(actual) == nullptr) ++scratchHeld;
            const std::optional<Value> string = scratchActual(actual, mark);
            if (!string) return std::nullopt;
            Value parameter = *string;
            parameter.vhdlType = formalType;
            parameters.emplace_back(formal, parameter);
            if (runTimeString(actual) == nullptr && mode != eir::ParameterMode::In)
                slicesBack.emplace_back(parameter, actual);
            continue;
        }
        if (mode == eir::ParameterMode::In) {
            const std::optional<Folder::Range> bounds = folder().boundsOf(actual);
            if (bounds && bounds->length() == 0 && type_is_array(formalType)) {
                bindings.bindBounds(formal, *bounds);
                // And reads as its placeholder, which is all a null array is.
                if (const std::optional<Layout> null =
                        nullLayout(*bounds, type_elem(formalType), folder()))
                    parameters.emplace_back(
                        formal, constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *null,
                                              formalType));
                continue;
            }
        }
        const std::optional<Layout> constrained = layoutFor(formalType);
        std::optional<Value> initial;
        std::optional<Place> target;
        if (mode == eir::ParameterMode::In) {
            initial = expression(actual, constrained ? &*constrained : nullptr);
        } else {
            target = place(actual);
            if (!target) return std::nullopt;
            initial = read(*target, tree_type(actual));
        }
        if (!initial) return std::nullopt;
        if (mode != eir::ParameterMode::Out && constrained && !constrained->isComposite())
            checkScalar(*initial, formalType, actual);
        // As for a call of a body of its own: an actual of another length is no value of the
        // parameter's subtype, and bound to it would be read past its end.
        if (constrained && constrained->isComposite()
            && initial->type.bitWidth() != constrained->storage.bitWidth()) {
            fail(actual, "an actual of another length than its parameter");
            return std::nullopt;
        }
        if (unconstrained) {
            if (!initial->layout.isArray()) {
                fail(actual, "an actual whose bounds are not known here");
                return std::nullopt;
            }
            bindings.bindBounds(formal, initial->layout.index);
            if (const Folder::Ranges elements = elementBoundsOf(formalType, initial->layout);
                !elements.empty())
                bindings.bindElementBounds(formal, elements);
        }
        // Only an `in` parameter keeps its actual's value: the subprogram may assign another.
        if (!type_is_array(formalType) && mode == eir::ParameterMode::In) {
            if (const std::optional<std::int64_t> known = folder().integer(actual))
                bindings.bind(formal, *known);
        }

        // A copy, so that what the subprogram does to its parameter stays its own; but a pure
        // function can neither assign an `in` parameter nor reach a variable of its caller's, so
        // the actual's own register serves it.
        Value parameter = *initial;
        if (constrained) parameter.layout = *constrained;
        parameter.vhdlType = formalType;
        if (!pure || mode != eir::ParameterMode::In) {
            parameter.reg = newRegister(initial->type);
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(parameter.reg),
                                        eir::Operand::reg(initial->reg)));
        }
        parameters.emplace_back(formal, parameter);
        if (target) copyBack.emplace_back(parameter, *target);
    }
    for (const auto& [formal, parameter] : parameters) locals[formal] = parameter;
    for (const auto& [formal, signal] : signals) aliases[formal] = signal;

    const auto savedScalarBounds = dynamicScalarBounds;
    folders.push_back(std::move(bindings));
    inlined.push_back(Inlined{
        .body = calleeBody, .exitBlock = newBlock("return"), .result = {}, .lineSink = sinkOfThis});
    bool translated = true;
    for (unsigned index = 0; index < tree_decls(calleeBody) && translated; ++index)
        translated = declare(tree_decl(calleeBody, index));
    translated = translated && statements(calleeBody);
    const Inlined frame = inlined.back();
    inlined.pop_back();
    folders.pop_back();
    dynamicScalarBounds = savedScalarBounds;
    if (frame.scratchMark) --scratchHeld;
    if (mark) --scratchHeld;
    if (!translated) return std::nullopt;
    jump(frame.exitBlock);
    selectBlock(frame.exitBlock);
    closeDeclaredFiles(calleeBody);
    if (frame.scratchMark) releaseScratch(*frame.scratchMark);

    // What an `out` or `inout` parameter holds at the end goes back to its actual.
    for (const auto& [parameter, target] : copyBack) {
        if (!target.isVariable) {
            fail(call, "an out parameter whose actual is a signal");
            return std::nullopt;
        }
        assignVariable(target, parameter);
    }
    for (const auto& [string, actual] : slicesBack) {
        if (!sliceFromScratch(actual, string)) return std::nullopt;
    }
    if (mark) releaseScratch(*mark);

    if (const std::optional<std::uint32_t> sink = frame.lineSink) {
        const eir::Type handle = eir::Type::bits(64, false, false);
        return Value{.reg = *sink, .type = handle, .vhdlType = nullptr};
    }
    if (tree_kind(calleeBody) == T_FUNC_BODY) {
        if (!frame.result) {
            fail(call, std::string("a call of ") + istr(tree_ident2(declaration))
                           + ", which returns nothing here");
            return std::nullopt;
        }
        Value result = frame.result.value_or(Value{});
        result.vhdlType = tree_has_type(call) ? tree_type(call) : nullptr;
        return result;
    }
    return Value{.reg = 0, .type = eir::Type::voidType(), .vhdlType = nullptr};
}

std::optional<BodyTranslator::Value> BodyTranslator::delay(tree_t delay) {
    // A delay counts femtoseconds, and the run's unit may be coarser, `--timescale ns` say; one
    // that is no whole number of the unit is rounded to the nearest, as a simulator run at a
    // coarser resolution rounds, and when the design says it, it is told.
    const std::int64_t scale = femtosecondsPerUnit();
    const std::int64_t half = scale / 2;
    const eir::Type type = eir::Type::bits(64, true, false);

    if (const std::optional<std::int64_t> folded = folder().integer(delay)) {
        if (*folded < 0) {
            fail(delay, "a negative delay");
            return std::nullopt;
        }
        const std::int64_t remainder = *folded % scale;
        const std::int64_t units = (*folded / scale) + (remainder >= half && half > 0 ? 1 : 0);
        if (remainder != 0) {
            owner.warn(delay,
                       std::format("a delay of {} fs, which the run's unit of {} fs does not "
                                   "divide, is rounded to {} fs",
                                   *folded, scale, units * scale));
        }
        return constant(units, type, tree_type(delay));
    }

    std::optional<Value> value = expression(delay);
    if (!value) return std::nullopt;
    checkWithin(*value,
                Folder::Range{.left = 0,
                              .right = std::numeric_limits<std::int64_t>::max(),
                              .ascending = true},
                delay, "negative delay %0d fs");
    if (scale == 1) return value;
    const Value divisor = constant(scale, type, nullptr);
    const std::uint32_t whole = newRegister(type);
    emit(eir::Instruction::makeSigned(eir::Opcode::Divide, eir::Operand::reg(whole),
                                      eir::Operand::reg(value->reg),
                                      eir::Operand::reg(divisor.reg)));
    // The quotient, and one more when what is left is half the unit or more.
    const std::uint32_t taken = newRegister(type);
    emit(eir::Instruction::makeSigned(eir::Opcode::Multiply, eir::Operand::reg(taken),
                                      eir::Operand::reg(whole), eir::Operand::reg(divisor.reg)));
    const Value left{.reg = newRegister(type), .type = type, .vhdlType = nullptr};
    emit(eir::Instruction::makeSigned(eir::Opcode::Subtract, eir::Operand::reg(left.reg),
                                      eir::Operand::reg(value->reg), eir::Operand::reg(taken)));
    const std::uint32_t up = compare(eir::Opcode::LessEqual, constant(half, type, nullptr), left);
    const std::uint32_t step = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Extend, eir::Operand::reg(step),
                                eir::Operand::reg(up)));
    const std::uint32_t reg = newRegister(type);
    emit(eir::Instruction::makeSigned(eir::Opcode::Add, eir::Operand::reg(reg),
                                      eir::Operand::reg(whole), eir::Operand::reg(step)));
    return Value{.reg = reg, .type = type, .vhdlType = value->vhdlType};
}

std::int64_t BodyTranslator::femtosecondsPerUnit() const {
    std::int64_t scale = 1;
    for (int exponent = -15; exponent < owner.timeUnitExponent(); ++exponent) scale *= 10;
    return scale;
}

// --- expressions ---------------------------------------------------------------

std::optional<BodyTranslator::Value> BodyTranslator::expression(tree_t expression,
                                                                const Layout* context) {
    type_t type = tree_has_type(expression) ? tree_type(expression) : nullptr;
    if (const auto stand = standingFor.find(expression); stand != standingFor.end())
        return stand->second;

    // Anything static is folded first, so that a generic, a constant or an attribute of a type
    // costs nothing at run time.
    if (type != nullptr && type_is_scalar(type)) {
        if (const std::optional<std::int64_t> folded = folder().integer(expression)) {
            const std::optional<eir::Type> storage = scalarStorage(type);
            if (storage) return constant(*folded, *storage, type);
        }
    }

    // An array takes its bounds from its own subtype when that has them, and from where it goes
    // when it does not: `(others => '0')` has no bounds of its own.
    std::optional<Layout> layout;
    if (type != nullptr && (type_is_array(type) || type_is_record(type))) {
        layout = layoutFor(type);

        // An object of an unconstrained type has the bounds bound to it, a string generic's say.
        if (!layout && type_is_array(type) && dimension_of(type) == 1) {
            if (const std::optional<Folder::Range> bounds = folder().boundsOf(expression);
                bounds && bounds->length() > 0)
                layout = arrayLayout(*bounds, type_elem(type), folder());
        }
        if (!layout && context != nullptr && context->isComposite()) layout = *context;

        // A static string has the bounds of what it folds to: `integer'image(1)` compared with
        // a literal, say.
        if (!layout && type_is_array(type) && dimension_of(type) == 1) {
            if (const std::optional<Folder::Range> bounds =
                    constantBounds(expression, type, folder());
                bounds && bounds->length() > 0)
                layout = arrayLayout(*bounds, type_elem(type), folder());
        }
        if (layout) {
            if (const std::optional<eir::BitVector> bits =
                    constantBits(expression, *layout, folder()))
                return constantArray(*bits, *layout, type);
        }
        // A string whose length only the run knows, where one of a fixed length goes.
        if (layout && layout->isArray() && !layout->isNull() && passesInScratch(expression, type))
            return fixedString(expression, *layout);
    }

    switch (tree_kind(expression)) {
    case T_REF: return reference(expression);
    case T_FCALL: return call(expression);
    case T_QUALIFIED: return this->expression(tree_value(expression), layout ? &*layout : context);

    // An actual of a port that is an expression, or `inertial` and one, which an association's
    // process assigns a delta cycle later as for any expression (IEEE 1076 section 6.5.6.3).
    case T_INERTIAL: return this->expression(tree_value(expression), context);
    case T_TYPE_CONV: return conversion(expression);
    case T_ATTR_REF: return attribute(expression);

    // A conversion function of a port association, `f(port) => s`: the function on its one
    // argument, inlined.
    case T_CONV_FUNC: {
        tree_t declaration = tree_has_ref(expression) ? tree_ref(expression) : nullptr;
        tree_t body = declaration == nullptr ? nullptr : subprogramBody(declaration);
        if (declaration == nullptr) {
            fail(expression, "this conversion function");
            return std::nullopt;
        }
        if (body == nullptr || tree_ports(declaration) != 1) {
            fail(expression,
                 std::format("the conversion function {}, {}", simpleName(tree_ident(declaration)),
                             body == nullptr ? "whose body has not been analysed"
                                             : "which takes more than one parameter"));
            return std::nullopt;
        }
        return inlineCall(expression, declaration, body, {tree_value(expression)});
    }

    case T_RECORD_REF: {
        // A field of a signal or a variable is read without reading the rest of it.
        if (designatesStorage(expression)) {
            const std::optional<Place> part = place(expression);
            if (!part) return std::nullopt;
            return read(*part, type);
        }
        const std::optional<Value> whole = this->expression(tree_value(expression));
        if (!whole) return std::nullopt;
        return field(*whole, expression, type);
    }

    case T_ARRAY_REF:
    case T_ARRAY_SLICE: {
        // A part of a signal or a variable is read without reading the rest of it.
        tree_t prefix = tree_value(expression);
        if (isDereferencedLine(prefix)) return linePart(expression, type);
        if (const Value* string = runTimeString(prefix))
            return runTimeStringPart(expression, *string, type);
        // A part of one made here, `integer'image(n)(1)`.
        if (passesInScratch(prefix, tree_type(prefix))) {
            std::optional<Value> mark;
            const std::optional<Value> string = scratchActual(prefix, mark);
            if (!string) return std::nullopt;
            const std::optional<Value> part = runTimeStringPart(expression, *string, type);
            if (mark) releaseScratch(*mark);
            return part;
        }
        if (designatesStorage(expression)) {
            const std::optional<Place> part = place(expression);
            if (!part) return std::nullopt;
            if (part->empty && !part->outside && !part->layout.isNull()) {
                fail(expression, "reading a null slice");
                return std::nullopt;
            }
            return read(*part, type);
        }
        const std::optional<Value> array = this->expression(prefix);
        if (!array) return std::nullopt;
        if (!array->layout.isArray()) {
            fail(prefix, "indexing something that is not an array");
            return std::nullopt;
        }
        return tree_kind(expression) == T_ARRAY_REF
                   ? element(*array, expression, type)
                   : slice(*array, tree_range(expression, 0), type);
    }

    case T_AGGREGATE: {
        if (layout && layout->isRecord()) return recordAggregate(expression, *layout);
        bool positional = true;
        for (unsigned index = 0; index < tree_assocs(expression); ++index) {
            const unsigned kind = tree_subkind(tree_assoc(expression, index));
            positional = positional && (kind == A_POS || kind == A_CONCAT);
        }
        if (positional) return positionalAggregate(expression, layout ? &*layout : nullptr);
        if (std::optional<Layout> null = nullAggregate(expression))
            return constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *null, type);
        if (!layout) {
            fail(expression, "an aggregate whose bounds are not known where it is used");
            return std::nullopt;
        }
        return aggregate(expression, *layout);
    }

    case T_STRING: {
        // `""` has no elements, and an index range that runs from its subtype's left bound.
        if (tree_chars(expression) == 0 && (!layout || layout->isNull())) {
            const std::optional<Folder::Range> bounds = constantBounds(expression, type, folder());
            const std::optional<Layout> null =
                bounds ? nullLayout(*bounds, type_elem(type), folder()) : std::nullopt;
            if (null)
                return constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *null, type);
        }
        if (!layout || !layout->isArray() || layout->isNull()) {
            fail(expression, "a string literal whose bounds are not known where it is used");
            return std::nullopt;
        }
        // One of another length fails only where the run reaches it, as an aggregate does.
        failAtRun(expression, std::format("a string literal of length {} is used where one of "
                                          "length {} is",
                                          tree_chars(expression), layout->index.length()));
        return zeros(*layout, type);
    }

    // `null`, the handle no line has; every other literal folds.
    case T_LITERAL:
        if (tree_subkind(expression) == L_NULL)
            return constant(0, eir::Type::bits(64, false, false), type);
        fail(expression, "this literal");
        return std::nullopt;
    default: fail(expression, "this " + kindName(tree_kind(expression))); return std::nullopt;
    }
}

std::optional<BodyTranslator::Value> BodyTranslator::reference(tree_t expression) {
    if (!tree_has_ref(expression)) {
        fail(expression, "a name that names nothing here");
        return std::nullopt;
    }
    tree_t declaration = tree_ref(expression);
    type_t type = tree_type(expression);

    if (const auto local = locals.find(declaration); local != locals.end()) {
        if (local->second.layout.runTimeString) {
            fail(expression, "a string of run-time length used whole here");
            return std::nullopt;
        }
        return local->second;
    }
    if (const auto alias = aliases.find(declaration); alias != aliases.end())
        return read(alias->second, type);

    switch (tree_kind(declaration)) {
    // A variable that is not one of the body's own is a shared one.
    case T_SIGNAL_DECL:
    case T_PORT_DECL:
    case T_VAR_DECL: {
        const std::optional<Place> whole = place(expression);
        if (!whole) return std::nullopt;
        return read(*whole, type);
    }

    // A constant that did not fold is one whose value is computed, so it is computed here.
    case T_CONST_DECL: {
        tree_t value = constantValue(declaration);
        if (value == nullptr) break;
        std::optional<Layout> layout = layoutFor(tree_type(declaration));
        if (!layout && type_is_array(type) && dimension_of(type) == 1) {
            if (const std::optional<Folder::Range> bounds = folder().boundsOf(expression)) {
                layout = arrayLayout(*bounds, type_elem(type), folder());
                if (const std::optional<Layout> null =
                        nullLayout(*bounds, type_elem(type), folder()))
                    return constantArray(eir::BitVector::filled(1, eir::Logic::Zero), *null, type);
            }
        }
        if (layout) return this->expression(value, &*layout);
        break;
    }

    case T_ALIAS: {
        if (!designatesStorage(expression)) return this->expression(tree_value(declaration));
        const std::optional<Place> aliased = place(expression);
        if (!aliased) return std::nullopt;
        return read(*aliased, type);
    }

    default: break;
    }
    // What is declared rather than its declaration: a reference to a constant.
    std::string declared = kindName(tree_kind(declaration));
    if (declared.ends_with(" declaration")) declared.resize(declared.size() - 12);
    fail(expression, "a reference to " + withArticle(declared));
    return std::nullopt;
}

std::optional<BodyTranslator::Value> BodyTranslator::conversion(tree_t expression) {
    type_t target = tree_type(expression);
    tree_t operand = tree_value(expression);

    // Between closely related arrays, which have one element type, a conversion changes nothing
    // but the type: the bounds are the target's when it has them, and the operand's otherwise.
    // `std_logic` is a subtype of `std_ulogic`, so their vectors' elements are one type.
    if (type_is_array(target)) {
        std::optional<Value> value = this->expression(operand);
        if (!value) return std::nullopt;
        if (!value->layout.isArray()
            || !type_eq(type_base_recur(type_elem(target)),
                        type_base_recur(value->layout.elementType))) {
            fail(expression, std::string("a conversion to ") + type_pp(target));
            return std::nullopt;
        }
        if (const std::optional<Layout> layout = layoutFor(target)) {
            if (layout->storage.bitWidth() != value->type.bitWidth()) {
                fail(expression, "a conversion to an array of another length");
                return std::nullopt;
            }
            value->layout = *layout;
        }
        value->vhdlType = target;
        return value;
    }

    // To a type's own base or another subtype of it, a value stays what it is: `std_logic(x)` of
    // a `std_ulogic`, or a record of its own type.
    if (type_eq(type_base_recur(target), type_base_recur(tree_type(operand)))) {
        std::optional<Value> value = this->expression(operand);
        if (!value) return std::nullopt;
        checkScalar(*value, target, expression);
        value->vhdlType = target;
        return value;
    }

    // Between a real and an integer, Convert: into the real the nearest double, and out of it the
    // integer nearest, halfway away from zero (IEEE 1076 section 9.3.6).
    const bool fromReal = type_is_real(tree_type(operand));
    const bool toReal = type_is_real(target);
    if (fromReal || toReal) {
        const std::optional<eir::Type> storage = scalarStorage(target);
        const std::optional<Value> value = this->expression(operand);
        if (!value || !storage) {
            if (value) fail(expression, std::string("a conversion to ") + type_pp(target));
            return std::nullopt;
        }
        if (fromReal && toReal) {
            Value same = *value;
            checkScalar(same, target, expression);
            same.vhdlType = target;
            return same;
        }
        if (!fromReal && !isSignedScalar(tree_type(operand))) {
            fail(expression, std::string("a conversion to ") + type_pp(target));
            return std::nullopt;
        }
        const eir::Type through = toReal ? eir::Type::real() : eir::Type::bits(64, true, false);
        const std::uint32_t converted = newRegister(through);
        eir::Instruction convert = eir::Instruction::make(
            eir::Opcode::Convert, eir::Operand::reg(converted), eir::Operand::reg(value->reg));
        convert.isSigned = value->type.isSigned();
        emit(convert);
        Value result{.reg = converted, .type = through, .vhdlType = nullptr};
        checkScalar(result, target, expression);
        result = resize(result, storage->bitWidth());
        result.vhdlType = target;
        return result;
    }

    const std::optional<eir::Type> storage = scalarStorage(target);
    if (!storage || !type_is_scalar(target) || !isSignedScalar(target)
        || !isSignedScalar(tree_type(operand))) {
        fail(expression, std::string("a conversion to ") + type_pp(target));
        return std::nullopt;
    }
    const std::optional<Value> value = this->expression(operand);
    if (!value) return std::nullopt;
    checkScalar(*value, target, expression);
    Value converted = resize(*value, storage->bitWidth());
    converted.vhdlType = target;
    return converted;
}

std::optional<BodyTranslator::Value> BodyTranslator::attribute(tree_t expression) {
    const auto kind = static_cast<attr_kind_t>(tree_subkind(expression));
    type_t resultType = tree_type(expression);
    const std::optional<eir::Type> storage = scalarStorage(resultType);

    // A path differs between the instances one translation serves, and is the kernel's to make
    // where a message or a `write` shows it.
    if (kind == ATTR_PATH_NAME || kind == ATTR_INSTANCE_NAME) {
        fail(expression, std::format("{} other than in a report, an assertion's message or a write",
                                     kind == ATTR_PATH_NAME ? "'path_name" : "'instance_name"));
        return std::nullopt;
    }

    // Where a line ends only the runtime holding it knows; where it starts folds.
    if (isDereferencedLine(tree_name(expression))
        && (kind == ATTR_LENGTH || kind == ATTR_HIGH || kind == ATTR_RIGHT))
        return lineLength(expression);

    // And where a string of run-time length starts and ends, the kernel holding it.
    if (const Value* string = runTimeString(tree_name(expression)))
        return runTimeStringAttribute(expression, *string);

    switch (kind) {
    // Of a whole signal, which the kernel keeps them of (DESIGN_GUIDE.md section 3.4).
    case ATTR_EVENT:
    case ATTR_ACTIVE:
    case ATTR_LAST_VALUE: {
        const std::optional<Place> signal = place(tree_name(expression));
        if (!signal) return std::nullopt;
        if (signal->isVariable) {
            fail(expression, "an attribute of a signal of something that is not a signal");
            return std::nullopt;
        }
        if (!signal->whole) {
            fail(expression, "'event, 'active or 'last_value of part of a signal");
            return std::nullopt;
        }
        noteRead(signal->objectIndex);
        if (kind == ATTR_EVENT || kind == ATTR_ACTIVE) {
            const std::uint32_t bit = newRegister(eir::Type::bits(1, false, false));
            emit(eir::Instruction::make(
                kind == ATTR_EVENT ? eir::Opcode::ReadEvent : eir::Opcode::ReadActive,
                eir::Operand::reg(bit), eir::Operand::object(signal->objectIndex)));
            return booleanOf(bit, resultType);
        }
        Value value{.reg = newRegister(signal->layout.storage),
                    .type = signal->layout.storage,
                    .vhdlType = resultType,
                    .layout = signal->layout};
        emit(eir::Instruction::make(eir::Opcode::ReadLastValue, eir::Operand::reg(value.reg),
                                    eir::Operand::object(signal->objectIndex)));
        return value;
    }

    // A discrete value is held as its position, so a conversion between a position and a value is
    // one between their storages; a successor or predecessor is one step along.
    case ATTR_POS:
    case ATTR_VAL:
    case ATTR_SUCC:
    case ATTR_PRED:
    case ATTR_LEFTOF:
    case ATTR_RIGHTOF: {
        if (!storage || tree_params(expression) != 1) break;
        const std::optional<Value> operand =
            this->expression(tree_value(tree_param(expression, 0)));
        if (!operand) return std::nullopt;
        if (kind == ATTR_POS) {
            Value result = resize(*operand, storage->bitWidth());
            result.vhdlType = resultType;
            return result;
        }

        // A value, a successor or a predecessor is computed wide and checked (IEEE 1076 section
        // 16.2.2): T'VAL's must lie within T, and T'SUCC's and T'PRED's within its base type.
        const eir::Type wide = eir::Type::bits(64, true, false);
        Value position = resize(*operand, 64);
        position.type = wide;
        bool increment = kind == ATTR_SUCC;
        if (kind == ATTR_LEFTOF || kind == ATTR_RIGHTOF) {
            const std::optional<bool> ascending =
                folder().scalarAscending(tree_type(tree_name(expression)));
            if (!ascending) {
                fail(expression, "a scalar position attribute whose direction is not known here");
                return std::nullopt;
            }
            increment = (kind == ATTR_RIGHTOF) == *ascending;
        }
        if (kind != ATTR_VAL) {
            const Value one = constant(1, wide, nullptr);
            const std::uint32_t reg = newRegister(wide);
            emit(eir::Instruction::make(increment ? eir::Opcode::Add : eir::Opcode::Subtract,
                                        eir::Operand::reg(reg), eir::Operand::reg(position.reg),
                                        eir::Operand::reg(one.reg)));
            position.reg = reg;
        }
        type_t within = tree_type(tree_name(expression));
        if (kind != ATTR_VAL) within = type_base_recur(within);
        if (const std::optional<Folder::Range> range = discreteRange(within))
            checkWithin(position, *range, expression,
                        std::format("'{} gives the position %0d, outside the range {} {} {} of {}",
                                    istr(tree_ident(expression)), range->left,
                                    range->ascending ? "to" : "downto", range->right,
                                    type_pp(within)));
        Value result = resize(position, storage->bitWidth());
        result.type = *storage;
        result.vhdlType = resultType;
        return result;
    }

    // Bounds that do not fold from the prefix's declaration are those its value has: a function's
    // result, or a field of a parameter.
    case ATTR_LEFT:
    case ATTR_RIGHT:
    case ATTR_LOW:
    case ATTR_HIGH:
    case ATTR_LENGTH:
    case ATTR_ASCENDING: {
        tree_t prefix = tree_name(expression);
        const std::optional<std::int64_t> dimension =
            tree_params(expression) == 0 ? std::optional<std::int64_t>(1)
                                         : folder().integer(tree_value(tree_param(expression, 0)));
        if (!storage || !dimension || !tree_has_type(prefix) || !type_is_array(tree_type(prefix)))
            break;
        Layout layout;
        if (designatesStorage(prefix)) {
            const std::optional<Place> named = place(prefix);
            if (!named) return std::nullopt;
            // Where such a slice lies only the run knows, and its layout says no more than its
            // length.
            if (named->slides && kind != ATTR_LENGTH) break;
            layout = named->layout;
        } else {
            const std::optional<Value> value = this->expression(prefix);
            if (!value) return std::nullopt;
            layout = value->layout;
        }
        const auto inner = static_cast<std::size_t>(*dimension - 1);
        if (!layout.isArray() || *dimension < 1 || inner > layout.inner.size()) break;
        const Folder::Range bounds = inner == 0 ? layout.index : layout.inner[inner - 1];
        std::int64_t result = bounds.length();
        if (kind == ATTR_LEFT) result = bounds.left;
        if (kind == ATTR_RIGHT) result = bounds.right;
        if (kind == ATTR_LOW) result = bounds.low();
        if (kind == ATTR_HIGH) result = bounds.high();
        if (kind == ATTR_ASCENDING) result = bounds.ascending ? 1 : 0;
        return constant(result, *storage, resultType);
    }

    default: break;
    }
    fail(expression, std::string("the attribute '") + istr(tree_ident(expression)));
    return std::nullopt;
}

std::optional<BodyTranslator::Value> BodyTranslator::call(tree_t expression) {
    if (!tree_has_ref(expression)) {
        fail(expression, "a call of a subprogram that cannot be found here");
        return std::nullopt;
    }
    if (isMovingReduction(expression))
        return movingReduction(expression, tree_value(tree_param(expression, 0)));
    tree_t declaration = tree_ref(expression);
    const auto kind = static_cast<subprogram_kind_t>(tree_subkind(declaration));

    // The standard's integer-vector reductions can themselves be resolution functions. NVC's
    // standard package wraps the predefined operation in a body whose inner call has no body.
    if (tree_has_ident2(declaration) && tree_params(expression) == 1
        && type_is_integer(tree_type(expression))
        && type_is_array(tree_type(tree_value(tree_param(expression, 0))))
        && (names(tree_ident2(declaration), "STD.STANDARD.MAXIMUM")
            || names(tree_ident2(declaration), "STD.STANDARD.MINIMUM"))) {
        const bool minimum = names(tree_ident2(declaration), "STD.STANDARD.MINIMUM");
        const std::optional<Value> array = this->expression(tree_value(tree_param(expression, 0)));
        const std::optional<eir::Type> storage = scalarStorage(tree_type(expression));
        if (!array) return std::nullopt;
        if (!storage || !array->layout.isArray()) {
            fail(expression, "an integer-vector reduction without known bounds");
            return std::nullopt;
        }
        const std::optional<Layout> element = elementLayout(array->layout, folder());
        const std::optional<Folder::Range> bounds =
            folder().rangeOf(type_base_recur(array->layout.elementType));
        if (!element || !bounds || element->isComposite()) {
            fail(expression, "an integer-vector reduction of these elements");
            return std::nullopt;
        }
        Value result =
            constant(minimum ? bounds->high() : bounds->low(), *storage, tree_type(expression));
        for (std::int64_t position = 0; position < array->layout.index.length(); ++position) {
            const std::int64_t index = array->layout.index.ascending
                                           ? array->layout.index.left + position
                                           : array->layout.index.left - position;
            const Value offset = constant(array->layout.bitOffset(index),
                                          eir::Type::bits(32, false, false), nullptr);
            Value item{.reg = newRegister(element->storage),
                       .type = element->storage,
                       .vhdlType = array->layout.elementType};
            emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(item.reg),
                                        eir::Operand::reg(array->reg),
                                        eir::Operand::reg(offset.reg)));
            item = resize(item, storage->bitWidth());
            const std::uint32_t better = minimum ? compare(eir::Opcode::LessThan, item, result)
                                                 : compare(eir::Opcode::LessThan, result, item);
            const std::uint32_t selected = newRegister(*storage);
            emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(selected),
                                        eir::Operand::reg(better), eir::Operand::reg(item.reg),
                                        eir::Operand::reg(result.reg)));
            result.reg = selected;
        }
        return result;
    }
    if (kind == S_ENDFILE) return endOfFile(expression);
    if (!hasVhdlBody(kind)) return predefined(expression, kind);

    // `now` counts femtoseconds, which EIR's time counts in its own unit.
    if (names(tree_ident2(declaration), "STD.STANDARD.NOW")) {
        const eir::Type type = eir::Type::bits(64, true, false);
        const std::uint32_t reg = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::ReadTime, eir::Operand::reg(reg)));
        Value time{.reg = reg, .type = type, .vhdlType = tree_type(expression)};
        const std::int64_t scale = femtosecondsPerUnit();
        if (scale == 1) return time;
        const Value factor = constant(scale, type, nullptr);
        const std::uint32_t scaled = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(scaled),
                                    eir::Operand::reg(time.reg), eir::Operand::reg(factor.reg)));
        time.reg = scaled;
        return time;
    }

    return callSubprogram(expression, declaration);
}

BodyTranslator::Value BodyTranslator::booleanOf(std::uint32_t bit, type_t booleanType) {
    const eir::Type type = eir::Type::bits(8, false, false);
    const std::uint32_t reg = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Extend, eir::Operand::reg(reg),
                                eir::Operand::reg(bit)));
    return Value{.reg = reg, .type = type, .vhdlType = booleanType};
}

std::uint32_t BodyTranslator::compare(eir::Opcode opcode, const Value& left, const Value& right) {
    const std::uint32_t reg = newRegister(eir::Type::bits(1, false, false));
    const bool isSigned = left.type.isSigned() && right.type.isSigned();
    emit(isSigned
             ? eir::Instruction::makeSigned(opcode, eir::Operand::reg(reg),
                                            eir::Operand::reg(left.reg),
                                            eir::Operand::reg(right.reg))
             : eir::Instruction::make(opcode, eir::Operand::reg(reg), eir::Operand::reg(left.reg),
                                      eir::Operand::reg(right.reg)));
    return reg;
}

BodyTranslator::Value BodyTranslator::modulo(const Value& dividend, const Value& divisor) {
    // `rem`, then the divisor added where the remainder is not zero and its sign differs from the
    // divisor's.
    const eir::Type type = dividend.type;
    const std::uint32_t remainder = newRegister(type);
    emit(eir::Instruction::makeSigned(eir::Opcode::Modulo, eir::Operand::reg(remainder),
                                      eir::Operand::reg(dividend.reg),
                                      eir::Operand::reg(divisor.reg)));
    const Value zero = constant(0, type, nullptr);
    const Value remainderValue{.reg = remainder, .type = type, .vhdlType = dividend.vhdlType};
    const std::uint32_t nonZero = compare(eir::Opcode::NotEqual, remainderValue, zero);
    const std::uint32_t remainderNegative = compare(eir::Opcode::LessThan, remainderValue, zero);
    const std::uint32_t divisorNegative = compare(eir::Opcode::LessThan, divisor, zero);
    const eir::Type bit = eir::Type::bits(1, false, false);
    const std::uint32_t signsDiffer = newRegister(bit);
    emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(signsDiffer),
                                eir::Operand::reg(remainderNegative),
                                eir::Operand::reg(divisorNegative)));
    const std::uint32_t adjust = newRegister(bit);
    emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(adjust),
                                eir::Operand::reg(nonZero), eir::Operand::reg(signsDiffer)));
    const std::uint32_t adjusted = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Add, eir::Operand::reg(adjusted),
                                eir::Operand::reg(remainder), eir::Operand::reg(divisor.reg)));
    const std::uint32_t result = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(result),
                                eir::Operand::reg(adjust), eir::Operand::reg(adjusted),
                                eir::Operand::reg(remainder)));
    return Value{.reg = result, .type = type, .vhdlType = dividend.vhdlType};
}

std::optional<BodyTranslator::Value> BodyTranslator::shortCircuit(tree_t expression,
                                                                  subprogram_kind_t kind) {
    const std::optional<Value> left = this->expression(tree_value(tree_param(expression, 0)));
    if (!left) return std::nullopt;

    // `and` is decided by a false left operand and `or` by a true one; `nand` and `nor` are the
    // same tests with the result inverted.
    const bool decidedByTrue = kind == S_SCALAR_OR || kind == S_SCALAR_NOR;
    const bool inverted = kind == S_SCALAR_NAND || kind == S_SCALAR_NOR;

    Value result{
        .reg = newRegister(left->type), .type = left->type, .vhdlType = tree_type(expression)};
    const std::uint32_t decided = newBlock("decided");
    const std::uint32_t evaluate = newBlock("evaluate-right");
    const std::uint32_t join = newBlock("short-circuit-join");
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(left->reg),
                                eir::Operand::block(decidedByTrue ? decided : evaluate),
                                eir::Operand::block(decidedByTrue ? evaluate : decided)));

    const auto store = [this, &result, inverted](const Value& value) {
        if (!inverted) {
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(result.reg),
                                        eir::Operand::reg(value.reg)));
            return;
        }
        const Value one = constant(1, value.type, nullptr);
        emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(value.reg), eir::Operand::reg(one.reg)));
    };

    selectBlock(decided);
    store(*left);
    jump(join);

    selectBlock(evaluate);
    const std::optional<Value> right = this->expression(tree_value(tree_param(expression, 1)));
    if (!right) return std::nullopt;
    store(*right);
    jump(join);

    selectBlock(join);
    return result;
}

std::optional<BodyTranslator::Value> BodyTranslator::predefined(tree_t expression,
                                                                subprogram_kind_t kind) {
    type_t resultType = tree_type(expression);
    switch (kind) {
    case S_SCALAR_AND:
    case S_SCALAR_OR:
    case S_SCALAR_NAND:
    case S_SCALAR_NOR: return shortCircuit(expression, kind);
    case S_CONCAT: return concatenation(expression);
    case S_RISING_EDGE:
    case S_FALLING_EDGE: {
        if (tree_params(expression) != 1) break;
        tree_t actual = tree_value(tree_param(expression, 0));
        const std::optional<Place> signal = place(actual);
        if (!signal) return std::nullopt;
        if (signal->isVariable) {
            fail(actual, "an edge function of something that is not a signal");
            return std::nullopt;
        }
        const Value value = read(*signal, tree_type(actual));
        const Value level = constant(kind == S_RISING_EDGE ? 1 : 0, value.type, nullptr);
        const std::uint32_t atLevel = compare(eir::Opcode::Equal, value, level);
        std::uint32_t event = newRegister(eir::Type::bits(1, false, false));
        emit(eir::Instruction::make(eir::Opcode::ReadEvent, eir::Operand::reg(event),
                                    eir::Operand::object(signal->objectIndex)));
        if (!signal->whole) {
            // A change elsewhere in the composite is not an event on this scalar element.
            const eir::Type wholeType = owner.definition().objects.at(signal->objectIndex).type;
            const std::uint32_t last = newRegister(wholeType);
            emit(eir::Instruction::make(eir::Opcode::ReadLastValue, eir::Operand::reg(last),
                                        eir::Operand::object(signal->objectIndex)));
            const Value previous{
                .reg = newRegister(value.type), .type = value.type, .vhdlType = value.vhdlType};
            emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(previous.reg),
                                        eir::Operand::reg(last),
                                        eir::Operand::reg(offsetRegister(*signal))));
            const std::uint32_t changed = compare(eir::Opcode::NotEqual, value, previous);
            const std::uint32_t elementEvent = newRegister(eir::Type::bits(1, false, false));
            emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(elementEvent),
                                        eir::Operand::reg(event), eir::Operand::reg(changed)));
            event = elementEvent;
        }
        const std::uint32_t edge = newRegister(eir::Type::bits(1, false, false));
        emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(edge),
                                    eir::Operand::reg(event), eir::Operand::reg(atLevel)));
        return booleanOf(edge, resultType);
    }
    case S_ARRAY_EQ:
    case S_ARRAY_NEQ:
    case S_ARRAY_LT:
    case S_ARRAY_LE:
    case S_ARRAY_GT:
    case S_ARRAY_GE:
    case S_ARRAY_AND:
    case S_ARRAY_OR:
    case S_ARRAY_XOR:
    case S_ARRAY_NAND:
    case S_ARRAY_NOR:
    case S_ARRAY_XNOR:
    case S_ARRAY_NOT: return arrayOperator(expression, kind);

    // `to_string` of a vector of characters' enumeration, `bit_vector` or `std_logic_vector`.
    case S_TO_STRING:
        if (tree_params(expression) == 1
            && type_is_array(tree_type(tree_value(tree_param(expression, 0))))) {
            return characterString(tree_value(tree_param(expression, 0)), resultType);
        }
        break;

    // `to_hstring` and `to_ostring` of a `bit_vector`, which std.standard predefines; those of a
    // `std_ulogic_vector` are std_logic_1164's own functions.
    case S_TO_HSTRING_BITVEC:
        if (tree_params(expression) == 1) return digitString(expression, 4);
        break;
    case S_TO_OSTRING_BITVEC:
        if (tree_params(expression) == 1) return digitString(expression, 3);
        break;

    // Records are equal when every field is, and a field's bits are its value.
    case S_RECORD_EQ:
    case S_RECORD_NEQ: {
        const std::optional<Value> left = this->expression(tree_value(tree_param(expression, 0)));
        const std::optional<Value> right = this->expression(tree_value(tree_param(expression, 1)));
        if (!left || !right) return std::nullopt;
        return booleanOf(compare(kind == S_RECORD_EQ ? eir::Opcode::Equal : eir::Opcode::NotEqual,
                                 *left, *right),
                         resultType);
    }
    default: break;
    }

    std::vector<Value> operands;
    const unsigned count = tree_params(expression);
    for (unsigned index = 0; index < count; ++index) {
        const std::optional<Value> operand =
            this->expression(tree_value(tree_param(expression, index)));
        if (!operand) return std::nullopt;
        operands.push_back(*operand);
    }
    const auto unary = operands.size() == 1;
    const auto binary = operands.size() == 2;

    // VHDL division and remainder by zero are errors; the shared EIR operations instead
    // implement SystemVerilog's value for a zero divisor. Check before computing either result.
    if (binary
        && (kind == S_DIV || kind == S_DIV_PI || kind == S_DIV_PP || kind == S_DIV_PR
            || kind == S_REM || kind == S_MOD)) {
        const Value& divisor = operands[1];
        const Value zero = constant(0, divisor.type, nullptr);
        const std::uint32_t nonzero = compare(eir::Opcode::NotEqual, divisor, zero);
        const std::uint32_t valid = newBlock("nonzero-divisor");
        const std::uint32_t invalid = newBlock("zero-divisor");
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(nonzero),
                                    eir::Operand::block(valid), eir::Operand::block(invalid)));
        selectBlock(invalid);
        failAtRun(expression, "division by zero");
        jump(valid);
        selectBlock(valid);
    }

    const std::optional<eir::Type> resultStorage = scalarStorage(resultType);
    const auto arithmetic = [&](eir::Opcode opcode) -> std::optional<Value> {
        if (!binary || !resultStorage) return std::nullopt;
        const std::uint32_t width = resultStorage->bitWidth();
        const Value left = resize(operands[0], width);
        const Value right = resize(operands[1], width);
        const std::uint32_t reg = newRegister(*resultStorage);
        emit(resultStorage->isSigned()
                 ? eir::Instruction::makeSigned(opcode, eir::Operand::reg(reg),
                                                eir::Operand::reg(left.reg),
                                                eir::Operand::reg(right.reg))
                 : eir::Instruction::make(opcode, eir::Operand::reg(reg),
                                          eir::Operand::reg(left.reg),
                                          eir::Operand::reg(right.reg)));
        return Value{.reg = reg, .type = *resultStorage, .vhdlType = resultType};
    };

    // Comparisons of two values of one type, in that type's storage.
    const auto comparison = [&](eir::Opcode opcode, bool swapped) -> std::optional<Value> {
        if (!binary) return std::nullopt;
        const std::uint32_t width =
            std::max(operands[0].type.bitWidth(), operands[1].type.bitWidth());
        const Value left = resize(operands[swapped ? 1 : 0], width);
        const Value right = resize(operands[swapped ? 0 : 1], width);
        return booleanOf(compare(opcode, left, right), resultType);
    };

    std::optional<Value> result;
    switch (kind) {
    case S_ADD: result = arithmetic(eir::Opcode::Add); break;
    case S_SUB: result = arithmetic(eir::Opcode::Subtract); break;
    case S_MUL:
    case S_MUL_PI:
    case S_MUL_IP: result = arithmetic(eir::Opcode::Multiply); break;
    case S_DIV:
    case S_DIV_PI: result = arithmetic(eir::Opcode::Divide); break;
    case S_REM: result = arithmetic(eir::Opcode::Modulo); break;

    // A physical value scaled by a real is computed in reals, and is the physical value nearest
    // (IEEE 1076 section 9.2.7).
    case S_MUL_PR:
    case S_MUL_RP:
    case S_DIV_PR:
        if (binary && resultStorage) {
            const auto converted = [this](const Value& value, eir::Type into) {
                const std::uint32_t reg = newRegister(into);
                eir::Instruction convert = eir::Instruction::make(
                    eir::Opcode::Convert, eir::Operand::reg(reg), eir::Operand::reg(value.reg));
                convert.isSigned = value.type.isSigned();
                emit(convert);
                return Value{.reg = reg, .type = into, .vhdlType = nullptr};
            };
            const auto asReal = [&converted](const Value& value) {
                return value.type.isReal() ? value : converted(value, eir::Type::real());
            };
            const Value left = asReal(operands[0]);
            const Value right = asReal(operands[1]);
            const std::uint32_t scaled = newRegister(eir::Type::real());
            emit(eir::Instruction::make(kind == S_DIV_PR ? eir::Opcode::Divide
                                                         : eir::Opcode::Multiply,
                                        eir::Operand::reg(scaled), eir::Operand::reg(left.reg),
                                        eir::Operand::reg(right.reg)));
            result = converted(Value{.reg = scaled, .type = eir::Type::real(), .vhdlType = nullptr},
                               *resultStorage);
            result->vhdlType = resultType;
        }
        break;

    // An integer or a real to an integer power, which an integer may not be when it is negative
    // (IEEE 1076 section 9.2.8).
    case S_EXP:
        if (binary && resultStorage) {
            const Value raised{
                .reg = newRegister(*resultStorage), .type = *resultStorage, .vhdlType = resultType};
            if (resultStorage->isReal()) {
                const Value exponent{.reg = newRegister(*resultStorage),
                                     .type = *resultStorage,
                                     .vhdlType = nullptr};
                eir::Instruction convert =
                    eir::Instruction::make(eir::Opcode::Convert, eir::Operand::reg(exponent.reg),
                                           eir::Operand::reg(operands[1].reg));
                convert.isSigned = operands[1].type.isSigned();
                emit(convert);
                emit(eir::Instruction::make(eir::Opcode::RealPower, eir::Operand::reg(raised.reg),
                                            eir::Operand::reg(operands[0].reg),
                                            eir::Operand::reg(exponent.reg)));
            } else {
                checkWithin(operands[1],
                            Folder::Range{.left = 0,
                                          .right = std::numeric_limits<std::int32_t>::max(),
                                          .ascending = true},
                            tree_value(tree_param(expression, 1)),
                            "an integer to the negative power %0d");
                eir::Instruction power = eir::Instruction::make(
                    eir::Opcode::Power, eir::Operand::reg(raised.reg),
                    eir::Operand::reg(resize(operands[0], resultStorage->bitWidth()).reg),
                    eir::Operand::reg(operands[1].reg), eir::Operand::immediate(1U));
                power.isSigned = true;
                emit(power);
            }
            result = raised;
        }
        break;

    // A time divided by a time is an integer, computed in the times' 64 bits.
    case S_DIV_PP:
        if (binary && resultStorage) {
            const std::uint32_t quotient = newRegister(operands[0].type);
            emit(eir::Instruction::makeSigned(eir::Opcode::Divide, eir::Operand::reg(quotient),
                                              eir::Operand::reg(operands[0].reg),
                                              eir::Operand::reg(operands[1].reg)));
            result = resize(Value{.reg = quotient, .type = operands[0].type, .vhdlType = nullptr},
                            resultStorage->bitWidth());
            result->vhdlType = resultType;
        }
        break;

    case S_MOD:
        if (binary && resultStorage)
            result = modulo(resize(operands[0], resultStorage->bitWidth()),
                            resize(operands[1], resultStorage->bitWidth()));
        break;

    case S_IDENTITY:
        if (unary) result = operands[0];
        break;

    case S_NEGATE:
        if (unary) {
            const std::uint32_t reg = newRegister(operands[0].type);
            emit(eir::Instruction::make(eir::Opcode::Negate, eir::Operand::reg(reg),
                                        eir::Operand::reg(operands[0].reg)));
            result = Value{.reg = reg, .type = operands[0].type, .vhdlType = resultType};
        }
        break;

    case S_ABS:
        if (unary) {
            const Value& value = operands[0];
            const std::uint32_t negated = newRegister(value.type);
            emit(eir::Instruction::make(eir::Opcode::Negate, eir::Operand::reg(negated),
                                        eir::Operand::reg(value.reg)));
            const std::uint32_t negative =
                compare(eir::Opcode::LessThan, value, constant(0, value.type, nullptr));
            const std::uint32_t reg = newRegister(value.type);
            emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(reg),
                                        eir::Operand::reg(negative), eir::Operand::reg(negated),
                                        eir::Operand::reg(value.reg)));
            result = Value{.reg = reg, .type = value.type, .vhdlType = resultType};
        }
        break;

    case S_SCALAR_EQ: result = comparison(eir::Opcode::Equal, false); break;
    case S_SCALAR_NEQ: result = comparison(eir::Opcode::NotEqual, false); break;
    case S_SCALAR_LT: result = comparison(eir::Opcode::LessThan, false); break;
    case S_SCALAR_LE: result = comparison(eir::Opcode::LessEqual, false); break;
    case S_SCALAR_GT: result = comparison(eir::Opcode::LessThan, true); break;
    case S_SCALAR_GE: result = comparison(eir::Opcode::LessEqual, true); break;

    // On `bit` and `boolean`, whose codes are 0 and 1: the bitwise operation is the logical one,
    // and negation flips the low bit rather than every bit of the byte.
    case S_SCALAR_XOR:
    case S_SCALAR_XNOR:
        if (binary) {
            const std::uint32_t reg = newRegister(operands[0].type);
            emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(reg),
                                        eir::Operand::reg(operands[0].reg),
                                        eir::Operand::reg(operands[1].reg)));
            result = Value{.reg = reg, .type = operands[0].type, .vhdlType = resultType};
            if (kind == S_SCALAR_XNOR) {
                const Value one = constant(1, operands[0].type, nullptr);
                const std::uint32_t inverted = newRegister(operands[0].type);
                emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(inverted),
                                            eir::Operand::reg(reg), eir::Operand::reg(one.reg)));
                result->reg = inverted;
            }
        }
        break;

    case S_SCALAR_NOT:
        if (unary) {
            const Value one = constant(1, operands[0].type, nullptr);
            const std::uint32_t reg = newRegister(operands[0].type);
            emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(reg),
                                        eir::Operand::reg(operands[0].reg),
                                        eir::Operand::reg(one.reg)));
            result = Value{.reg = reg, .type = operands[0].type, .vhdlType = resultType};
        }
        break;

    case S_MINIMUM:
    case S_MAXIMUM:
        // Of arrays, only those that compare as their bits do: of one length, and of enumeration
        // values, as for the ordering operators.
        if (binary && operands[0].layout.isArray()
            && (operands[0].type.bitWidth() != operands[1].type.bitWidth()
                || !type_is_enum(operands[0].layout.elementType)))
            break;
        if (binary) {
            const std::uint32_t width =
                std::max(operands[0].type.bitWidth(), operands[1].type.bitWidth());
            const Value left = resize(operands[0], width);
            const Value right = resize(operands[1], width);
            const std::uint32_t less = compare(eir::Opcode::LessThan, left, right);
            const std::uint32_t reg = newRegister(left.type);
            const bool minimum = kind == S_MINIMUM;
            emit(eir::Instruction::make(eir::Opcode::Conditional, eir::Operand::reg(reg),
                                        eir::Operand::reg(less),
                                        eir::Operand::reg(minimum ? left.reg : right.reg),
                                        eir::Operand::reg(minimum ? right.reg : left.reg)));
            result = Value{.reg = reg,
                           .type = left.type,
                           .vhdlType = resultType,
                           .layout = operands[0].layout};
        }
        break;

    default: break;
    }

    if (!result) {
        // Named by what it is applied to, which tells one overload from another, rather than by
        // what it returns, which for every `to_string` is a string.
        std::string appliedTo;
        for (unsigned index = 0; index < tree_params(expression); ++index) {
            if (!appliedTo.empty()) appliedTo += ", ";
            appliedTo += type_pp(tree_type(tree_value(tree_param(expression, index))));
        }
        fail(expression, std::string("the predefined ") + istr(tree_ident(expression))
                             + (appliedTo.empty() ? " returning " + std::string(type_pp(resultType))
                                                  : " of " + appliedTo));
    }
    return result;
}

// --- names and arrays -----------------------------------------------------------

bool BodyTranslator::designatesStorage(tree_t name) const {
    while (tree_kind(name) == T_ARRAY_REF || tree_kind(name) == T_ARRAY_SLICE
           || tree_kind(name) == T_RECORD_REF)
        name = tree_value(name);
    if (tree_kind(name) != T_REF || !tree_has_ref(name)) return false;
    tree_t declaration = tree_ref(name);
    if (tree_kind(declaration) == T_ALIAS && !aliases.contains(declaration))
        return tree_has_value(declaration) && designatesStorage(tree_value(declaration));
    return objectOf(declaration).has_value() || locals.contains(declaration)
           || aliases.contains(declaration);
}

std::optional<BodyTranslator::Place> BodyTranslator::aliasPlace(tree_t declaration) {
    std::optional<Place> aliased = place(tree_value(declaration));
    if (!aliased) return std::nullopt;
    if (tree_has_type(declaration) && type_is_array(tree_type(declaration))) {
        if (const std::optional<Layout> layout = layoutFor(tree_type(declaration))) {
            if (layout->storage.bitWidth() != aliased->layout.storage.bitWidth()) {
                fail(declaration, "an alias of another length than what it names");
                return std::nullopt;
            }
            aliased->layout = *layout;
        }
    }
    return aliased;
}

std::optional<BodyTranslator::Place> BodyTranslator::place(tree_t name) {
    switch (tree_kind(name)) {
    case T_REF: {
        if (!tree_has_ref(name)) break;
        tree_t declaration = tree_ref(name);
        if (const auto alias = aliases.find(declaration); alias != aliases.end())
            return alias->second;
        // One declared outside the body, by an architecture, names a static part of a signal,
        // which is the same part wherever it is used.
        if (tree_kind(declaration) == T_ALIAS) return aliasPlace(declaration);
        if (const auto local = locals.find(declaration); local != locals.end()) {
            const Value& variable = local->second;
            if (variable.layout.runTimeString) {
                fail(name, "a string of run-time length used whole here");
                return std::nullopt;
            }
            return Place{.isVariable = true,
                         .variable = variable,
                         .layout = variable.layout.isComposite() ? variable.layout
                                                                 : Layout{.storage = variable.type},
                         .empty = variable.layout.isNull()};
        }
        const std::optional<std::uint32_t> object = objectOf(declaration);
        if (!object) break;
        const bool shared = tree_kind(declaration) == T_VAR_DECL;
        if (const std::optional<Layout> layout = declaredLayout(declaration, folder()))
            return Place{.isVariable = shared,
                         .isShared = shared,
                         .objectIndex = *object,
                         .layout = *layout};
        // A signal of a null range designates nothing, as a null slice does.
        const std::optional<Layout> null = declaredNullLayout(declaration, folder());
        if (!null) break;
        return Place{.isVariable = shared,
                     .isShared = shared,
                     .objectIndex = *object,
                     .layout = *null,
                     .whole = false,
                     .empty = true};
    }

    case T_RECORD_REF: {
        std::optional<Place> outer = place(tree_value(name));
        if (!outer) return std::nullopt;
        if (!outer->layout.isRecord() || !tree_has_ref(name)) break;
        const unsigned position = tree_pos(tree_ref(name));
        if (position >= outer->layout.fields.size()) break;

        // A field is at an offset fixed by the record's type, added to wherever the record is.
        Place result = *outer;
        result.layout = outer->layout.fields[position];
        result.whole = false;
        const Offset offset =
            sum(Offset{.staticOffset = outer->offset ? 0 : outer->staticOffset,
                       .dynamic = outer->offset},
                Offset{.staticOffset = outer->layout.fieldOffsets[position], .dynamic = {}});
        result.staticOffset = offset.staticOffset;
        result.offset = offset.dynamic;
        return result;
    }

    case T_ARRAY_REF:
    case T_ARRAY_SLICE: {
        std::optional<Place> outer = place(tree_value(name));
        if (!outer) return std::nullopt;
        if (!outer->layout.isArray()) break;
        if (outer->slides) {
            fail(name, "selecting within a slice whose bounds are not static");
            return std::nullopt;
        }

        Layout inner;
        Offset within;
        if (tree_kind(name) == T_ARRAY_REF) {
            std::optional<std::pair<Offset, Layout>> element = indexed(outer->layout, name);
            if (!element) return std::nullopt;
            within = element->first;
            inner = element->second;
        } else {
            const std::optional<Folder::Range> bounds = folder().range(tree_range(name, 0));
            if (bounds && bounds->length() == 0) {
                Place nothing = *outer;
                nothing.whole = false;
                nothing.empty = true;
                if (const std::optional<Layout> null =
                        nullLayout(*bounds, outer->layout.elementType, folder()))
                    nothing.layout = *null;
                return nothing;
            }
            if (!bounds) {
                const std::optional<std::pair<Layout, Offset>> sliding =
                    slidingSlice(outer->layout, tree_range(name, 0));
                if (!sliding) return std::nullopt;
                inner = sliding->first;
                within = sliding->second;
            } else {
                const std::optional<std::pair<Layout, Offset>> part =
                    sliceOf(outer->layout, tree_range(name, 0));
                if (!part) return std::nullopt;
                inner = part->first;
                within = part->second;
            }
        }

        Place result = *outer;
        result.layout = inner;
        result.whole = false;
        if (within.outside) {
            result.outside = true;
            result.empty = true;
            return result;
        }
        result.slides = tree_kind(name) == T_ARRAY_SLICE && within.dynamic.has_value();
        result.staticOffset = outer->staticOffset + within.staticOffset;
        if (!outer->offset && within.dynamic && !outer->whole) {
            // A part chosen at run time lies within the static part it is chosen from.
            result.withinLow = outer->staticOffset;
            result.withinWidth = outer->layout.storage.bitWidth();
        }
        if (outer->offset || within.dynamic) {
            // Where either offset is known only at run time, the sum is too.
            const Offset outerOffset{.staticOffset = outer->staticOffset, .dynamic = outer->offset};
            result.offset = sum(outerOffset, within).dynamic;
        }
        return result;
    }

    default: break;
    }
    fail(name, "this " + kindName(tree_kind(name)));
    return std::nullopt;
}

BodyTranslator::Value BodyTranslator::read(const Place& place, type_t vhdlType) {
    // A null array, which has only its bounds, reads as its placeholder.
    if (place.outside || (place.empty && place.layout.isNull()))
        return zeros(place.layout, vhdlType);

    const eir::Type type = place.layout.storage;
    Value value{.reg = 0, .type = type, .vhdlType = vhdlType};
    value.layout = place.layout;

    if (place.isVariable && !place.isShared) {
        if (place.whole) {
            value.reg = place.variable.reg;
            return value;
        }
        value.reg = newRegister(type);
        emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(value.reg),
                                    eir::Operand::reg(place.variable.reg),
                                    eir::Operand::reg(offsetRegister(place))));
        return value;
    }

    noteRead(place.objectIndex);
    value.reg = newRegister(type);
    if (place.whole) {
        emit(eir::Instruction::make(eir::Opcode::ReadObject, eir::Operand::reg(value.reg),
                                    eir::Operand::object(place.objectIndex)));
    } else {
        emit(eir::Instruction::make(eir::Opcode::ReadObjectPart, eir::Operand::reg(value.reg),
                                    eir::Operand::object(place.objectIndex),
                                    eir::Operand::reg(offsetRegister(place))));
    }
    return value;
}

std::uint32_t BodyTranslator::offsetRegister(const Place& place) {
    if (place.offset) return place.offset->reg;
    return constant(place.staticOffset, eir::Type::bits(32, false, false), nullptr).reg;
}

void BodyTranslator::checkWithin(const Value& position, const Folder::Range& bounds, tree_t where,
                                 std::string message) {
    const Value low = constant(bounds.low(), position.type, nullptr);
    const Value high = constant(bounds.high(), position.type, nullptr);
    const std::uint32_t aboveLow = compare(eir::Opcode::LessEqual, low, position);
    const std::uint32_t belowHigh = compare(eir::Opcode::LessEqual, position, high);
    const std::uint32_t inside = newRegister(eir::Type::bits(1, false, false));
    emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(inside),
                                eir::Operand::reg(aboveLow), eir::Operand::reg(belowHigh)));
    const std::uint32_t outside = newBlock("out-of-range");
    const std::uint32_t within = newBlock("in-range");
    emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(inside),
                                eir::Operand::block(within), eir::Operand::block(outside)));
    selectBlock(outside);
    failAtRun(where, std::move(message), &position);
    jump(within);
    selectBlock(within);
}

bool BodyTranslator::captureScalarBounds(type_t type, tree_t where) {
    if (!type_is_scalar(type) || type_kind(type) != T_SUBTYPE || !type_has_constraint(type)
        || folder().rangeOf(type) || dynamicScalarBounds.contains(type))
        return true;

    tree_t range = range_of(type, 0);
    if (range == nullptr || tree_kind(range) != T_RANGE
        || (tree_subkind(range) != RANGE_TO && tree_subkind(range) != RANGE_DOWNTO))
        return fail(where, "a scalar subtype with these run-time bounds");

    const auto copy = [this](const Value& value) {
        Value snapshot = value;
        snapshot.reg = newRegister(value.type);
        emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(snapshot.reg),
                                    eir::Operand::reg(value.reg)));
        return snapshot;
    };
    const std::optional<Value> left = expression(tree_left(range));
    if (!left) return false;
    const Value savedLeft = copy(*left);
    const std::optional<Value> right = expression(tree_right(range));
    if (!right) return false;
    dynamicScalarBounds.insert_or_assign(
        type, DynamicScalarBounds{.left = savedLeft,
                                  .right = copy(*right),
                                  .ascending = tree_subkind(range) == RANGE_TO});
    return true;
}

void BodyTranslator::checkScalar(const Value& value, type_t type, tree_t where) {
    if (!type_is_scalar(type)) return;
    type_t constrained = scalarConstraint(type);
    if (const auto dynamic = dynamicScalarBounds.find(constrained);
        dynamic != dynamicScalarBounds.end()) {
        const auto comparable = [this, type](const Value& input) {
            if (!isSignedScalar(type)) return input;
            Value result = resize(input, 64);
            if (!result.type.isSigned()) {
                result.type = eir::Type::bits(64, true, false);
                const std::uint32_t reg = newRegister(result.type);
                emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(reg),
                                            eir::Operand::reg(result.reg)));
                result.reg = reg;
            }
            return result;
        };
        const Value position = comparable(value);
        const Value left = comparable(dynamic->second.left);
        const Value right = comparable(dynamic->second.right);
        const Value& low = dynamic->second.ascending ? left : right;
        const Value& high = dynamic->second.ascending ? right : left;
        const std::uint32_t aboveLow = compare(eir::Opcode::LessEqual, low, position);
        const std::uint32_t belowHigh = compare(eir::Opcode::LessEqual, position, high);
        const std::uint32_t inside = newRegister(eir::Type::bits(1, false, false));
        emit(eir::Instruction::make(eir::Opcode::And, eir::Operand::reg(inside),
                                    eir::Operand::reg(aboveLow), eir::Operand::reg(belowHigh)));
        const std::uint32_t outside = newBlock("out-of-range");
        const std::uint32_t within = newBlock("in-range");
        emit(eir::Instruction::make(eir::Opcode::BranchIf, {}, eir::Operand::reg(inside),
                                    eir::Operand::block(within), eir::Operand::block(outside)));
        selectBlock(outside);
        failAtRun(where,
                  std::format("value {} is outside the range of {}",
                              value.type.isReal() ? "%0g" : "%0d", type_pp(type)),
                  &value);
        jump(within);
        selectBlock(within);
        return;
    }
    if (type_kind(constrained) == T_SUBTYPE && type_has_constraint(constrained)
        && !folder().rangeOf(type)) {
        owner.unsupported(where, "a scalar subtype whose run-time bounds were not captured");
        return;
    }
    const std::optional<Folder::Range> bounds = discreteRange(type);
    if (!bounds) return;
    if (type_is_real(type)) {
        checkWithin(value, *bounds, where,
                    std::format("value %0g is outside the range {} {} {} of {}",
                                std::bit_cast<double>(bounds->left),
                                bounds->ascending ? "to" : "downto",
                                std::bit_cast<double>(bounds->right), type_pp(type)));
        return;
    }
    if (const std::optional<std::int64_t> known = folder().integer(where);
        known && *known >= bounds->low() && *known <= bounds->high())
        return;
    // Reading an object cannot manufacture a value outside its own subtype. A VHDL function is
    // checked at its return, and predefined enumeration operators return only values of their
    // result subtype. This avoids repeated checks on std_logic library hot paths.
    if (tree_has_type(where) && type_is_scalar(tree_type(where)) && !type_is_real(tree_type(where))
        && (tree_kind(where) == T_REF || tree_kind(where) == T_ARRAY_REF
            || tree_kind(where) == T_RECORD_REF
            || (tree_kind(where) == T_ATTR_REF && type_is_enum(tree_type(where)))
            || (tree_kind(where) == T_FCALL
                && (hasVhdlBody(static_cast<subprogram_kind_t>(tree_subkind(tree_ref(where))))
                    || (type_is_enum(type) && type_is_enum(tree_type(where))))))) {
        const std::optional<Folder::Range> sourceRange = discreteRange(tree_type(where));
        if (sourceRange && sourceRange->low() >= bounds->low()
            && sourceRange->high() <= bounds->high())
            return;
    }
    // An element selected from a constant table is safe too if every element fits. This covers
    // lookup tables whose declared element subtype is wider than the values they actually hold.
    if (type_is_enum(type) && tree_kind(where) == T_ARRAY_REF) {
        tree_t table = tree_value(where);
        if (tree_kind(table) == T_REF && tree_has_ref(table)
            && tree_kind(tree_ref(table)) == T_CONST_DECL && type_is_array(tree_type(table))) {
            const std::optional<Layout> layout = layoutFor(tree_type(table));
            if (layout && layout->isArray() && layout->inner.empty()
                && type_is_enum(layout->elementType) && layout->elementBits > 0
                && layout->elementBits <= 32 && layout->storage.bitWidth() <= 4096) {
                const std::optional<eir::BitVector> bits = constantBits(table, *layout, folder());
                if (bits && bits->ref().isTwoState()) {
                    bool allFit = true;
                    eir::BitVector element(layout->elementBits);
                    for (std::uint32_t offset = 0; offset < bits->width();
                         offset += layout->elementBits) {
                        eir::bitops::partSelectAt(element.mutableRef(), bits->ref(), offset);
                        const auto code = static_cast<std::int64_t>(element.ref().toUInt64());
                        if (code < bounds->low() || code > bounds->high()) {
                            allFit = false;
                            break;
                        }
                    }
                    if (allFit) return;
                }
            }
        }
    }
    // An unconstrained signed integer's storage already admits exactly its base range.
    if (value.type.isSigned() && value.type.bitWidth() == 32
        && bounds->low() == std::numeric_limits<std::int32_t>::min()
        && bounds->high() == std::numeric_limits<std::int32_t>::max())
        return;
    if (value.type.isSigned() && value.type.bitWidth() == 64
        && bounds->low() == std::numeric_limits<std::int64_t>::min()
        && bounds->high() == std::numeric_limits<std::int64_t>::max())
        return;
    Value position = value;
    if (isSignedScalar(type)) {
        // The source may be an unsigned enumeration position or narrower than the destination.
        // Compare at 64 bits so the destination's negative bounds do not truncate or become
        // unsigned, and preserve a signed source's sign as it is extended.
        position = resize(value, 64);
        if (!position.type.isSigned()) {
            const eir::Type signedType = eir::Type::bits(64, true, false);
            const std::uint32_t reg = newRegister(signedType);
            emit(eir::Instruction::make(eir::Opcode::Move, eir::Operand::reg(reg),
                                        eir::Operand::reg(position.reg)));
            position = Value{.reg = reg, .type = signedType, .vhdlType = value.vhdlType};
        }
    }
    checkWithin(position, *bounds, where,
                std::format("value %0d is outside the range {} {} {} of {}", bounds->left,
                            bounds->ascending ? "to" : "downto", bounds->right, type_pp(type)));
}

void BodyTranslator::failAtRun(tree_t where, std::string message, const Value* argument) {
    eir::SysTaskCall report;
    report.kind = eir::SysTaskKind::Report;
    report.location = owner.locate(where);
    report.arguments.push_back(eir::SysTaskArgument{
        .value = eir::Operand::reg(
            constant(eir::SeverityFailure, eir::Type::bits(8, false, false), nullptr).reg),
        .type = eir::Type::bits(8, false, false)});
    if (argument != nullptr) {
        report.arguments.push_back(eir::SysTaskArgument{.value = eir::Operand::reg(argument->reg),
                                                        .type = argument->type});
    }
    report.formatIndex = addString(std::move(message));
    emit(eir::Instruction::make(eir::Opcode::SysTask, {},
                                eir::Operand::sysCall(addSysCall(std::move(report)))));
}

void BodyTranslator::failLength(tree_t where, std::uint32_t valueBits, std::uint32_t targetBits,
                                const Layout* target, std::string_view what) {
    const std::uint32_t element = target != nullptr && target->isArray() ? target->elementBits : 0;
    if (element != 0 && valueBits % element == 0 && targetBits % element == 0) {
        failAtRun(where, std::format("a value of length {} is assigned to {} of length {}",
                                     valueBits / element, what, targetBits / element));
    } else {
        failAtRun(where, std::format("a value {} bits wide is assigned to {} {} bits wide",
                                     valueBits, what, targetBits));
    }
}

std::optional<Folder::Range> BodyTranslator::discreteRange(type_t type) const {
    if (std::optional<Folder::Range> folded = folder().rangeOf(type)) return folded;
    type_t base = type_base_recur(type);
    if (!type_is_enum(base)) return std::nullopt;
    return Folder::Range{.left = 0,
                         .right = static_cast<std::int64_t>(type_enum_literals(base)) - 1,
                         .ascending = true};
}

std::optional<BodyTranslator::Offset> BodyTranslator::elementOffset(const Layout& layout,
                                                                    tree_t index) {
    const Folder::Range& bounds = layout.index;
    if (const std::optional<std::int64_t> folded = folder().integer(index)) {
        if (*folded < bounds.low() || *folded > bounds.high()) {
            failAtRun(index,
                      std::format("index {} is outside the bounds {} {} {}", *folded, bounds.left,
                                  bounds.ascending ? "to" : "downto", bounds.right));
            return Offset{.staticOffset = 0, .dynamic = std::nullopt, .outside = true};
        }
        return Offset{.staticOffset = layout.bitOffset(*folded), .dynamic = std::nullopt};
    }

    const std::optional<Value> value = expression(index);
    if (!value) return std::nullopt;
    const auto key =
        std::tuple(value->reg, bounds.left, bounds.right, bounds.ascending, layout.elementBits);
    if (const auto known = elementOffsets.find(key); known != elementOffsets.end())
        return known->second;
    const eir::Type type = eir::Type::bits(64, true, false);
    Value position = resize(*value, 64);
    position.type = type;

    // An index outside the bounds is an error that ends the run (IEEE 1076 section 9.3.3); the
    // offset it would give is not used. The check is left out where it cannot fail: a loop's
    // parameter takes only its range's values, and an enumeration only its literals' positions,
    // since 'val, 'succ, 'pred and VHPI make no others.
    std::optional<Folder::Range> certain;
    if (tree_kind(index) == T_REF) {
        if (const auto found = loopRanges.find(tree_ref(index)); found != loopRanges.end())
            certain = found->second;
    }
    if (type_t base = type_base_recur(tree_type(index)); !certain && type_is_enum(base))
        certain = discreteRange(base);
    if (!certain || certain->low() < bounds.low() || certain->high() > bounds.high())
        checkWithin(position, bounds, index,
                    std::format("index %0d is outside the bounds {} {} {}", bounds.left,
                                bounds.ascending ? "to" : "downto", bounds.right));

    // Descending, an element's offset counts up from the right bound, and from 0 is the index
    // itself; ascending, it counts down to the right bound.
    std::uint32_t distance = position.reg;
    if (bounds.ascending || bounds.right != 0) {
        const Value right = constant(bounds.right, type, nullptr);
        distance = newRegister(type);
        emit(
            eir::Instruction::make(eir::Opcode::Subtract, eir::Operand::reg(distance),
                                   eir::Operand::reg(bounds.ascending ? right.reg : position.reg),
                                   eir::Operand::reg(bounds.ascending ? position.reg : right.reg)));
    }
    const Value scale = constant(layout.elementBits, type, nullptr);
    const std::uint32_t offset = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Multiply, eir::Operand::reg(offset),
                                eir::Operand::reg(distance), eir::Operand::reg(scale.reg)));
    Offset computed{.staticOffset = 0,
                    .dynamic = Value{.reg = offset, .type = type, .vhdlType = nullptr}};
    elementOffsets.emplace(key, computed);
    return computed;
}

BodyTranslator::Offset BodyTranslator::sum(const Offset& first, const Offset& second) {
    if (first.outside || second.outside)
        return Offset{.staticOffset = 0, .dynamic = std::nullopt, .outside = true};
    if (!first.dynamic && !second.dynamic)
        return Offset{.staticOffset = first.staticOffset + second.staticOffset, .dynamic = {}};
    // Adding nothing is not an instruction.
    if (!first.dynamic && first.staticOffset == 0) return second;
    if (!second.dynamic && second.staticOffset == 0) return first;
    const eir::Type type = eir::Type::bits(64, true, false);
    const Value left = first.dynamic ? *first.dynamic : constant(first.staticOffset, type, nullptr);
    const Value right =
        second.dynamic ? *second.dynamic : constant(second.staticOffset, type, nullptr);
    const std::uint32_t reg = newRegister(type);
    emit(eir::Instruction::make(eir::Opcode::Add, eir::Operand::reg(reg),
                                eir::Operand::reg(left.reg), eir::Operand::reg(right.reg)));
    return Offset{.staticOffset = 0,
                  .dynamic = Value{.reg = reg, .type = type, .vhdlType = nullptr}};
}

std::optional<std::pair<BodyTranslator::Offset, Layout>>
BodyTranslator::indexed(const Layout& layout, tree_t name) {
    // An array of several dimensions takes one index for each, each into the rows the one
    // before it selects.
    if (tree_params(name) != 1 + layout.inner.size()) {
        fail(name, "indexing an array with another number of indices than its dimensions");
        return std::nullopt;
    }
    Layout within = layout;
    Offset total;
    for (unsigned index = 0; index < tree_params(name); ++index) {
        const std::optional<Layout> element = elementLayout(within, folder());
        const std::optional<Offset> offset =
            elementOffset(within, tree_value(tree_param(name, index)));
        if (!element || !offset) return std::nullopt;
        total = sum(total, *offset);
        within = *element;
    }
    return std::pair(total, within);
}

std::optional<BodyTranslator::Value> BodyTranslator::element(const Value& array, tree_t name,
                                                             type_t vhdlType) {
    const std::optional<std::pair<Offset, Layout>> found = indexed(array.layout, name);
    if (!found) return std::nullopt;
    const std::optional<Offset> offset = found->first;
    const std::optional<Layout> layout = found->second;
    if (offset->outside) return zeros(*layout, vhdlType);
    const std::uint32_t at =
        offset->dynamic
            ? offset->dynamic->reg
            : constant(offset->staticOffset, eir::Type::bits(32, false, false), nullptr).reg;
    Value value{.reg = newRegister(layout->storage), .type = layout->storage, .vhdlType = vhdlType};
    value.layout = *layout;
    emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(value.reg),
                                eir::Operand::reg(array.reg), eir::Operand::reg(at)));
    return value;
}

std::optional<std::pair<Layout, BodyTranslator::Offset>>
BodyTranslator::sliceOf(const Layout& layout, tree_t range) {
    const std::optional<Folder::Range> bounds = folder().range(range);
    if (!bounds) {
        fail(range, "a slice whose bounds are not static");
        return std::nullopt;
    }
    if (bounds->length() == 0) {
        fail(range, "a null slice");
        return std::nullopt;
    }
    if (bounds->ascending != layout.index.ascending) {
        fail(range, "a slice in the other direction than its array");
        return std::nullopt;
    }
    bool outside = false;
    if (bounds->low() < layout.index.low() || bounds->high() > layout.index.high()) {
        failAtRun(range,
                  std::format("the slice {} {} {} is outside the bounds {} {} {}", bounds->left,
                              bounds->ascending ? "to" : "downto", bounds->right, layout.index.left,
                              layout.index.ascending ? "to" : "downto", layout.index.right));
        outside = true;
    }
    const std::optional<Layout> part = partLayout(layout, *bounds);
    if (!part) {
        fail(range, "a slice of this array");
        return std::nullopt;
    }
    return std::pair(*part, Offset{.staticOffset = outside ? 0 : layout.bitOffset(bounds->right),
                                   .dynamic = std::nullopt,
                                   .outside = outside});
}

std::optional<Layout> BodyTranslator::partLayout(const Layout& layout,
                                                 const Folder::Range& bounds) const {
    // Of the elements the whole has, so that each keeps the bounds it has there.
    if (!layout.element) return arrayLayout(bounds, layout.elementType, folder());
    Layout part = layout;
    part.index = bounds;
    part.storage = eir::Type::bits(static_cast<std::uint32_t>(bounds.length()) * layout.elementBits,
                                   false, false);
    return part;
}

std::optional<std::pair<Layout, BodyTranslator::Offset>>
BodyTranslator::slidingSlice(const Layout& layout, tree_t range) {
    const auto kind = static_cast<range_kind_t>(tree_subkind(range));
    if ((kind != RANGE_TO && kind != RANGE_DOWNTO)
        || (kind == RANGE_TO) != layout.index.ascending) {
        fail(range, "a slice whose bounds are not static and run the other way than its array's");
        return std::nullopt;
    }
    tree_t left = tree_left(range);
    tree_t right = tree_right(range);
    const std::optional<std::int64_t> span = layout.index.ascending
                                                 ? folder().difference(right, left)
                                                 : folder().difference(left, right);
    if (!span) {
        fail(range, "a slice whose bounds are not static, and whose length is not either");
        return std::nullopt;
    }
    if (*span < 0) {
        fail(range, "a null slice whose bounds are not static");
        return std::nullopt;
    }
    if (*span >= layout.index.length()) {
        fail(range, "a slice longer than its array");
        return std::nullopt;
    }

    // Indexed from 0, since where it lies is the run's to say; nothing selects within it.
    const Folder::Range indices =
        layout.index.ascending ? Folder::Range{.left = 0, .right = *span, .ascending = true}
                               : Folder::Range{.left = *span, .right = 0, .ascending = false};
    const std::optional<Layout> part = partLayout(layout, indices);
    if (!part) {
        fail(range, "a slice of this array");
        return std::nullopt;
    }

    // Whichever way the array runs, the right element of the slice is its lowest, at the offset
    // that element has in the whole. Each bound is checked against the array's, as VHDL checks
    // a slice's (IEEE 1076 section 8.5).
    const std::optional<Offset> offset = elementOffset(layout, right);
    if (!offset || !elementOffset(layout, left)) return std::nullopt;
    return std::pair(*part, *offset);
}

std::optional<BodyTranslator::Value> BodyTranslator::slice(const Value& array, tree_t range,
                                                           type_t vhdlType) {
    const std::optional<std::pair<Layout, Offset>> part = sliceOf(array.layout, range);
    if (!part) return std::nullopt;
    if (part->second.outside) return zeros(part->first, vhdlType);
    const Value at =
        constant(part->second.staticOffset, eir::Type::bits(32, false, false), nullptr);
    Value value{.reg = newRegister(part->first.storage),
                .type = part->first.storage,
                .vhdlType = vhdlType,
                .layout = part->first};
    emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(value.reg),
                                eir::Operand::reg(array.reg), eir::Operand::reg(at.reg)));
    return value;
}

std::optional<BodyTranslator::Value> BodyTranslator::aggregate(tree_t expression,
                                                               const Layout& layout) {
    const std::optional<Layout> element = elementLayout(layout, folder());
    if (!element) {
        fail(expression, "an aggregate of these elements");
        return std::nullopt;
    }
    const Folder::Range& bounds = layout.index;
    const std::int64_t length = bounds.length();

    // Built in a register that starts as zeros, each element spliced in where it goes; `others`
    // fills what the rest leave.
    Value result =
        constantArray(eir::BitVector::filled(layout.storage.bitWidth(), eir::Logic::Zero), layout,
                      tree_type(expression));
    std::vector<bool> placed(static_cast<std::size_t>(length), false);
    const auto splice = [&](std::int64_t position, const Value& value) {
        const std::int64_t index =
            bounds.ascending ? bounds.left + position : bounds.left - position;
        const Value at =
            constant(layout.bitOffset(index), eir::Type::bits(32, false, false), nullptr);
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(value.reg), eir::Operand::reg(at.reg)));
        placed[static_cast<std::size_t>(position)] = true;
    };
    const auto positionOf = [&bounds](std::int64_t index) {
        return bounds.ascending ? index - bounds.left : bounds.left - index;
    };
    // NVC finds an element given twice among the choices it knows, and this among those that take
    // a generic's value.
    const auto isFree = [&](tree_t association, std::int64_t position) {
        if (!placed[static_cast<std::size_t>(position)]) return true;
        owner.illegal(association, "an earlier choice of this aggregate gives the same element");
        return false;
    };

    std::int64_t next = 0;
    tree_t others = nullptr;
    const unsigned count = tree_assocs(expression);
    for (unsigned index = 0; index < count; ++index) {
        tree_t association = tree_assoc(expression, index);
        tree_t valueTree = tree_value(association);
        switch (tree_subkind(association)) {
        case A_POS: {
            if (next >= length) {
                fail(association, "an aggregate with more elements than its array");
                return std::nullopt;
            }
            const std::optional<Value> value = this->expression(valueTree, &*element);
            if (!value) return std::nullopt;
            splice(next++, resize(*value, element->storage.bitWidth()));
            break;
        }
        case A_NAMED: {
            const std::optional<std::int64_t> at = folder().integer(tree_name(association));
            if (!at || positionOf(*at) < 0 || positionOf(*at) >= length) {
                fail(association,
                     "a named element whose index is not static and inside the bounds");
                return std::nullopt;
            }
            if (!isFree(association, positionOf(*at))) return std::nullopt;
            const std::optional<Value> value = this->expression(valueTree, &*element);
            if (!value) return std::nullopt;
            splice(positionOf(*at), resize(*value, element->storage.bitWidth()));
            break;
        }
        case A_RANGE: {
            const std::optional<Folder::Range> range = folder().range(tree_range(association, 0));
            if (!range) {
                fail(association, "a choice whose range is not static");
                return std::nullopt;
            }
            const std::optional<Value> value = this->expression(valueTree, &*element);
            if (!value) return std::nullopt;
            const Folder::Range span = *range;
            const Value filled = resize(*value, element->storage.bitWidth());
            for (std::int64_t at = span.low(); at <= span.high(); ++at) {
                if (positionOf(at) < 0 || positionOf(at) >= length) {
                    fail(association, "a choice outside the bounds of the aggregate");
                    return std::nullopt;
                }
                if (!isFree(association, positionOf(at))) return std::nullopt;
                splice(positionOf(at), filled);
            }
            break;
        }
        case A_SLICE: {
            const std::optional<Folder::Range> range = folder().range(tree_range(association, 0));
            if (!range) {
                fail(association, "an array-valued choice whose range is not static");
                return std::nullopt;
            }
            const Folder::Range span = *range;
            std::optional<Layout> part;
            if (span.length() > 0) {
                const std::int64_t first =
                    std::min(positionOf(span.low()), positionOf(span.high()));
                const std::int64_t last = std::max(positionOf(span.low()), positionOf(span.high()));
                if (first < 0 || last >= length) {
                    fail(association, "a choice outside the bounds of the aggregate");
                    return std::nullopt;
                }
                part = partLayout(layout, span);
                if (!part) return std::nullopt;
            }
            const std::optional<Value> value = this->expression(valueTree, part ? &*part : nullptr);
            if (!value) return std::nullopt;
            if (!value->layout.isArray()) {
                fail(association, "an array-valued choice without a known array layout");
                return std::nullopt;
            }
            const bool matches =
                value->layout.index.length() == span.length()
                && (span.length() == 0 || value->layout.elementBits == layout.elementBits);
            if (!matches) {
                failAtRun(association,
                          value->layout.index.length() != span.length()
                              ? "the length of an aggregate choice does not match its value"
                              : "the elements of an aggregate choice have the wrong size");
            }
            if (span.length() > 0) {
                const std::int64_t first =
                    std::min(positionOf(span.low()), positionOf(span.high()));
                if (matches) {
                    const std::int64_t atIndex = bounds.ascending ? span.high() : span.low();
                    const Value at = constant(layout.bitOffset(atIndex),
                                              eir::Type::bits(32, false, false), nullptr);
                    emit(eir::Instruction::make(
                        eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                        eir::Operand::reg(value->reg), eir::Operand::reg(at.reg)));
                }
                for (std::int64_t offset = 0; offset < span.length(); ++offset) {
                    if (!isFree(association, first + offset)) return std::nullopt;
                    placed[static_cast<std::size_t>(first + offset)] = true;
                }
            }
            break;
        }
        case A_OTHERS: others = valueTree; break;
        default: fail(association, "this kind of aggregate element"); return std::nullopt;
        }
    }

    if (others != nullptr) {
        const std::optional<Value> value = this->expression(others, &*element);
        if (!value) return std::nullopt;
        const Value filled = resize(*value, element->storage.bitWidth());
        for (std::int64_t position = 0; position < length; ++position) {
            if (!placed[static_cast<std::size_t>(position)]) splice(position, filled);
        }
    }
    if (std::ranges::find(placed, false) != placed.end()) {
        fail(expression, "an aggregate that leaves elements without a value");
        return std::nullopt;
    }
    return result;
}

std::optional<Layout> BodyTranslator::unboundedLayout(type_t type, std::int64_t length,
                                                      tree_t where) {
    const std::optional<Folder::Range> indexRange =
        folder().rangeOf(type_index(type_base_recur(type), 0));
    if (!indexRange) {
        fail(where, "an array value whose index type has no static bounds");
        return std::nullopt;
    }
    const std::int64_t right =
        indexRange->ascending ? indexRange->left + length - 1 : indexRange->left - length + 1;
    std::optional<Layout> layout = arrayLayout(
        Folder::Range{.left = indexRange->left, .right = right, .ascending = indexRange->ascending},
        type_elem(type), folder());
    if (!layout) fail(where, "an array value of this length");
    return layout;
}

std::optional<BodyTranslator::Value> BodyTranslator::positionalAggregate(tree_t expression,
                                                                         const Layout* layout) {
    type_t type = tree_type(expression);
    const std::optional<Layout> element =
        layout != nullptr ? elementLayout(*layout, folder()) : layoutFor(type_elem(type));
    if (!element) {
        fail(expression, "an aggregate of these elements");
        return std::nullopt;
    }

    // Each piece is one element, or a whole array of them, in order from the left.
    std::vector<Value> pieces;
    std::uint64_t bits = 0;
    for (unsigned index = 0; index < tree_assocs(expression); ++index) {
        tree_t association = tree_assoc(expression, index);
        const bool single = tree_subkind(association) == A_POS;
        std::optional<Value> value =
            this->expression(tree_value(association), single ? &*element : nullptr);
        if (!value) return std::nullopt;
        if (single) {
            value = resize(*value, element->storage.bitWidth());
        } else if (!value->layout.isArray()) {
            fail(association, "a concatenation operand whose bounds are not known here");
            return std::nullopt;
        }
        // A null array is no elements, only its placeholder.
        if (value->layout.isNull()) continue;
        bits += value->type.bitWidth();
        pieces.push_back(*value);
    }
    const auto length = static_cast<std::int64_t>(bits / element->storage.bitWidth());

    std::optional<Layout> result = layout != nullptr ? std::optional(*layout) : layoutFor(type);
    if (!result) result = unboundedLayout(type, length, expression);
    if (!result) return std::nullopt;
    // One of another length fails only where the run reaches it; what it stands for is never
    // used.
    if (result->storage.bitWidth() != bits) {
        failAtRun(expression,
                  std::format("an aggregate of length {} is used where one of length {} is", length,
                              result->index.length()));
        return constantArray(eir::BitVector::filled(result->storage.bitWidth(), eir::Logic::Zero),
                             *result, type);
    }

    // The leftmost piece takes the highest bits, whichever way the bounds run.
    Value built = constantArray(
        eir::BitVector::filled(result->storage.bitWidth(), eir::Logic::Zero), *result, type);
    std::uint64_t below = bits;
    for (const Value& piece : pieces) {
        below -= piece.type.bitWidth();
        const Value at =
            constant(static_cast<std::int64_t>(below), eir::Type::bits(32, false, false), nullptr);
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(built.reg),
                                    eir::Operand::reg(piece.reg), eir::Operand::reg(at.reg)));
    }
    return built;
}

std::optional<Layout> BodyTranslator::nullAggregate(tree_t aggregate) {
    if (tree_assocs(aggregate) != 1) return std::nullopt;
    tree_t association = tree_assoc(aggregate, 0);
    if (tree_subkind(association) != A_RANGE) return std::nullopt;
    const std::optional<Folder::Range> range = folder().range(tree_range(association, 0));
    type_t type = tree_type(aggregate);
    if (!range || range->length() != 0 || !type_is_array(type) || dimension_of(type) != 1)
        return std::nullopt;
    type_t elementType = type_elem(type);
    const Folder::Ranges elementIndex = folder().elementBoundsOf(aggregate);
    return nullLayout(*range, elementType, folder(), elementIndex);
}

std::optional<BodyTranslator::Value> BodyTranslator::concatenation(tree_t expression) {
    type_t resultType = tree_type(expression);
    type_t elementType = type_elem(resultType);
    const std::optional<Layout> element = layoutFor(elementType);
    if (!element || tree_params(expression) != 2) {
        fail(expression, "a concatenation of these values");
        return std::nullopt;
    }

    // Each operand is an array of the result's type or a single element of it.
    std::vector<Value> operands;
    for (unsigned index = 0; index < 2; ++index) {
        tree_t operand = tree_value(tree_param(expression, index));
        const bool single = type_eq(tree_type(operand), elementType);
        std::optional<Value> value = this->expression(operand, single ? &*element : nullptr);
        if (!value) return std::nullopt;
        if (!single && !value->layout.isArray()) {
            fail(operand, "a concatenation operand whose bounds are not known here");
            return std::nullopt;
        }
        operands.push_back(*value);
    }
    // A null operand has no elements, only its placeholder; with a null left one the result is
    // the right one (IEEE 1076 section 9.2.5).
    if (operands[0].layout.isNull() && operands[1].layout.isArray()) return operands[1];
    const std::uint32_t leftBits = operands[0].layout.isNull() ? 0 : operands[0].type.bitWidth();
    const std::uint32_t rightBits = operands[1].layout.isNull() ? 0 : operands[1].type.bitWidth();
    const std::int64_t length = (leftBits + rightBits) / element->storage.bitWidth();

    // The bounds are the result subtype's, or the index subtype's left bound and direction.
    std::optional<Layout> layout = layoutFor(resultType);
    if (!layout) layout = unboundedLayout(resultType, length, expression);
    if (!layout || layout->storage.bitWidth() != leftBits + rightBits) {
        fail(expression, "a concatenation of this length");
        return std::nullopt;
    }

    Value result = constantArray(
        eir::BitVector::filled(layout->storage.bitWidth(), eir::Logic::Zero), *layout, resultType);
    const Value low = constant(0, eir::Type::bits(32, false, false), nullptr);
    const Value high = constant(rightBits, eir::Type::bits(32, false, false), nullptr);
    if (rightBits != 0) {
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(operands[1].reg),
                                    eir::Operand::reg(low.reg)));
    }
    if (leftBits != 0) {
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(operands[0].reg),
                                    eir::Operand::reg(high.reg)));
    }
    return result;
}

std::optional<BodyTranslator::Value> BodyTranslator::arrayOperator(tree_t expression,
                                                                   subprogram_kind_t kind) {
    type_t resultType = tree_type(expression);
    const bool ordering = kind == S_ARRAY_EQ || kind == S_ARRAY_NEQ || kind == S_ARRAY_LT
                          || kind == S_ARRAY_LE || kind == S_ARRAY_GT || kind == S_ARRAY_GE;
    for (unsigned index = 0; ordering && index < tree_params(expression); ++index) {
        tree_t operand = tree_value(tree_param(expression, index));
        if (runTimeString(operand) != nullptr || isRunTimeSlice(operand)
            || isComposedString(operand))
            return runTimeStringComparison(expression, kind);
    }
    std::vector<Value> operands;
    for (unsigned index = 0; index < tree_params(expression); ++index) {
        const std::optional<Value> operand =
            this->expression(tree_value(tree_param(expression, index)));
        if (!operand) return std::nullopt;
        if (!operand->layout.isArray()) {
            fail(expression, "an array operator on an operand whose bounds are not known here");
            return std::nullopt;
        }
        operands.push_back(*operand);
    }

    // Arrays of different lengths are never equal (IEEE 1076 section 9.2.3), and are ordered
    // element by element, which needs more than a comparison of their bits.
    const bool binary = operands.size() == 2;
    const bool sameLength = binary && operands[0].type.bitWidth() == operands[1].type.bitWidth();
    switch (kind) {
    case S_ARRAY_EQ:
    case S_ARRAY_NEQ: {
        if (!binary) break;
        if (!sameLength) {
            return constant(kind == S_ARRAY_NEQ ? 1 : 0, eir::Type::bits(8, false, false),
                            resultType);
        }
        return booleanOf(compare(kind == S_ARRAY_EQ ? eir::Opcode::Equal : eir::Opcode::NotEqual,
                                 operands[0], operands[1]),
                         resultType);
    }

    // Of two arrays of enumeration values and one length, the first element that differs decides,
    // and the left element is in the highest bits: the bits compare as the elements do.
    case S_ARRAY_LT:
    case S_ARRAY_LE:
    case S_ARRAY_GT:
    case S_ARRAY_GE: {
        // Strings of different lengths are ordered as the kernel orders them in its scratch.
        if (binary && !sameLength && operands[0].layout.elementBits == 8
            && isStringType(tree_type(tree_value(tree_param(expression, 0))))) {
            const Value mark = scratchMark();
            const Value left = copyToScratch(operands[0], expression);
            const Value right = copyToScratch(operands[1], expression);
            Value result = stringComparison(left, right, kind, expression);
            releaseScratch(mark);
            return result;
        }
        if (!sameLength || !type_is_enum(operands[0].layout.elementType)) break;
        const bool swapped = kind == S_ARRAY_GT || kind == S_ARRAY_GE;
        const eir::Opcode opcode = kind == S_ARRAY_LT || kind == S_ARRAY_GT
                                       ? eir::Opcode::LessThan
                                       : eir::Opcode::LessEqual;
        return booleanOf(compare(opcode, operands[swapped ? 1 : 0], operands[swapped ? 0 : 1]),
                         resultType);
    }

    // On arrays of `bit` and `boolean`, whose elements are 0 and 1, the logical operators are the
    // bitwise ones, with a negation flipping the low bit of each element.
    case S_ARRAY_AND:
    case S_ARRAY_OR:
    case S_ARRAY_XOR:
    case S_ARRAY_NAND:
    case S_ARRAY_NOR:
    case S_ARRAY_XNOR:
    case S_ARRAY_NOT: {
        const bool unary = kind == S_ARRAY_NOT;
        if (unary ? operands.size() != 1 : !sameLength) break;
        const Value& left = operands[0];
        std::uint32_t reg = left.reg;
        if (!unary) {
            eir::Opcode opcode = eir::Opcode::Xor;
            if (kind == S_ARRAY_AND || kind == S_ARRAY_NAND) opcode = eir::Opcode::And;
            if (kind == S_ARRAY_OR || kind == S_ARRAY_NOR) opcode = eir::Opcode::Or;
            reg = newRegister(left.type);
            emit(eir::Instruction::make(opcode, eir::Operand::reg(reg), eir::Operand::reg(left.reg),
                                        eir::Operand::reg(operands[1].reg)));
        }
        if (unary || kind == S_ARRAY_NAND || kind == S_ARRAY_NOR || kind == S_ARRAY_XNOR) {
            eir::BitVector ones = eir::BitVector::filled(left.type.bitWidth(), eir::Logic::Zero);
            for (std::uint32_t bit = 0; bit < left.type.bitWidth(); bit += left.layout.elementBits)
                ones.set(bit, eir::Logic::One);
            const Value mask = constantArray(ones, left.layout, nullptr);
            const std::uint32_t inverted = newRegister(left.type);
            emit(eir::Instruction::make(eir::Opcode::Xor, eir::Operand::reg(inverted),
                                        eir::Operand::reg(reg), eir::Operand::reg(mask.reg)));
            reg = inverted;
        }
        return Value{.reg = reg, .type = left.type, .vhdlType = resultType, .layout = left.layout};
    }

    default: break;
    }
    fail(expression, std::string("the operator ") + istr(tree_ident(expression)) + " on "
                         + type_pp(operands.empty() ? resultType : operands[0].vhdlType));
    return std::nullopt;
}

std::optional<BodyTranslator::Value> BodyTranslator::field(const Value& record, tree_t name,
                                                           type_t vhdlType) {
    if (!record.layout.isRecord() || !tree_has_ref(name)) {
        fail(name, "selecting a field of something that is not a record");
        return std::nullopt;
    }
    const unsigned position = tree_pos(tree_ref(name));
    const Layout& layout = record.layout.fields.at(position);
    const Value at = constant(record.layout.fieldOffsets.at(position),
                              eir::Type::bits(32, false, false), nullptr);
    Value value{.reg = newRegister(layout.storage),
                .type = layout.storage,
                .vhdlType = vhdlType,
                .layout = layout};
    emit(eir::Instruction::make(eir::Opcode::PartSelect, eir::Operand::reg(value.reg),
                                eir::Operand::reg(record.reg), eir::Operand::reg(at.reg)));
    return value;
}

std::optional<BodyTranslator::Value> BodyTranslator::recordAggregate(tree_t expression,
                                                                     const Layout& layout) {
    // Each field spliced in at its offset, by position or by name; `others` fills what is left.
    Value result =
        constantArray(eir::BitVector::filled(layout.storage.bitWidth(), eir::Logic::Zero), layout,
                      tree_type(expression));
    result.layout = layout;
    std::vector<bool> placed(layout.fields.size(), false);
    const auto splice = [&](std::size_t position, tree_t valueTree) {
        const Layout& field = layout.fields[position];
        const std::optional<Value> value = this->expression(valueTree, &field);
        if (!value) return false;
        if (value->type.bitWidth() != field.storage.bitWidth() && field.isComposite())
            return fail(valueTree, "a field value of another length than its field");
        const Value at =
            constant(layout.fieldOffsets[position], eir::Type::bits(32, false, false), nullptr);
        emit(eir::Instruction::make(eir::Opcode::SplicePart, eir::Operand::reg(result.reg),
                                    eir::Operand::reg(resize(*value, field.storage.bitWidth()).reg),
                                    eir::Operand::reg(at.reg)));
        placed[position] = true;
        return true;
    };

    std::size_t next = 0;
    tree_t others = nullptr;
    for (unsigned index = 0; index < tree_assocs(expression); ++index) {
        tree_t association = tree_assoc(expression, index);
        std::size_t position = 0;
        switch (tree_subkind(association)) {
        case A_POS: position = next++; break;
        case A_NAMED: {
            tree_t name = tree_name(association);
            if (tree_kind(name) != T_REF || !tree_has_ref(name)
                || tree_kind(tree_ref(name)) != T_FIELD_DECL) {
                fail(association, "a record aggregate naming something other than a field");
                return std::nullopt;
            }
            position = tree_pos(tree_ref(name));
            break;
        }
        case A_OTHERS: others = tree_value(association); continue;
        default: fail(association, "this kind of record aggregate element"); return std::nullopt;
        }
        if (position >= layout.fields.size()) {
            fail(association, "a record aggregate with more elements than fields");
            return std::nullopt;
        }
        if (!splice(position, tree_value(association))) return std::nullopt;
    }
    for (std::size_t position = 0; position < layout.fields.size(); ++position) {
        if (placed[position]) continue;
        if (others == nullptr) {
            fail(expression, "a record aggregate that leaves a field without a value");
            return std::nullopt;
        }
        if (!splice(position, others)) return std::nullopt;
    }
    return result;
}

} // namespace enzan::frontend::vhdl

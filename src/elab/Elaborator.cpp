// SPDX-License-Identifier: GPL-3.0-or-later

#include "elab/Elaborator.h"

#include "common/Assert.h"
#include "common/Diagnostics.h"
#include "common/Names.h"
#include "eir/Module.h"
#include "eir/Process.h"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace enzan::elab {

namespace {

/// One process's write of a range of one slot, for finding where drivers overlap.
struct DriverRange {
    std::uint32_t lowBit = 0;
    std::uint32_t width = 0;

    /// Index into the elaborated design's process list.
    std::uint32_t process = 0;

    /// True for a continuous assignment, which drives its bits; false for a procedural
    /// block, which only writes them.
    bool continuous = false;

    [[nodiscard]] std::uint32_t endBit() const noexcept { return lowBit + width; }
};

/// Names the overlapping bits of a slot for a diagnostic.
///
/// Counted from bit 0 at the least significant end, which is how every other part of Enzan
/// numbers a signal's bits: the declared range is not kept past the frontend.
std::string describeBits(std::uint32_t lowBit, std::uint32_t endBit, std::uint32_t slotWidth) {
    if (slotWidth == 1) return "its only bit";
    if (endBit - lowBit == 1) return std::format("bit {}", lowBit);
    return std::format("bits [{}:{}]", endBit - 1, lowBit);
}

} // namespace

/// Does the work, so that Elaborator itself stays a thin, reusable entry point and
/// all the mutable bookkeeping has a scope that ends.
class Elaborator::Builder {
public:
    Builder(const eir::Design& analysedDesign, DiagnosticEngine& engine,
            const ResolutionAnswers& resolutions)
        : design(analysedDesign), diagnostics(engine), knownResolutions(resolutions) {}

    std::unique_ptr<ElaboratedDesign> run(std::span<const std::string> topModuleNames) {
        // Several top levels are several roots, each an instance as the one top is; the first is
        // the design's own, the name a front end shows.
        std::vector<std::uint32_t> topIndices;
        if (topModuleNames.empty()) {
            const std::optional<std::uint32_t> topIndex = resolveTop("");
            if (!topIndex.has_value()) return nullptr;
            topIndices.push_back(*topIndex);
        }
        for (const std::string& name : topModuleNames) {
            const std::optional<std::uint32_t> topIndex = resolveTop(name);
            if (!topIndex.has_value()) return nullptr;
            if (std::ranges::find(topIndices, *topIndex) == topIndices.end())
                topIndices.push_back(*topIndex);
        }

        // A top instance is named for the module as the source names it, so that a design
        // elaborated with `tb` as its top has `/tb/...` paths — which is what a user typing a
        // hierarchical path like /tb/u_dut/count names. The source's name rather than the
        // definition's, because a parameterised top's definition is named for its values, and
        // `/counter$WIDTH_8/count` is a path nobody would write. The design reports its tops by
        // the same names, since those are the names a front end shows.
        result = std::make_unique<ElaboratedDesign>();
        for (const std::uint32_t topIndex : topIndices) {
            const eir::ModuleDefinition& top = design.module(topIndex);
            result->topNames.push_back(top.sourceName.empty() ? top.name : top.sourceName);
        }
        for (std::size_t index = 0; index < topIndices.size(); ++index) {
            const std::string& topName = result->topNames[index];
            const std::uint32_t topInstance =
                createInstance("/" + topName, topName, topIndices[index], Instance::NoParent);
            if (!expand(topInstance)) return nullptr;
        }
        // A package's own subprograms may refer to another package's variables, or call into it, so
        // the two go on until neither adds an instance.
        for (std::size_t instances = 0; instances != result->instanceList.size();) {
            instances = result->instanceList.size();
            if (!instantiatePackages()) return nullptr;
            if (!instantiateCalledDefinitions()) return nullptr;
        }
        if (!bindHierarchicalReferences()) return nullptr;

        collectProcesses();
        if (!bindCalls()) return nullptr;
        if (!checkDrivers()) return nullptr;
        if (!bindResolutions()) return nullptr;

        return std::move(result);
    }

private:
    std::optional<std::uint32_t> resolveTop(std::string_view topModuleName) {
        if (!topModuleName.empty()) {
            std::vector<std::string_view> ambiguity;
            const std::optional<std::uint32_t> index =
                design.findModuleIndex(topModuleName, &ambiguity);
            if (!index.has_value() && !ambiguity.empty()) {
                diagnostics.report(DiagCode::AmbiguousModule, SourceLocation(), topModuleName,
                                   quotedNames(ambiguity), topModuleName);
                return std::nullopt;
            }
            // A parameterised module is named for its parameter values, so the name a user
            // wrote is its source name. Tried second, so an exact name still wins.
            if (!index.has_value()) {
                const std::vector<std::uint32_t> specialisations =
                    design.findSpecialisations(topModuleName);
                if (specialisations.size() == 1) return specialisations.front();
                if (specialisations.size() > 1) {
                    std::vector<std::string_view> names;
                    names.reserve(specialisations.size());
                    for (const std::uint32_t candidate : specialisations)
                        names.push_back(design.module(candidate).name);
                    diagnostics.report(DiagCode::AmbiguousSpecialisation, SourceLocation(),
                                       topModuleName, quotedNames(names));
                    return std::nullopt;
                }
            }

            // By the names the sources give them, which is what `--top` takes, once each: a
            // parameterised module's definitions are named for their values, and a package is no
            // top level.
            if (!index.has_value()) {
                std::vector<std::string> names;
                for (const eir::ModuleDefinition& definition : design.modules()) {
                    if (definition.isPackage) continue;
                    const std::string& name =
                        definition.sourceName.empty() ? definition.name : definition.sourceName;
                    if (std::ranges::find(names, name) == names.end()) names.push_back(name);
                }
                diagnostics.report(DiagCode::TopModuleNotFound, SourceLocation(), topModuleName,
                                   quotedNames(names));
                return std::nullopt;
            }
            return index;
        }

        // Choosing a top level is safe only when the choice is forced.
        const std::vector<std::string> candidates = design.candidateTopModules();
        if (candidates.size() == 1) return design.findModuleIndex(candidates.front());

        // By the names the source gives them, which is what `--top` takes; a parameterised one's
        // definition is named for its values.
        std::vector<std::string> shown;
        shown.reserve(candidates.size());
        for (const std::string& candidate : candidates) {
            const std::optional<std::uint32_t> index = design.findModuleIndex(candidate);
            const std::string& source = index ? design.module(*index).sourceName : candidate;
            shown.push_back(source.empty() ? candidate : source);
        }
        DiagnosticBuilder refusal = diagnostics.report(DiagCode::NoTopModule, SourceLocation(),
                                                       candidates.size(), quotedNames(shown));
        // AMD's models reach `glbl` by name, so it is a top level beside the design's own.
        if (candidates.size() > 1 && std::ranges::find(shown, "glbl") != shown.end())
            refusal.note({},
                         "a design with AMD's `glbl` has two top levels; give `--top` for each, "
                         "as `--top <design> --top glbl`");
        return std::nullopt;
    }

    std::uint32_t createInstance(std::string path, std::string name, std::uint32_t definitionIndex,
                                 std::uint32_t parent) {
        const auto index = static_cast<std::uint32_t>(result->instanceList.size());

        Instance instance;
        instance.path = std::move(path);
        instance.name = std::move(name);
        instance.definitionIndex = definitionIndex;
        instance.parent = parent;
        instance.objectSlots.assign(design.module(definitionIndex).objects.size(), NoSlot);
        instance.objectDriveSlots.assign(design.module(definitionIndex).objects.size(), NoSlot);

        result->instancesByPath.emplace(instance.path, index);
        result->instanceList.push_back(std::move(instance));

        if (parent != Instance::NoParent) result->instanceList[parent].children.push_back(index);

        return index;
    }

    /// Allocates a slot for one object of `definition` at `path`, and names it.
    std::uint32_t allocateSlot(const eir::ModuleDefinition& definition, std::uint32_t objectIndex,
                               const std::string& path) {
        const eir::Object& object = definition.objects[objectIndex];

        const auto slotIndex = static_cast<std::uint32_t>(result->slotList.size());

        Slot slot;
        slot.type = object.type;
        slot.kind = object.kind;
        slot.netKind = object.netKind;
        slot.unpackedDimensions = object.unpackedDimensions;
        slot.elementWidth = object.elementWidth;
        slot.holdsNothing = object.holdsNothing;
        slot.wordOffset = result->arenaSize;
        slot.path = path;
        slot.enumIndex = internEnum(definition, object.enumIndex);
        slot.encoding = object.encoding;
        slot.resolution = object.resolution;
        slot.resolutionRanges = object.resolutionRanges;
        result->arenaSize += object.type.storageWords();

        result->slotList.push_back(std::move(slot));
        nameSlot(path, slotIndex);
        return slotIndex;
    }

    /// Copies a definition's enumeration into the elaborated design's table, or finds the
    /// copy already there. Returns `Slot::NoEnum` when the object has no enumeration.
    ///
    /// Copied rather than pointed at because an `ElaboratedDesign` outlives no part of the
    /// analysed one by contract but is handed around on its own, and a table of a handful of
    /// names is cheaper to copy than a lifetime rule is to keep.
    std::uint32_t internEnum(const eir::ModuleDefinition& definition, std::uint32_t enumIndex) {
        if (enumIndex == eir::Object::NoEnum) return Slot::NoEnum;
        if (enumIndex >= definition.enums.size()) return Slot::NoEnum;

        const eir::EnumDefinition& wanted = definition.enums[enumIndex];

        const auto same = [&wanted](const eir::EnumDefinition& existing) {
            if (existing.name != wanted.name) return false;
            if (existing.members.size() != wanted.members.size()) return false;

            return std::ranges::equal(
                existing.members, wanted.members,
                [](const eir::EnumMember& left, const eir::EnumMember& right) {
                    return left.name == right.name && left.value == right.value;
                });
        };

        const auto found = std::ranges::find_if(result->enumList, same);
        if (found != result->enumList.end()) {
            return static_cast<std::uint32_t>(found - result->enumList.begin());
        }

        const auto index = static_cast<std::uint32_t>(result->enumList.size());
        result->enumList.push_back(wanted);
        return index;
    }

    /// Records that `path` names `slotIndex`.
    void nameSlot(const std::string& path, std::uint32_t slotIndex) {
        result->slotsByPath.emplace(path, slotIndex);
    }

    /// Expands one instance: allocates its slots, binds its ports and recurses.
    bool expand(std::uint32_t instanceIndex) {
        const eir::ModuleDefinition& definition =
            design.module(result->instanceList[instanceIndex].definitionIndex);

        // Objects first, so that a child's port can find the parent object it binds
        // to. Ports are collapsed onto the parent's slot when the instance is created
        // below, which is why this loop skips nothing: an object that turns out to be
        // a collapsed port has its slot overwritten before anything reads it.
        for (std::uint32_t objectIndex = 0; objectIndex < definition.objects.size();
             ++objectIndex) {
            if (result->instanceList[instanceIndex].objectSlots[objectIndex] != NoSlot) continue;
            // A hierarchical reference has no storage of its own; it is bound once the whole
            // tree exists, since what it names may be in a part not yet expanded. A VHDL package's
            // signal is the exception, below.
            if (!definition.objects[objectIndex].hierarchicalPath.empty()) continue;

            const std::string path = result->instanceList[instanceIndex].path + '/'
                                     + definition.objects[objectIndex].name;
            // A package's object may have had its slot since a reference to it was reached.
            const auto known =
                definition.isPackage ? result->slotsByPath.find(path) : result->slotsByPath.end();
            const std::uint32_t slotIndex = known != result->slotsByPath.end()
                                                ? known->second
                                                : allocateSlot(definition, objectIndex, path);
            result->instanceList[instanceIndex].objectSlots[objectIndex] = slotIndex;
            result->instanceList[instanceIndex].objectDriveSlots[objectIndex] = slotIndex;
        }

        if (definition.language == eir::Language::Vhdl) {
            for (std::uint32_t objectIndex = 0; objectIndex < definition.objects.size();
                 ++objectIndex)
                bindPackageObject(instanceIndex, objectIndex);
        }

        return std::ranges::all_of(definition.instances, [&](const eir::Instance& child) {
            return expandChild(instanceIndex, child);
        });
    }

    /// Binds an object that refers to a VHDL package's to its slot, which it allocates the first
    /// time: a child's port may be connected to a package's signal, and ports are bound as the tree
    /// is made, before the package has its instance. One that is missing is reported with the other
    /// references.
    void bindPackageObject(std::uint32_t instanceIndex, std::uint32_t objectIndex) {
        const eir::ModuleDefinition& referring =
            design.module(result->instanceList[instanceIndex].definitionIndex);
        const std::string& reference = referring.objects[objectIndex].hierarchicalPath;
        if (!reference.starts_with('/')) return;
        const auto known = result->slotsByPath.find(reference);
        std::uint32_t slotIndex = known != result->slotsByPath.end() ? known->second : NoSlot;
        if (slotIndex == NoSlot) {
            const std::size_t slash = reference.find('/', 1);
            const std::optional<std::uint32_t> package =
                design.findModuleIndex(reference.substr(1, slash - 1) + "::");
            if (!package) return;
            const eir::ModuleDefinition& definition = design.module(*package);
            const std::string_view name = std::string_view(reference).substr(slash + 1);
            const auto object = std::ranges::find(definition.objects, name, &eir::Object::name);
            if (object == definition.objects.end()) return;
            slotIndex = allocateSlot(
                definition, static_cast<std::uint32_t>(object - definition.objects.begin()),
                reference);
        }
        result->instanceList[instanceIndex].objectSlots[objectIndex] = slotIndex;
        result->instanceList[instanceIndex].objectDriveSlots[objectIndex] = slotIndex;
    }

    bool expandChild(std::uint32_t parentIndex, const eir::Instance& child) {
        std::vector<std::string_view> ambiguity;
        const std::optional<std::uint32_t> childDefinition =
            design.findModuleIndex(child.definitionName, &ambiguity);
        if (!childDefinition.has_value() && !ambiguity.empty()) {
            diagnostics.report(DiagCode::AmbiguousModule, child.location, child.definitionName,
                               quotedNames(ambiguity), child.definitionName);
            return false;
        }
        if (!childDefinition.has_value()) {
            diagnostics.report(DiagCode::UnresolvedInstance, child.location, child.name,
                               child.definitionName);
            return false;
        }

        // Recursion is checked along the current path rather than globally: a module
        // may legitimately appear many times in a hierarchy, just never inside itself.
        if (activeDefinitions.contains(*childDefinition)) {
            diagnostics.report(DiagCode::RecursiveInstantiation, child.location,
                               child.definitionName, result->instanceList[parentIndex].path);
            return false;
        }

        const std::string path = result->instanceList[parentIndex].path + '/' + child.name;
        const std::uint32_t childIndex =
            createInstance(path, child.name, *childDefinition, parentIndex);
        if (!bindInterfaces(parentIndex, childIndex, child)) return false;

        if (!bindPorts(parentIndex, childIndex, child)) return false;

        activeDefinitions.insert(*childDefinition);
        const bool expanded = expand(childIndex);
        activeDefinitions.erase(*childDefinition);
        return expanded;
    }

    /// Collapses each connected port onto the parent object's slot.
    ///
    /// Collapsing rather than generating an implicit continuous assignment per port:
    /// a connection between two objects of the same width is the same storage under
    /// two names, which is what commercial tools do and what makes a port cost
    /// nothing at run time. The alternative would add a process and a delta cycle to
    /// every port in the design.
    bool bindPorts(std::uint32_t parentIndex, std::uint32_t childIndex,
                   const eir::Instance& child) {
        const eir::ModuleDefinition& childDefinition =
            design.module(result->instanceList[childIndex].definitionIndex);
        const Instance& parent = result->instanceList[parentIndex];

        return std::ranges::all_of(child.connections, [&](const eir::PortConnection& connection) {
            ENZAN_ASSERT(connection.portIndex < childDefinition.ports.size(),
                         "the verifier rejects an out-of-range port index");
            const eir::Port& port = childDefinition.ports[connection.portIndex];

            if (!connection.connected()) {
                // An output left open is what its module drives it to, and nothing outside
                // reads it, so there is nothing to say of it.
                if (port.direction == eir::PortDirection::Output) return true;

                // A net pulled or tied to a value, `tri0 stall`, is a port made to be left open.
                const eir::Object& object = childDefinition.objects[port.objectIndex];
                if (object.kind == eir::ObjectKind::Net
                    && eir::undrivenValue(object.netKind) != eir::Logic::HighZ)
                    return true;

                // Left to read as X rather than tied off. A silently tied-off input is
                // how a missing connection turns into a design that appears to work. A VHDL
                // port has a default, which its object starts with, and keeps it.
                diagnostics.report(childDefinition.language == eir::Language::Vhdl
                                       ? DiagCode::UnconnectedVhdlPort
                                       : DiagCode::UnconnectedPort,
                                   port.location, port.name, result->instanceList[childIndex].path);
                return true;
            }

            const std::uint32_t parentSlot = parent.objectSlots[connection.objectIndex];
            ENZAN_ASSERT(parentSlot != NoSlot, "a parent's objects are allocated before its "
                                               "children are expanded");

            // What the child drives through the port goes where the parent drives the object
            // the connection names for it, so a separate one reaches every level below.
            const std::uint32_t driveSlot = parent.objectDriveSlots[connection.drivenObject()];
            const eir::Object& portObject = childDefinition.objects[port.objectIndex];
            for (const std::uint32_t slotIndex : {parentSlot, driveSlot}) {
                const Slot& parentSlotOf = result->slotList[slotIndex];
                if (portObject.type.bitWidth() != parentSlotOf.type.bitWidth()) {
                    diagnostics.report(DiagCode::PortWidthMismatch, port.location, port.name,
                                       child.definitionName, portObject.type.bitWidth(),
                                       parentSlotOf.type.bitWidth());
                    return false;
                }

                // Equal widths of different encodings, std_logic_vector(7 downto 0) and logic
                // [63:0] say, are a connection between languages that nothing converted: joined,
                // one side would read the other's codes as bits.
                if (portObject.encoding != parentSlotOf.encoding) {
                    diagnostics.report(DiagCode::PortEncodingMismatch, port.location, port.name,
                                       child.definitionName, eir::toString(portObject.encoding),
                                       eir::toString(parentSlotOf.encoding));
                    return false;
                }
            }

            result->instanceList[childIndex].objectSlots[port.objectIndex] = parentSlot;
            result->instanceList[childIndex].objectDriveSlots[port.objectIndex] = driveSlot;
            nameSlot(result->instanceList[childIndex].path + '/'
                         + childDefinition.objects[port.objectIndex].name,
                     parentSlot);
            return true;
        });
    }

    /// Resolves what each of a child's interface ports reaches: an interface instance in the
    /// parent, or whatever the parent's own interface port of that name reaches.
    bool bindInterfaces(std::uint32_t parentIndex, std::uint32_t childIndex,
                        const eir::Instance& child) {
        for (const eir::InterfaceBinding& binding : child.interfaceBindings) {
            std::string target;
            if (binding.target.starts_with('@')) {
                // `@port`, or `@port[2]` for an element of an interface array the parent
                // received through an array port.
                const std::string_view through = std::string_view(binding.target).substr(1);
                const std::size_t index = through.find('[');
                const auto& bound = result->instanceList[parentIndex].interfaces;
                const auto found = bound.find(through.substr(0, index));
                if (found == bound.end()) {
                    diagnostics.report(DiagCode::UnresolvedHierarchicalReference, child.location,
                                       binding.target, result->instanceList[parentIndex].path);
                    return false;
                }
                target = found->second;
                if (index != std::string_view::npos) target += through.substr(index);
            } else {
                target = result->instanceList[parentIndex].path + '/' + binding.target;
            }
            result->instanceList[childIndex].interfaces.insert_or_assign(binding.port, target);
        }
        return true;
    }

    /// Binds every hierarchical reference to the slot of the object it names.
    /// Gives each package whose variables something refers to its one instance, at the root
    /// beside the top level, as `/<package>` (eir::ModuleDefinition::isPackage). A reference to
    /// a package variable is the absolute path `/<package>/<variable>`, a VHDL package's name
    /// there being `<library>.<package>`.
    bool instantiatePackages() {
        std::vector<std::string> packages;
        for (const Instance& instance : result->instanceList) {
            for (const eir::Object& object : design.module(instance.definitionIndex).objects) {
                const std::string_view reference = object.hierarchicalPath;
                if (!reference.starts_with('/')) continue;
                const std::string name(reference.substr(1, reference.find('/', 1) - 1));
                if (std::ranges::find(packages, name) == packages.end()) packages.push_back(name);
            }
        }

        return std::ranges::all_of(packages, [this](const std::string& name) {
            // A package that is missing leaves its references unresolved, which says so.
            const std::optional<std::uint32_t> definition = design.findModuleIndex(name + "::");
            if (!definition.has_value() || rootInstanceOf(*definition)) return true;
            if (std::ranges::find(result->topNames, name) != result->topNames.end()) {
                diagnostics.report(DiagCode::PackageNamedAsTop, design.module(*definition).location,
                                   name, name);
                return false;
            }
            return expand(createInstance("/" + name, name, *definition, Instance::NoParent));
        });
    }

    /// The instance at the root that `definitionIndex` has, if it has one: the top's, or a
    /// package's.
    [[nodiscard]] std::optional<std::uint32_t> rootInstanceOf(std::uint32_t definitionIndex) const {
        for (std::uint32_t index = 0; index < result->instanceList.size(); ++index) {
            const Instance& instance = result->instanceList[index];
            if (instance.parent == Instance::NoParent
                && instance.definitionIndex == definitionIndex)
                return index;
        }
        return std::nullopt;
    }

    /// Gives each definition a call reaches into, and that holds objects, an instance at the
    /// root as a package has, so that the subprograms called there have slots for their
    /// objects. A definition holding none needs no instance: what its subprograms touch is
    /// their parameters and registers.
    ///
    /// The instances' own bodies may call further, so the list is walked as it grows.
    bool instantiateCalledDefinitions() {
        // The list grows as it is walked, which an iterator would neither see nor survive.
        // NOLINTNEXTLINE(modernize-loop-convert)
        for (std::size_t next = 0; next < result->instanceList.size(); ++next) {
            const std::uint32_t definitionIndex = result->instanceList[next].definitionIndex;
            const eir::ModuleDefinition& definition = design.module(definitionIndex);

            const auto instantiateCallees = [&](const eir::Body& body) {
                return std::ranges::all_of(body.calls, [&](const eir::CallSite& call) {
                    if (call.definition.empty()) return true;

                    // A callee that cannot be found is reported when a process is found to
                    // reach it, which is the only case in which it matters.
                    const std::optional<std::uint32_t> callee =
                        design.findModuleIndex(call.definition);
                    if (!callee.has_value() || *callee == definitionIndex) return true;
                    if (design.module(*callee).objects.empty() || rootInstanceOf(*callee))
                        return true;
                    return instantiateAtRoot(*callee);
                });
            };

            for (const eir::Process& process : definition.processes)
                if (!instantiateCallees(process)) return false;
            for (const eir::Subprogram& subprogram : definition.subprograms)
                if (!instantiateCallees(subprogram)) return false;
        }
        return true;
    }

    /// Creates the one instance of `definitionIndex` at the root, named as a reference to a
    /// package's variable names it: a VHDL package with its library, which another may have a
    /// package of the same name.
    bool instantiateAtRoot(std::uint32_t definitionIndex) {
        const eir::ModuleDefinition& definition = design.module(definitionIndex);
        std::string name = definition.sourceName.empty() ? definition.name : definition.sourceName;
        if (definition.isPackage && definition.language == eir::Language::Vhdl)
            name = definition.library + '.' + name;
        if (std::ranges::find(result->topNames, name) != result->topNames.end()) {
            diagnostics.report(DiagCode::PackageNamedAsTop, definition.location, name, name);
            return false;
        }
        return expand(createInstance("/" + name, name, definitionIndex, Instance::NoParent));
    }

    bool bindHierarchicalReferences() {
        bool ok = true;
        for (Instance& instance : result->instanceList) {
            const eir::ModuleDefinition& definition = design.module(instance.definitionIndex);
            for (std::uint32_t objectIndex = 0; objectIndex < definition.objects.size();
                 ++objectIndex) {
                const std::string& reference = definition.objects[objectIndex].hierarchicalPath;
                if (reference.empty()) continue;

                // `@port/` starts from the interface that port reaches, and each leading `../`
                // climbs one instance from the one holding the reference.
                std::string base = instance.path;
                std::string_view rest = reference;
                if (rest.starts_with('/')) {
                    // An absolute path, to a package's variable or into another top level: from
                    // the root.
                    const std::size_t slash = rest.find('/', 1);
                    base = std::string(rest.substr(0, slash));
                    rest = slash == std::string_view::npos ? std::string_view()
                                                           : rest.substr(slash + 1);
                } else if (rest.starts_with('@')) {
                    // The port's name runs to an index, `@in[2]/data`, or to the member.
                    const std::size_t slash = rest.find('/');
                    const std::string_view through = rest.substr(1, slash - 1);
                    const std::size_t index = through.find('[');
                    const auto found = instance.interfaces.find(through.substr(0, index));
                    base = found != instance.interfaces.end() ? found->second : std::string();
                    if (!base.empty() && index != std::string_view::npos)
                        base += through.substr(index);
                    rest = slash == std::string_view::npos ? std::string_view()
                                                           : rest.substr(slash + 1);
                }
                while (rest.starts_with("../")) {
                    rest.remove_prefix(3);
                    const std::size_t slash = base.rfind('/');
                    base = slash == 0 || slash == std::string::npos ? std::string()
                                                                    : base.substr(0, slash);
                }
                const std::string path = base + '/' + std::string(rest);

                const auto found = result->slotsByPath.find(path);
                if (base.empty() || found == result->slotsByPath.end()) {
                    diagnostics.report(DiagCode::UnresolvedHierarchicalReference,
                                       definition.objects[objectIndex].location, reference,
                                       instance.path);
                    ok = false;
                    continue;
                }
                instance.objectSlots[objectIndex] = found->second;
                instance.objectDriveSlots[objectIndex] = found->second;
            }
        }
        return ok;
    }

    void collectProcesses() {
        for (std::uint32_t instanceIndex = 0; instanceIndex < result->instanceList.size();
             ++instanceIndex) {
            const eir::ModuleDefinition& definition =
                design.module(result->instanceList[instanceIndex].definitionIndex);
            for (std::uint32_t processIndex = 0; processIndex < definition.processes.size();
                 ++processIndex) {
                result->processList.push_back(
                    ProcessInstance{.instanceIndex = instanceIndex, .processIndex = processIndex});
            }
        }
    }

    /// Binds every call a process can reach to a subprogram instance, and records what each
    /// process's callees read and write.
    ///
    /// A subprogram of the caller's own definition runs on the caller's instance; one of
    /// another definition runs on that definition's instance at the root, or on none when it
    /// holds no objects. One binding is made once however many calls reach it, which is also
    /// what makes a recursive call terminate here: it reaches a binding that already exists.
    bool bindCalls() {
        for (std::uint32_t processIndex = 0; processIndex < result->processList.size();
             ++processIndex) {
            const ProcessInstance& processInstance = result->processList[processIndex];
            const std::uint32_t instanceIndex = processInstance.instanceIndex;
            const std::uint32_t definitionIndex =
                result->instanceList[instanceIndex].definitionIndex;
            std::vector<std::uint32_t> calls;
            for (const eir::CallSite& call : processOf(processInstance).calls)
                calls.push_back(
                    bindCall(definitionIndex, instanceIndex, call, describeProcess(processIndex)));
            result->processList[processIndex].calls = std::move(calls);
        }
        bindPendingCalls();

        if (bindingsResolved) collectCalleeSets();
        return bindingsResolved;
    }

    /// Binds what `call` calls from the definition `callerDefinition`, bound to `callerInstance`,
    /// and returns the binding's index, or `NoInstance` having reported why there is none.
    std::uint32_t bindCall(std::uint32_t callerDefinition, std::uint32_t callerInstance,
                           const eir::CallSite& call, const std::string& caller) {
        std::uint32_t calleeDefinition = callerDefinition;
        if (!call.definition.empty()) {
            std::vector<std::string_view> ambiguity;
            const std::optional<std::uint32_t> found =
                design.findModuleIndex(call.definition, &ambiguity);
            if (!found.has_value()) {
                if (ambiguity.empty()) {
                    diagnostics.report(DiagCode::UnresolvedSubprogram, call.location, caller,
                                       call.subprogram, call.definition);
                } else {
                    diagnostics.report(DiagCode::AmbiguousModule, call.location, call.definition,
                                       quotedNames(ambiguity), call.definition);
                }
                bindingsResolved = false;
                return SubprogramInstance::NoInstance;
            }
            calleeDefinition = *found;
        }

        const eir::ModuleDefinition& definition = design.module(calleeDefinition);
        const std::optional<std::uint32_t> subprogramIndex =
            definition.findSubprogram(call.subprogram);
        if (!subprogramIndex.has_value()) {
            diagnostics.report(DiagCode::UnresolvedSubprogram, call.location, caller,
                               call.subprogram, definition.name);
            bindingsResolved = false;
            return SubprogramInstance::NoInstance;
        }

        const std::uint32_t instance =
            calleeDefinition == callerDefinition
                ? callerInstance
                : rootInstanceOf(calleeDefinition).value_or(SubprogramInstance::NoInstance);
        const std::array<std::uint32_t, 3> key{calleeDefinition, *subprogramIndex, instance};
        if (const auto existing = boundSubprograms.find(key); existing != boundSubprograms.end())
            return existing->second;

        const auto index = static_cast<std::uint32_t>(result->subprogramList.size());
        result->subprogramList.push_back(SubprogramInstance{.definitionIndex = calleeDefinition,
                                                            .subprogramIndex = *subprogramIndex,
                                                            .instanceIndex = instance,
                                                            .calls = {}});
        boundSubprograms.emplace(key, index);
        pendingBindings.push_back(index);
        return index;
    }

    /// Binds the calls of each binding made since this last ran, and of each those make.
    void bindPendingCalls() {
        // `pendingBindings` and `subprogramList` grow meanwhile, so they are indexed rather
        // than iterated.
        for (; nextPending < pendingBindings.size(); ++nextPending) {
            const std::uint32_t index = pendingBindings[nextPending];
            const SubprogramInstance subprogramInstance = result->subprogramList[index];
            const eir::ModuleDefinition& definition =
                design.module(subprogramInstance.definitionIndex);
            const eir::Subprogram& subprogram =
                definition.subprograms[subprogramInstance.subprogramIndex];
            const std::string caller =
                std::format("subprogram '{}' of '{}'", subprogram.name, definition.name);

            std::vector<std::uint32_t> calls;
            calls.reserve(subprogram.calls.size());
            for (const eir::CallSite& call : subprogram.calls)
                calls.push_back(bindCall(subprogramInstance.definitionIndex,
                                         subprogramInstance.instanceIndex, call, caller));
            result->subprogramList[index].calls = std::move(calls);
        }
    }

    /// Binds each VHDL resolution function whose translation is known, as a call from nowhere
    /// is: the kernel calls it, not a process.
    bool bindResolutions() {
        for (ResolutionCall& call : result->resolutionList) {
            if (!call.answered()) continue;
            const eir::CallSite site{.definition = call.definition,
                                     .subprogram = call.subprogram,
                                     .arguments = {},
                                     .result = {},
                                     .location = {}};
            call.subprogramInstance =
                bindCall(NoDefinition, SubprogramInstance::NoInstance, site,
                         std::format("the resolution function {}", call.function));
        }
        bindPendingCalls();
        return bindingsResolved;
    }

    /// Records, for each process, the slots its callees read and the bits they write, through
    /// any depth of calls, and which subprogram writes each, for the check in `checkDrivers`.
    void collectCalleeSets() {
        calleeWriters.assign(result->processList.size(), {});

        for (std::uint32_t processIndex = 0; processIndex < result->processList.size();
             ++processIndex) {
            ProcessInstance& processInstance = result->processList[processIndex];

            std::vector<bool> visited(result->subprogramList.size(), false);
            std::vector<std::uint32_t> toVisit = processInstance.calls;
            while (!toVisit.empty()) {
                const std::uint32_t index = toVisit.back();
                toVisit.pop_back();
                if (index == SubprogramInstance::NoInstance || visited[index]) continue;
                visited[index] = true;

                const SubprogramInstance& subprogramInstance = result->subprogramList[index];
                toVisit.insert(toVisit.end(), subprogramInstance.calls.begin(),
                               subprogramInstance.calls.end());
                if (subprogramInstance.instanceIndex == SubprogramInstance::NoInstance) continue;

                const eir::Subprogram& subprogram =
                    design.module(subprogramInstance.definitionIndex)
                        .subprograms[subprogramInstance.subprogramIndex];
                const Instance& owner = result->instanceList[subprogramInstance.instanceIndex];

                for (const std::uint32_t objectIndex : subprogram.readSet)
                    processInstance.calleeReads.push_back(owner.objectSlots[objectIndex]);
                for (const eir::WriteExtent& extent : subprogram.writeSet) {
                    const SlotRange range{.slot = owner.objectDriveSlots[extent.objectIndex],
                                          .lowBit = extent.lowBit,
                                          .width = extent.width};
                    processInstance.calleeWrites.push_back(range);
                    calleeWriters[processIndex].emplace_back(range, index);
                }
            }

            std::ranges::sort(processInstance.calleeReads);
            processInstance.calleeReads.erase(
                std::ranges::unique(processInstance.calleeReads).begin(),
                processInstance.calleeReads.end());
            normaliseRanges(processInstance.calleeWrites);
        }
    }

    /// Orders ranges by slot and bit, and merges those of one slot that overlap or touch, as
    /// `eir::normaliseWriteSet` does a write set.
    static void normaliseRanges(std::vector<SlotRange>& ranges) {
        std::ranges::sort(ranges, [](const SlotRange& left, const SlotRange& right) {
            if (left.slot != right.slot) return left.slot < right.slot;
            return left.lowBit < right.lowBit;
        });
        std::vector<SlotRange> merged;
        for (const SlotRange& range : ranges) {
            if (!merged.empty() && merged.back().slot == range.slot
                && range.lowBit <= merged.back().endBit()) {
                SlotRange& last = merged.back();
                last.width = std::max(last.endBit(), range.endBit()) - last.lowBit;
                continue;
            }
            merged.push_back(range);
        }
        ranges = std::move(merged);
    }

    /// Reports the first write a process's callees make into a bit something drives, and
    /// returns false if there was one.
    ///
    /// A subprogram's stores are immediate and go to no driver, so one landing on a resolved
    /// signal would bypass its resolution, and one on a variable that a continuous assignment
    /// drives is the procedural write beside a continuous driver that `MixedDriverKinds` refuses
    /// of a process.
    bool checkCalleeWrites(const std::vector<std::vector<DriverRange>>& rangesBySlot,
                           const std::vector<bool>& resolved) {
        for (std::uint32_t processIndex = 0; processIndex < calleeWriters.size(); ++processIndex) {
            for (const auto& [range, subprogramIndex] : calleeWriters[processIndex]) {
                const auto driver = std::ranges::find_if(
                    rangesBySlot[range.slot], [&range](const DriverRange& candidate) {
                        return candidate.continuous && candidate.lowBit < range.endBit()
                               && range.lowBit < candidate.endBit();
                    });
                if (driver == rangesBySlot[range.slot].end() && !resolved[range.slot]) continue;

                const Slot& slot = result->slotList[range.slot];
                const SubprogramInstance& subprogramInstance =
                    result->subprogramList[subprogramIndex];
                const eir::Subprogram& subprogram =
                    design.module(subprogramInstance.definitionIndex)
                        .subprograms[subprogramInstance.subprogramIndex];
                const std::string drivenBy = driver != rangesBySlot[range.slot].end()
                                                 ? describeProcess(driver->process)
                                                 : std::string("its drivers");
                diagnostics.report(DiagCode::SubprogramWritesDrivenSignal, subprogram.location,
                                   slot.path,
                                   describeBits(range.lowBit, range.endBit(), slot.type.bitWidth()),
                                   subprogram.name, describeProcess(processIndex), drivenBy);
                return false;
            }
        }
        return true;
    }

    /// Finds bits with more than one driver, reports those the language does not allow, and
    /// builds the drivers and segments of the signals that resolve.
    ///
    /// Overlap is what counts, not sharing a signal: `N` instances each driving one bit of an
    /// array are `N` drivers of disjoint ranges and no conflict at all. Several procedural
    /// writers of one bit are legal too — `initial clk = 0;` beside `always #5 clk = ~clk;`
    /// is in almost every testbench — and the last write wins. What is refused is a bit of a
    /// variable or a `uwire` with two continuous drivers, or with a continuous driver and a
    /// procedural writer. Overlapping drivers of any other net are legal and resolved.
    ///
    /// One diagnostic per slot, for the overlap at its lowest bit: the first conflict names
    /// the signal and both drivers, and a list of every pair on a wide bus would bury it.
    bool checkDrivers() {
        std::vector<std::vector<DriverRange>> rangesBySlot(result->slotList.size());
        std::vector<bool> overridden(result->slotList.size(), false);

        for (std::uint32_t processIndex = 0; processIndex < result->processList.size();
             ++processIndex) {
            const ProcessInstance& processInstance = result->processList[processIndex];
            const Instance& instance = result->instanceList[processInstance.instanceIndex];
            const eir::Process& process = processOf(processInstance);
            const std::vector<eir::Object>& objects =
                design.module(instance.definitionIndex).objects;
            const bool continuous =
                process.kind == eir::ProcessKind::ContinuousAssign || process.drivesSignals;

            for (const std::uint32_t objectIndex : process.overrideSet)
                overridden[instance.objectSlots[objectIndex]] = true;

            // A subroutine's static variable is written by every call of it, and a call inlined
            // into a continuous assignment no more drives it than one in an `always` does.
            for (const eir::WriteExtent& extent : process.writeSet) {
                rangesBySlot[instance.objectDriveSlots[extent.objectIndex]].push_back(DriverRange{
                    .lowBit = extent.lowBit,
                    .width = extent.width,
                    .process = processIndex,
                    .continuous = continuous && !objects[extent.objectIndex].subroutineStatic});
            }
        }

        bool ok = true;
        std::vector<bool> resolved(rangesBySlot.size(), false);
        for (std::uint32_t slotIndex = 0; slotIndex < rangesBySlot.size(); ++slotIndex) {
            std::vector<DriverRange>& ranges = rangesBySlot[slotIndex];

            // Stable, so that ranges starting at one bit keep process order and the pair a
            // diagnostic names is the same on every run.
            std::ranges::stable_sort(ranges, {}, &DriverRange::lowBit);
            if (!checkSlotDrivers(slotIndex, ranges)) {
                ok = false;
                continue;
            }
            // What an override releases goes back to what its drivers drive, so they keep it.
            resolved[slotIndex] =
                resolves(slotIndex, ranges)
                || (overridden[slotIndex] && std::ranges::any_of(ranges, &DriverRange::continuous));
            recordDrivenBits(slotIndex, ranges);
        }
        if (!ok || !checkCalleeWrites(rangesBySlot, resolved)) return false;

        return buildDrivers(resolved);
    }

    /// The function applying to a bit of a slot, or null for an unresolved bit.
    [[nodiscard]] static const eir::Resolution* resolutionAt(const Slot& slot, std::uint32_t bit) {
        if (slot.resolution.resolved()) return &slot.resolution;
        auto found =
            std::ranges::upper_bound(slot.resolutionRanges, bit, {}, &eir::ResolutionRange::lowBit);
        if (found == slot.resolutionRanges.begin()) return nullptr;
        --found;
        return bit < found->endBit() ? &found->resolution : nullptr;
    }

    /// True when every bit in the overlap is resolved.
    [[nodiscard]] static bool resolvedThroughout(const Slot& slot, std::uint32_t low,
                                                 std::uint32_t end) {
        if (slot.resolution.resolved()) return true;
        for (const eir::ResolutionRange& range : slot.resolutionRanges) {
            if (range.endBit() <= low) continue;
            if (range.lowBit > low) return false;
            low = std::min(end, range.endBit());
            if (low == end) return true;
        }
        return false;
    }

    /// Reports the first conflicting overlap among `ranges`, which are ordered by low bit,
    /// and returns false if there was one.
    bool checkSlotDrivers(std::uint32_t slotIndex, const std::vector<DriverRange>& ranges) {
        const Slot& slot = result->slotList[slotIndex];
        // A VHDL resolution function is given each driver's whole value of what it resolves, so a
        // process driving part of a composite one would give it a value no process assigned.
        const auto checkAligned = [&](std::uint32_t low, std::uint32_t end,
                                      const eir::Resolution& resolution) {
            const std::uint32_t element = resolution.elementBits;
            if (!resolution.resolved() || element == 0) return true;
            return std::ranges::all_of(ranges, [&](const DriverRange& range) {
                const std::uint32_t start = std::max(low, range.lowBit);
                const std::uint32_t finish = std::min(end, range.endBit());
                if (!range.continuous || start >= finish
                    || ((start - low) % element == 0 && (finish - start) % element == 0))
                    return true;
                diagnostics.report(
                    DiagCode::NotYetImplemented,
                    processOf(result->processList[range.process]).location,
                    std::format("driving {} of '{}', whose resolution function resolves {} bits at "
                                "a time, by {}",
                                describeBits(range.lowBit, range.endBit(), slot.type.bitWidth()),
                                slot.path, element, describeProcess(range.process)));
                return false;
            });
        };
        if (!checkAligned(0, slot.type.bitWidth(), slot.resolution)) return false;
        for (const eir::ResolutionRange& range : slot.resolutionRanges)
            if (!checkAligned(range.lowBit, range.endBit(), range.resolution)) return false;

        for (std::size_t later = 1; later < ranges.size(); ++later) {
            for (std::size_t earlier = 0; earlier < later; ++earlier) {
                const DriverRange& first = ranges[earlier];
                const DriverRange& second = ranges[later];
                if (first.endBit() <= second.lowBit) continue;
                if (!first.continuous && !second.continuous) continue;
                const std::uint32_t overlapEnd = std::min(first.endBit(), second.endBit());
                if (first.continuous && second.continuous && slot.netKind != eir::NetKind::UWire
                    && (slot.kind == eir::ObjectKind::Net
                        || resolvedThroughout(slot, second.lowBit, overlapEnd)))
                    continue;

                const std::string bits = describeBits(
                    second.lowBit, std::min(first.endBit(), second.endBit()), slot.type.bitWidth());
                const eir::Process& secondProcess = processOf(result->processList[second.process]);

                if (first.continuous != second.continuous) {
                    const DriverRange& driver = first.continuous ? first : second;
                    const DriverRange& writer = first.continuous ? second : first;
                    diagnostics.report(DiagCode::MixedDriverKinds, secondProcess.location,
                                       slot.path, bits, describeProcess(driver.process),
                                       describeProcess(writer.process));
                } else {
                    const std::string_view kind =
                        slot.kind == eir::ObjectKind::Variable ? "variable" : "uwire net";
                    diagnostics.report(DiagCode::MultipleContinuousDrivers, secondProcess.location,
                                       kind, slot.path, bits, describeProcess(first.process),
                                       describeProcess(second.process), kind);
                }
                return false;
            }
        }
        return true;
    }

    /// Records which bits of a net some process writes: a continuous assignment, or a procedural
    /// block through an output port's variable, which the port makes one slot with the net.
    void recordDrivenBits(std::uint32_t slotIndex, const std::vector<DriverRange>& ranges) {
        Slot& slot = result->slotList[slotIndex];
        if (slot.kind != eir::ObjectKind::Net) return;
        for (const DriverRange& range : ranges) {
            slot.drivenBits.push_back(
                eir::WriteExtent{.objectIndex = 0, .lowBit = range.lowBit, .width = range.width});
        }
        eir::normaliseWriteSet(slot.drivenBits);
    }

    /// True when a slot's drivers have to be resolved rather than written straight into it: a
    /// net with a bit driven twice, or a pulled or supply net with any driver at all, since a
    /// `tri0` driven to `z` reads 0.
    [[nodiscard]] bool resolves(std::uint32_t slotIndex,
                                const std::vector<DriverRange>& ranges) const {
        const Slot& slot = result->slotList[slotIndex];

        // A VHDL resolved signal resolves its drivers' values with its function however many
        // there are, since a user's function need not return a lone driver's value; one proven
        // to return it is bypassed where no bit has two drivers.
        if (slot.resolution.resolved() && !slot.resolution.loneDriverIdentity)
            return std::ranges::any_of(ranges, &DriverRange::continuous);
        for (const eir::ResolutionRange& resolved : slot.resolutionRanges) {
            if (resolved.placeholder || resolved.resolution.loneDriverIdentity) continue;
            if (std::ranges::any_of(ranges, [&resolved](const DriverRange& range) {
                    return range.continuous && range.lowBit < resolved.endBit()
                           && resolved.lowBit < range.endBit();
                }))
                return true;
        }
        if (slot.kind != eir::ObjectKind::Net && !slot.resolution.resolved()
            && slot.resolutionRanges.empty())
            return false;

        std::uint32_t reached = 0;
        bool anyDriver = false;
        for (const DriverRange& range : ranges) {
            if (!range.continuous) continue;
            if (anyDriver && range.lowBit < reached) return true;
            reached = std::max(reached, range.endBit());
            anyDriver = true;
        }
        return anyDriver && eir::resolvesSingleDrivers(slot.netKind);
    }

    /// Gives every continuous write of a resolved slot a driver with its own value in the
    /// arena, and splits each resolved slot into segments.
    ///
    /// Drivers are made in process order, and within a process in write-set order, so that a
    /// process's drivers through one object are contiguous: that run is what a store is routed to.
    /// False, having reported, when drivers of one segment have strengths the classes merge.
    bool buildDrivers(const std::vector<bool>& resolved) {
        std::vector<std::vector<std::uint32_t>> driversBySlot(result->slotList.size());

        for (std::uint32_t processIndex = 0; processIndex < result->processList.size();
             ++processIndex) {
            const ProcessInstance& processInstance = result->processList[processIndex];
            const eir::Process& process = processOf(processInstance);
            if (process.kind != eir::ProcessKind::ContinuousAssign && !process.drivesSignals)
                continue;

            const Instance& instance = result->instanceList[processInstance.instanceIndex];
            for (const eir::WriteExtent& extent : process.writeSet) {
                const std::uint32_t slotIndex = instance.objectDriveSlots[extent.objectIndex];
                if (!resolved[slotIndex]) continue;

                driversBySlot[slotIndex].push_back(
                    static_cast<std::uint32_t>(result->driverList.size()));
                result->driverList.push_back(Driver{.slot = slotIndex,
                                                    .lowBit = extent.lowBit,
                                                    .width = extent.width,
                                                    .process = processIndex,
                                                    .objectIndex = extent.objectIndex,
                                                    .wordOffset = result->arenaSize,
                                                    .strength = process.strength});
                result->arenaSize += eir::storageWordsFor(extent.width);
                result->widestDriverBits = std::max(result->widestDriverBits, extent.width);
            }
        }

        bool ok = true;
        for (std::uint32_t slotIndex = 0; slotIndex < driversBySlot.size(); ++slotIndex) {
            if (!driversBySlot[slotIndex].empty())
                ok = buildSegments(slotIndex, driversBySlot[slotIndex]) && ok;
        }
        return ok;
    }

    /// Reports two of `covering`, the drivers of one segment, or one and the net's own pull, whose
    /// strengths the standard orders and one class holds: pull and weak, or supply and strong on a
    /// net of no supply kind. Resolved as equals they would give X where the standard has a winner.
    bool checkStrengths(const Segment& segment, const std::vector<std::uint32_t>& covering) {
        const Slot& slot = result->slotList[segment.slot];
        const auto levelName = [](eir::Strength strength) {
            switch (strength) {
            case eir::Strength::Supply: return "supply";
            case eir::Strength::Strong: return "strong";
            case eir::Strength::Pull: return "pull";
            case eir::Strength::Weak: return "weak";
            }
            return "strong";
        };

        // Each source of the segment's value and the levels it drives at; the net's own pull is
        // one, as a `tri0` or `tri1` drives its bits at pull where nothing else does.
        struct Source {
            std::string name;
            eir::Strength zero;
            eir::Strength one;
            SourceLocation location;
        };

        std::vector<Source> sources;
        if (segment.netKind == eir::NetKind::Tri0 || segment.netKind == eir::NetKind::Tri1)
            sources.push_back({std::format("the {}'s own pull",
                                           segment.netKind == eir::NetKind::Tri0 ? "tri0" : "tri1"),
                               eir::Strength::Pull, eir::Strength::Pull, SourceLocation()});
        for (const std::uint32_t driverIndex : covering) {
            const Driver& driver = result->driverList[driverIndex];
            sources.push_back({describeProcess(driver.process), driver.strength.zero,
                               driver.strength.one,
                               processOf(result->processList[driver.process]).location});
        }
        const bool supplyNet =
            segment.netKind == eir::NetKind::Supply0 || segment.netKind == eir::NetKind::Supply1;
        // A supply net holds its value against everything weaker, and a supply driver would
        // contend with it as an equal, which the net's constant value does not.
        if (supplyNet) {
            for (const std::uint32_t driverIndex : covering) {
                const Driver& driver = result->driverList[driverIndex];
                if (driver.strength.zero != eir::Strength::Supply
                    && driver.strength.one != eir::Strength::Supply)
                    continue;
                diagnostics.report(
                    DiagCode::NotYetImplemented,
                    processOf(result->processList[driver.process]).location,
                    std::format("driving the supply net '{}' at supply strength, by {},", slot.path,
                                describeProcess(driver.process)));
                return false;
            }
        }
        const auto clash = [supplyNet](eir::Strength left, eir::Strength right) {
            const auto pair = [&](eir::Strength a, eir::Strength b) {
                return (left == a && right == b) || (left == b && right == a);
            };
            return pair(eir::Strength::Pull, eir::Strength::Weak)
                   || (!supplyNet && pair(eir::Strength::Supply, eir::Strength::Strong));
        };
        for (std::size_t later = 1; later < sources.size(); ++later) {
            for (std::size_t earlier = 0; earlier < later; ++earlier) {
                for (const eir::Strength left : {sources[earlier].zero, sources[earlier].one}) {
                    for (const eir::Strength right : {sources[later].zero, sources[later].one}) {
                        if (!clash(left, right)) continue;
                        diagnostics.report(
                            DiagCode::StrengthsIndistinguishable, sources[later].location,
                            describeBits(segment.lowBit, segment.lowBit + segment.width,
                                         slot.type.bitWidth()),
                            slot.path, sources[earlier].name, levelName(left), sources[later].name,
                            levelName(right));
                        return false;
                    }
                }
            }
        }
        return true;
    }

    /// The index of the resolution call for `resolution`'s function with `drivers` drivers, made
    /// the first time it is needed; `NoResolution` for a net, which resolves with its table.
    std::uint32_t resolutionFor(const eir::Resolution& resolution, std::uint32_t drivers) {
        // A lone driver of a function proven to return its value is copied, as a net's is.
        if (!resolution.resolved() || (drivers == 1 && resolution.loneDriverIdentity))
            return Segment::NoResolution;
        const auto key = std::pair(resolution.function, drivers);
        if (const auto known = resolutionIndex.find(key); known != resolutionIndex.end())
            return known->second;
        const auto index = static_cast<std::uint32_t>(result->resolutionList.size());
        ResolutionCall call{.function = resolution.function,
                            .drivers = drivers,
                            .elementBits = resolution.elementBits,
                            .definition = {},
                            .subprogram = {}};
        if (const auto answer = knownResolutions.find(key); answer != knownResolutions.end()) {
            call.definition = answer->second.first;
            call.subprogram = answer->second.second;
        }
        result->resolutionList.push_back(std::move(call));
        resolutionIndex.emplace(key, index);
        return index;
    }

    /// Splits a resolved slot into maximal runs of bits with one set of drivers, and tells each
    /// driver which of them it covers.
    ///
    /// A bit no driver covers belongs to no segment: nothing ever writes it, so it keeps the
    /// undriven value it started with. False, having reported, when `checkStrengths` refuses one.
    bool buildSegments(std::uint32_t slotIndex, const std::vector<std::uint32_t>& drivers) {
        std::vector<std::uint32_t> boundaries;
        for (const std::uint32_t driverIndex : drivers) {
            boundaries.push_back(result->driverList[driverIndex].lowBit);
            boundaries.push_back(result->driverList[driverIndex].endBit());
        }
        const Slot& slot = result->slotList[slotIndex];
        for (const eir::ResolutionRange& range : slot.resolutionRanges) {
            boundaries.push_back(range.lowBit);
            boundaries.push_back(range.endBit());
        }
        std::ranges::sort(boundaries);
        boundaries.erase(std::ranges::unique(boundaries).begin(), boundaries.end());

        const auto firstSegment = static_cast<std::uint32_t>(result->segmentList.size());
        std::vector<std::uint32_t> previousSet;
        const eir::Resolution* previousResolution = nullptr;
        for (std::size_t index = 0; index + 1 < boundaries.size(); ++index) {
            const std::uint32_t low = boundaries[index];
            const std::uint32_t end = boundaries[index + 1];

            std::vector<std::uint32_t> covering;
            for (const std::uint32_t driverIndex : drivers) {
                const Driver& driver = result->driverList[driverIndex];
                if (driver.lowBit <= low && end <= driver.endBit()) covering.push_back(driverIndex);
            }
            if (covering.empty()) {
                previousSet.clear();
                previousResolution = nullptr;
                continue;
            }

            const eir::Resolution* resolution = resolutionAt(slot, low);
            if (covering == previousSet && resolution == previousResolution) {
                result->segmentList.back().width += end - low;
                continue;
            }

            result->segmentList.push_back(Segment{
                .slot = slotIndex,
                .lowBit = low,
                .width = end - low,
                .firstDriver = static_cast<std::uint32_t>(result->segmentDriverList.size()),
                .driverCount = static_cast<std::uint32_t>(covering.size()),
                .netKind = result->slotList[slotIndex].netKind,
                .resolution =
                    resolution != nullptr
                        ? resolutionFor(*resolution, static_cast<std::uint32_t>(covering.size()))
                        : Segment::NoResolution,
                .weak = std::ranges::any_of(covering, [this](std::uint32_t driverIndex) {
                    return result->driverList[driverIndex].strength.anyWeak();
                })});
            if (!checkStrengths(result->segmentList.back(), covering)) return false;
            result->segmentDriverList.insert(result->segmentDriverList.end(), covering.begin(),
                                             covering.end());
            previousSet = std::move(covering);
            previousResolution = resolution;
        }

        for (const std::uint32_t driverIndex : drivers) {
            Driver& driver = result->driverList[driverIndex];
            for (auto segment = firstSegment; segment < result->segmentList.size(); ++segment) {
                const Segment& candidate = result->segmentList[segment];
                if (candidate.lowBit + candidate.width <= driver.lowBit) continue;
                if (candidate.lowBit >= driver.endBit()) break;
                if (driver.segmentCount == 0) driver.firstSegment = segment;
                ++driver.segmentCount;
            }
        }
        return true;
    }

    [[nodiscard]] const eir::Process& processOf(const ProcessInstance& processInstance) const {
        const Instance& instance = result->instanceList[processInstance.instanceIndex];
        return design.module(instance.definitionIndex).processes[processInstance.processIndex];
    }

    /// A process as a diagnostic names it: what it is and where, and the instance it runs in,
    /// since every instance of a module shares the one written in its source.
    [[nodiscard]] std::string describeProcess(std::uint32_t processIndex) const {
        const ProcessInstance& processInstance = result->processList[processIndex];
        return std::format("{} in {}", processOf(processInstance).name,
                           result->instanceList[processInstance.instanceIndex].path);
    }

    static constexpr std::uint32_t NoSlot = 0xFFFF'FFFFU;

    const eir::Design& design;
    DiagnosticEngine& diagnostics;
    std::unique_ptr<ElaboratedDesign> result;

    /// Each resolution call made so far, by its function and its number of drivers, and where
    /// the functions already translated are.
    std::map<std::pair<std::string, std::uint32_t>, std::uint32_t> resolutionIndex;
    const ResolutionAnswers& knownResolutions;

    /// The bindings made so far, by definition, subprogram and instance; those whose own calls
    /// are still to be bound, from `nextPending` on; and whether every call found its callee.
    std::map<std::array<std::uint32_t, 3>, std::uint32_t> boundSubprograms;
    std::vector<std::uint32_t> pendingBindings;
    std::size_t nextPending = 0;
    bool bindingsResolved = true;

    /// A caller in no definition, as the kernel is when it calls a resolution function.
    static constexpr std::uint32_t NoDefinition = 0xFFFF'FFFFU;

    /// Definitions on the current path from the top, for recursion detection. An
    /// ordered set, so that the diagnostic it feeds is reproducible.
    std::set<std::uint32_t> activeDefinitions;

    /// For each process, every range its callees write and the subprogram instance writing it,
    /// kept for the diagnostic `checkCalleeWrites` gives.
    std::vector<std::vector<std::pair<SlotRange, std::uint32_t>>> calleeWriters;
};

Elaborator::Elaborator(const eir::Design& analysedDesign, DiagnosticEngine& engine) noexcept
    : design(analysedDesign), diagnostics(engine) {}

std::unique_ptr<ElaboratedDesign> Elaborator::elaborate(std::string_view topModuleName,
                                                        const ResolutionAnswers& resolutions) {
    const std::vector<std::string> tops =
        topModuleName.empty() ? std::vector<std::string>{}
                              : std::vector<std::string>{std::string(topModuleName)};
    return elaborate(std::span<const std::string>(tops), resolutions);
}

std::unique_ptr<ElaboratedDesign> Elaborator::elaborate(std::span<const std::string> topModuleNames,
                                                        const ResolutionAnswers& resolutions) {
    Builder builder(design, diagnostics, resolutions);
    return builder.run(topModuleNames);
}

} // namespace enzan::elab

// SPDX-License-Identifier: GPL-3.0-or-later

#include "runtime/Image.h"

#include "common/Assert.h"
#include "common/Diagnostics.h"
#include "eir/BitOps.h"
#include "eir/Module.h"
#include "eir/Process.h"
#include "elab/Boundary.h"

#include <algorithm>
#include <bit>
#include <format>
#include <optional>
#include <vector>

namespace enzan::runtime {

Image::Image(const eir::Design& analysedDesign, const elab::ElaboratedDesign& elaboratedDesign,
             const codegen::CompiledDesign& compiledDesign)
    : design(&analysedDesign), elaborated(&elaboratedDesign), compiled(&compiledDesign) {
    arenaSize = elaboratedDesign.arenaWords();
    buildSignals();
    buildInstanceTables();
    buildProcesses();
    buildSubprograms();
    measureCallStack();
}

void Image::buildSignals() {
    signalList.reserve(elaborated->slots().size());
    for (const elab::Slot& slot : elaborated->slots()) {
        signalList.push_back(Signal{.wordOffset = slot.wordOffset,
                                    .bitWidth = slot.type.bitWidth(),
                                    .path = slot.path,
                                    .encoding = slot.encoding,
                                    .subscribers = {}});
    }
}

void Image::buildInstanceTables() {
    instanceObjectOffsets.resize(elaborated->instances().size());
    instanceObjectSignals.resize(elaborated->instances().size());
    instanceWriteSignals.resize(elaborated->instances().size());

    for (std::size_t instanceIndex = 0; instanceIndex < elaborated->instances().size();
         ++instanceIndex) {
        const elab::Instance& instance = elaborated->instances()[instanceIndex];
        std::vector<std::uint32_t>& offsets = instanceObjectOffsets[instanceIndex];
        std::vector<std::uint32_t>& signals = instanceObjectSignals[instanceIndex];

        offsets.reserve(instance.objectSlots.size());
        signals.reserve(instance.objectSlots.size());
        for (const std::uint32_t slotIndex : instance.objectSlots) {
            offsets.push_back(elaborated->slots()[slotIndex].wordOffset);
            signals.push_back(slotIndex);
        }
        instanceWriteSignals[instanceIndex] = instance.objectDriveSlots;
    }
}

void Image::buildProcesses() {
    processList.reserve(elaborated->processes().size());
    partCopyList.reserve(elaborated->processes().size());
    processWriteRoutes.resize(elaborated->processes().size());

    // Drivers are ordered by process, then object, so one pass hands each process its runs.
    const std::span<const elab::Driver> drivers = elaborated->drivers();
    std::size_t nextDriver = 0;

    for (const elab::ProcessInstance& processInstance : elaborated->processes()) {
        const elab::Instance& instance = elaborated->instances()[processInstance.instanceIndex];
        const std::uint32_t bodyIndex =
            compiled->bodyIndex(instance.definitionIndex, processInstance.processIndex);
        ENZAN_ALWAYS_ASSERT(bodyIndex != codegen::CompiledDesign::NotCompiled,
                            "every elaborated process must have a compiled body");

        const codegen::CompiledBody& body = compiled->body(bodyIndex);

        ProcessState state;
        state.bodyIndex = bodyIndex;
        state.instanceIndex = processInstance.instanceIndex;
        state.frameOffset = frameSize;
        state.objectOffsets = instanceObjectOffsets[processInstance.instanceIndex];
        state.objectSignals = instanceObjectSignals[processInstance.instanceIndex];
        state.writeSignals = instanceWriteSignals[processInstance.instanceIndex];
        state.calls = processInstance.calls;
        state.name = std::format("{} {}", instance.path, body.name);
        frameSize += body.frameWords;

        const auto processIndex = static_cast<std::uint32_t>(processList.size());

        std::vector<WriteRoute>& routes = processWriteRoutes[processIndex];
        for (const std::uint32_t objectIndex : eir::writtenObjects(body.writeSet)) {
            WriteRoute route{.firstDriver = static_cast<std::uint32_t>(nextDriver),
                             .driverCount = 0};
            while (nextDriver < drivers.size() && drivers[nextDriver].process == processIndex
                   && drivers[nextDriver].objectIndex == objectIndex) {
                ++route.driverCount;
                ++nextDriver;
            }
            routes.push_back(route);
        }
        ENZAN_ALWAYS_ASSERT(nextDriver == drivers.size()
                                || drivers[nextDriver].process != processIndex,
                            "every driver of a process is reached through one of its routes");
        state.writeRoutes = routes;

        // Static sensitivity. An explicit list is used as written; a process whose
        // triggering is implicit — `always_comb`, `always_latch`, a continuous
        // assignment, an override's value — is subscribed to everything it reads, which is what
        // the language means by an inferred sensitivity list. Not to a subroutine's static
        // variable, which every caller writes: callers watching it would wake one another for
        // ever.
        const bool inferred = body.sensitivity.empty()
                              && (body.kind == eir::ProcessKind::AlwaysComb
                                  || body.kind == eir::ProcessKind::AlwaysLatch
                                  || body.kind == eir::ProcessKind::ContinuousAssign
                                  || body.kind == eir::ProcessKind::Override);

        if (inferred) {
            const std::vector<eir::Object>& objects =
                design->module(instance.definitionIndex).objects;
            for (const std::uint32_t objectIndex : body.readSet) {
                if (objects[objectIndex].subroutineStatic) continue;
                signalList[state.objectSignals[objectIndex]].subscribers.push_back(
                    Signal::Subscriber{.processIndex = processIndex,
                                       .edge = eir::EdgeKind::AnyChange});
            }
        } else {
            for (const eir::SensitivityEntry& entry : body.sensitivity) {
                Signal& signal = signalList[state.objectSignals[entry.objectIndex]];
                signal.subscribers.push_back(Signal::Subscriber{.processIndex = processIndex,
                                                                .edge = entry.edge,
                                                                .lowBit = entry.lowBit,
                                                                .width = entry.width});
                if (entry.width != 0) signal.windowed = true;
            }
        }
        for (const std::vector<eir::SensitivityEntry>& list : body.eventLists) {
            for (const eir::SensitivityEntry& entry : list)
                if (entry.width != 0)
                    signalList[state.objectSignals[entry.objectIndex]].windowed = true;
        }

        partCopyList.push_back(partCopyOf(body, state));
        processList.push_back(std::move(state));
    }
}

PartCopy Image::partCopyOf(const codegen::CompiledBody& body, const ProcessState& state) const {
    // A read, a store of what it read, and the return. What only falls through its end to run
    // again is no copy, since the kernel has more to do for it.
    constexpr PartCopy None;
    if (body.code.size() != 3 || body.code[2].opcode != eir::Opcode::Return) return None;
    if (body.kind == eir::ProcessKind::Always && body.sensitivity.empty()) return None;
    const codegen::Instruction& read = body.code[0];
    const codegen::Instruction& store = body.code[1];

    // The bit a read or a store begins at, from a register nothing in the body writes, which holds
    // what the frame starts with.
    const auto constantAt = [&](std::uint32_t offset, std::uint32_t width,
                                std::uint32_t limit) -> std::optional<std::uint32_t> {
        if (width == 0 || width > eir::BitsPerWord) return std::nullopt;
        if (offset < read.dst + eir::storageWordsFor(read.dstWidth) && read.dst < offset + 2)
            return std::nullopt;
        if (body.frameImage[offset + 1] != 0 || body.frameImage[offset] >= limit)
            return std::nullopt;
        return static_cast<std::uint32_t>(body.frameImage[offset]);
    };

    if (read.opcode != eir::Opcode::ReadObject && read.opcode != eir::Opcode::ReadObjectPart)
        return None;
    if (store.opcode != eir::Opcode::Store && store.opcode != eir::Opcode::StorePart) return None;
    const std::uint32_t width = read.dstWidth;
    if (width == 0 || width > eir::BitsPerWord || store.b != read.dst || store.bWidth != width
        || !state.writeRoutes[store.dst].direct())
        return None;

    const Signal& source = signalList[state.objectSignals[read.a]];
    const std::uint32_t targetIndex = state.writeSignals[store.a];
    const Signal& target = signalList[targetIndex];
    const std::optional<std::uint32_t> sourceBit =
        read.opcode == eir::Opcode::ReadObject ? std::optional<std::uint32_t>(0)
                                               : constantAt(read.b, read.bWidth, source.bitWidth);
    const std::optional<std::uint32_t> targetBit =
        store.opcode == eir::Opcode::Store ? std::optional<std::uint32_t>(0)
                                           : constantAt(store.c, store.cWidth, target.bitWidth);
    if (!sourceBit || !targetBit) return None;
    if (read.opcode == eir::Opcode::ReadObject && source.bitWidth != width) return None;
    if (store.opcode == eir::Opcode::Store && target.bitWidth != width) return None;
    if (width > source.bitWidth - *sourceBit || width > target.bitWidth - *targetBit) return None;

    return {.sourceOffset = source.wordOffset,
            .sourceWidth = source.bitWidth,
            .sourceBit = *sourceBit,
            .target = targetIndex,
            .targetBit = *targetBit,
            .width = width,
            .instructions = static_cast<std::uint32_t>(body.code.size())};
}

void Image::buildSubprograms() {
    const std::span<const elab::SubprogramInstance> bound = elaborated->subprograms();
    subprogramList.reserve(bound.size());
    subprogramWriteRoutes.resize(bound.size());

    for (std::size_t index = 0; index < bound.size(); ++index) {
        const elab::SubprogramInstance& subprogramInstance = bound[index];
        const std::uint32_t bodyIndex = compiled->subprogramBodyIndex(
            subprogramInstance.definitionIndex, subprogramInstance.subprogramIndex);
        ENZAN_ALWAYS_ASSERT(bodyIndex != codegen::CompiledDesign::NotCompiled,
                            "every bound subprogram must have a compiled body");

        BoundSubprogram subprogram;
        subprogram.bodyIndex = bodyIndex;
        subprogram.calls = subprogramInstance.calls;
        if (subprogramInstance.instanceIndex != elab::SubprogramInstance::NoInstance) {
            subprogram.objectOffsets = instanceObjectOffsets[subprogramInstance.instanceIndex];
            subprogram.objectSignals = instanceObjectSignals[subprogramInstance.instanceIndex];
            subprogram.writeSignals = instanceWriteSignals[subprogramInstance.instanceIndex];
        }

        std::vector<WriteRoute>& routes = subprogramWriteRoutes[index];
        routes.assign(eir::writtenObjects(compiled->body(bodyIndex).writeSet).size(),
                      WriteRoute{.firstDriver = 0, .driverCount = 0});
        subprogram.writeRoutes = routes;

        subprogramList.push_back(subprogram);
    }
}

void Image::measureCallStack() {
    // Depth-first over the bound calls, memoising each subprogram's deepest chain. A call that
    // reaches a subprogram still on the path is recursion, which no depth bounds.
    constexpr std::uint8_t Unvisited = 0;
    constexpr std::uint8_t OnPath = 1;
    constexpr std::uint8_t Done = 2;
    std::vector<std::uint8_t> state(subprogramList.size(), Unvisited);
    std::vector<std::uint32_t> depth(subprogramList.size(), 0);
    std::vector<std::uint32_t> words(subprogramList.size(), 0);

    struct Step {
        std::uint32_t subprogram;
        std::size_t nextCall;
    };

    std::vector<Step> path;

    for (std::uint32_t root = 0; root < subprogramList.size(); ++root) {
        if (state[root] != Unvisited) continue;
        state[root] = OnPath;
        path.push_back(Step{.subprogram = root, .nextCall = 0});

        while (!path.empty()) {
            Step& step = path.back();
            const BoundSubprogram& subprogram = subprogramList[step.subprogram];
            if (step.nextCall < subprogram.calls.size()) {
                const std::uint32_t callee = subprogram.calls[step.nextCall++];
                if (state[callee] == OnPath) stackShape.recursive = true;
                if (state[callee] != Unvisited) continue;
                state[callee] = OnPath;
                path.push_back(Step{.subprogram = callee, .nextCall = 0});
                continue;
            }

            const std::uint32_t frame = compiled->body(subprogram.bodyIndex).frameWords;
            stackShape.largestFrame = std::max(stackShape.largestFrame, frame);
            std::uint32_t deepest = 0;
            std::uint32_t heaviest = 0;
            for (const std::uint32_t callee : subprogram.calls) {
                deepest = std::max(deepest, depth[callee]);
                heaviest = std::max(heaviest, words[callee]);
            }
            depth[step.subprogram] = deepest + 1;
            words[step.subprogram] = heaviest + frame;
            state[step.subprogram] = Done;
            path.pop_back();
        }
    }

    for (const ProcessState& process : processList) {
        for (const std::uint32_t callee : process.calls) {
            stackShape.depth = std::max(stackShape.depth, depth[callee]);
            stackShape.words = std::max(stackShape.words, words[callee]);
        }
    }

    // The kernel calls a VHDL resolution function itself, while no process's call is in
    // progress, so each is a chain of its own.
    for (const elab::ResolutionCall& call : elaborated->resolutionCalls()) {
        if (call.subprogramInstance >= subprogramList.size()) continue;
        stackShape.depth = std::max(stackShape.depth, depth[call.subprogramInstance]);
        stackShape.words = std::max(stackShape.words, words[call.subprogramInstance]);
    }
}

void Image::initializeState(Arena& arena) const {
    // Initialisation is per **slot**, not per object, and an explicit initialiser always
    // wins over a type default.
    //
    // Elaboration collapses a connected port onto the parent's slot, so one slot is reached
    // through several objects. A single pass over objects would let whichever instance came
    // last overwrite the others — and since a child's port declaration carries no
    // initialiser, that meant a parent's `logic rst_n = 1'b0;` was quietly replaced by X.
    // The design then simulated and produced a plausible wrong answer, the worst failure
    // there is.
    std::vector<bool> initialized(signalList.size(), false);

    const auto visit = [&](bool wantExplicit) {
        for (std::size_t instanceIndex = 0; instanceIndex < elaborated->instances().size();
             ++instanceIndex) {
            const elab::Instance& instance = elaborated->instances()[instanceIndex];
            const eir::ModuleDefinition& definition = design->module(instance.definitionIndex);

            for (std::uint32_t objectIndex = 0; objectIndex < definition.objects.size();
                 ++objectIndex) {
                const eir::Object& object = definition.objects[objectIndex];
                // A real is held as 64 bits are, and starts at its initial value as they do.
                if (!object.type.isBits() && !object.type.isReal()) continue;
                if (object.initialValue.has_value() != wantExplicit) continue;

                const std::uint32_t slotIndex = instance.objectSlots[objectIndex];
                if (initialized[slotIndex]) continue;
                initialized[slotIndex] = true;

                const eir::BitRef target = arena.at(
                    instanceObjectOffsets[instanceIndex][objectIndex], object.type.bitWidth());

                if (wantExplicit) {
                    eir::bitops::extend(target, object.initialValue->ref(), object.type.isSigned());
                    continue;
                }

                // No declared initialiser: a net's bits hold what an undriven bit of its kind
                // holds, `z` or its pull, until a driver says otherwise. A variable is X when
                // four-state and zero when two-state; one that defaulted to zero would hide
                // exactly the bugs X exists to reveal. The slot's kind decides, not the
                // object's, since a collapsed port's object is only another name for its
                // parent's declaration.
                const elab::Slot& slot = elaborated->slots()[slotIndex];
                if (slot.kind == eir::ObjectKind::Net) {
                    target.fill(eir::undrivenValue(slot.netKind));
                    for (const eir::WriteExtent& driven : slot.drivenBits) {
                        eir::bitops::assignPartAt(target, eir::BitVector(driven.width).ref(),
                                                  driven.lowBit);
                    }
                } else {
                    target.fill(object.type.isFourState() ? eir::Logic::Unknown : eir::Logic::Zero);
                }
            }
        }
    };

    // Explicit initialisers first, so that a collapsed slot takes the declared value
    // whichever side of the port connection declared it.
    visit(true);
    visit(false);

    // A VHDL driver starts at the initial value of the signal its process names (IEEE 1076
    // section 14.7.2), which for a port is the port's default and not the value of the signal it
    // is connected to; a signal takes what its drivers start at (section 14.7.5.2), so a connected
    // out port's default is where the signal it drives begins. The process writing a bit gives
    // it that value here; where a resolved signal has drivers, they are given it, and the kernel
    // resolves them before the run begins.
    const auto startOf = [&](const elab::ProcessInstance& processInstance,
                             std::uint32_t objectIndex) -> const eir::BitVector* {
        const elab::Instance& instance = elaborated->instances()[processInstance.instanceIndex];
        const eir::ModuleDefinition& definition = design->module(instance.definitionIndex);
        if (!definition.processes[processInstance.processIndex].drivesSignals) return nullptr;
        const eir::Object& object = definition.objects[objectIndex];
        const elab::Slot& slot = elaborated->slots()[instance.objectDriveSlots[objectIndex]];
        // A port collapsed onto all of its signal; one reaching only part of it is not.
        if (!object.initialValue || object.type.bitWidth() != slot.type.bitWidth()) return nullptr;
        return &*object.initialValue;
    };
    for (const elab::ProcessInstance& processInstance : elaborated->processes()) {
        const elab::Instance& instance = elaborated->instances()[processInstance.instanceIndex];
        const eir::ModuleDefinition& definition = design->module(instance.definitionIndex);
        for (const eir::WriteExtent& extent :
             definition.processes[processInstance.processIndex].writeSet) {
            const elab::Slot& slot =
                elaborated->slots()[instance.objectDriveSlots[extent.objectIndex]];
            const eir::BitVector* start = startOf(processInstance, extent.objectIndex);
            if (start == nullptr) continue;
            eir::BitVector part(extent.width);
            eir::bitops::partSelectAt(part.mutableRef(), start->ref(), extent.lowBit);
            eir::bitops::assignPartAt(arena.at(slot.wordOffset, slot.type.bitWidth()), part.ref(),
                                      extent.lowBit);
        }
    }

    // Any other driver that has not run yet has no value the design gave it, so it starts at X,
    // as the net's driven bits do.
    for (const elab::Driver& driver : elaborated->drivers()) {
        const elab::Slot& slot = elaborated->slots()[driver.slot];
        const eir::BitRef value = arena.at(driver.wordOffset, driver.width);
        if (!slot.resolution.resolved() && slot.resolutionRanges.empty()) {
            value.fill(eir::Logic::Unknown);
            continue;
        }
        const eir::BitVector* start =
            startOf(elaborated->processes()[driver.process], driver.objectIndex);
        const eir::ConstBitRef from =
            start != nullptr ? start->ref() : arena.at(slot.wordOffset, slot.type.bitWidth());
        eir::bitops::partSelectAt(value, from, driver.lowBit);
    }
}

bool Image::initializeBoundaries(Arena& arena, DiagnosticEngine& diagnostics, bool& changed,
                                 bool reportInvalid) const {
    changed = false;

    struct Seed {
        const eir::BoundaryInitialization* initialization;
        eir::Type sourceType;
        eir::Type targetType;
        std::uint32_t source;
        std::uint32_t target;
    };

    std::vector<Seed> seeds;
    for (const elab::Instance& instance : elaborated->instances()) {
        const eir::ModuleDefinition& definition = design->module(instance.definitionIndex);
        for (const eir::BoundaryInitialization& initialization :
             definition.boundaryInitializations) {
            const std::uint32_t source = instance.objectSlots[initialization.source];
            const std::uint32_t target = instance.objectSlots[initialization.target];
            seeds.push_back({.initialization = &initialization,
                             .sourceType = definition.objects[initialization.source].type,
                             .targetType = definition.objects[initialization.target].type,
                             .source = source,
                             .target = target});
        }
    }
    if (seeds.empty()) return true;
    std::vector<std::size_t> seedOf(elaborated->slots().size(), SIZE_MAX);
    for (std::size_t index = 0; index < seeds.size(); ++index) seedOf[seeds[index].target] = index;

    // A boundary may read another boundary's stand-in. Follow these dependencies before copying
    // a value, so an acyclic chain does not depend on the order instances were elaborated. A
    // cycle has no earlier source; break it at an already initialized slot.
    std::vector<std::uint8_t> state(seeds.size(), 0);
    const auto initialize = [&](const auto& self, std::size_t index) -> bool {
        if (state[index] != 0) return true;
        state[index] = 1;
        const Seed& seed = seeds[index];
        const std::size_t dependency = seedOf[seed.source];
        if (dependency != SIZE_MAX && !self(self, dependency)) return false;
        const elab::Slot& from = elaborated->slots()[seed.source];
        const elab::Slot& into = elaborated->slots()[seed.target];
        const eir::ConstBitRef source = arena.at(from.wordOffset, seed.sourceType.bitWidth());
        if (seed.initialization->realRange) {
            const auto& range = *seed.initialization->realRange;
            const auto left = std::bit_cast<double>(range.left);
            const auto right = std::bit_cast<double>(range.right);
            const double value = eir::bitops::realOf(source);
            const bool inside =
                range.ascending ? left <= value && value <= right : right <= value && value <= left;
            if (!inside) {
                // An upstream VHDL association may not have settled yet. Keep the port's own
                // valid value while initialization propagates, then diagnose a value still outside
                // its subtype once all connections have settled.
                if (!reportInvalid) {
                    state[index] = 2;
                    return true;
                }
                diagnostics.report(DiagCode::AssertionFailure, seed.initialization->location,
                                   std::format("value {} crossing {} is outside the VHDL range "
                                               "{} {} {}",
                                               value, seed.initialization->name, left,
                                               range.ascending ? "to" : "downto", right));
                return false;
            }
        }
        const eir::BitVector value =
            elab::initialBoundaryValue(*seed.initialization, source, seed.targetType);
        const eir::BitRef target = arena.at(into.wordOffset, seed.targetType.bitWidth());
        if (!eir::ConstBitRef(target).identicalTo(value.ref())) changed = true;
        eir::bitops::extend(target, value.ref(), seed.targetType.isSigned());
        state[index] = 2;
        return true;
    };
    for (std::size_t index = 0; index < seeds.size(); ++index)
        if (!initialize(initialize, index)) return false;
    return true;
}

std::vector<std::uint32_t> Image::initialEvents() const {
    std::vector<std::uint32_t> events;
    for (const elab::Instance& instance : elaborated->instances()) {
        const eir::ModuleDefinition& definition = design->module(instance.definitionIndex);
        for (const eir::BoundaryInitialization& initialization : definition.boundaryInitializations)
            if (initialization.toShown)
                events.push_back(instance.objectSlots[initialization.target]);
    }
    const std::span<const elab::Slot> slots = elaborated->slots();
    for (std::uint32_t index = 0; index < slots.size(); ++index) {
        const elab::Slot& slot = slots[index];
        if (slot.kind == eir::ObjectKind::Net && slot.drivenBits.empty()
            && eir::undrivenValue(slot.netKind) != eir::Logic::HighZ)
            events.push_back(index);
    }
    std::ranges::sort(events);
    events.erase(std::ranges::unique(events).begin(), events.end());
    return events;
}

std::uint32_t Image::findSignal(std::string_view path) const {
    const std::optional<std::uint32_t> slot = elaborated->findSlot(path);
    return slot.has_value() ? *slot : NoSignal;
}

} // namespace enzan::runtime

// SPDX-License-Identifier: GPL-3.0-or-later
//
// VHPI as an application sees it: the routines of vhpi_user.h, called on a design built by hand
// and run by a real kernel, as PliContextTests.cpp calls VPI's.

#include "pli/PliContext.h"

#include "common/Diagnostics.h"
#include "common/SourceManager.h"
#include "eir/Design.h"
#include "eir/Module.h"

#include "support/Literals.h"
#include "support/Simulation.h"

#include "vhpi_user.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

using enzan::eir::Design;
using enzan::eir::ModuleDefinition;
using enzan::eir::Object;
using enzan::eir::Type;
using enzan::eir::VhdlType;
using enzan::pli::PliContext;
using enzan::test::literal;
using enzan::test::Simulation;

/// Where `state` is declared, the first buffer of the fixture's source manager.
constexpr std::string_view Declarations = "signal State : state_t;\n";

/// `tb`, holding `state` and `\Odd.Name\`, signals of `type state_t is (idle, busy, done)`, and
/// `limit`, an integer constant its architecture declares.
Design makeDesign() {
    ModuleDefinition top;
    top.name = "tb";
    top.sourceName = "tb";
    top.language = enzan::eir::Language::Vhdl;
    top.enums.push_back(
        enzan::eir::EnumDefinition{.name = "state_t",
                                   .members = {{.name = "idle", .value = literal("8'd0")},
                                               {.name = "busy", .value = literal("8'd1")},
                                               {.name = "done", .value = literal("8'd2")}}});
    top.vhdlTypes.push_back(VhdlType{.kind = VhdlType::Kind::Enumeration,
                                     .name = "STATE_T",
                                     .width = 8,
                                     .ranges = {{.left = 0, .right = 2, .ascending = true}},
                                     .enumIndex = 0});
    Object state{
        .name = "state", .type = Type::bits(8, false, false), .initialValue = literal("8'd0")};
    state.enumIndex = 0;
    state.vhdlType = 0;
    Object odd = state;
    state.location = enzan::SourceLocation(enzan::BufferId::fromIndex(0), 7);
    odd.name = "\\Odd.Name\\";
    top.addObject(std::move(state));
    top.addObject(std::move(odd));
    top.vhdlTypes.push_back(
        VhdlType{.kind = VhdlType::Kind::Integer,
                 .name = "INTEGER",
                 .width = 32,
                 .ranges = {{.left = -2147483647 - 1, .right = 2147483647, .ascending = true}}});
    top.parameters.push_back(enzan::eir::Parameter{
        .name = "limit", .value = literal("32'd7"), .isLocal = true, .vhdlType = 1});

    // `pair`: a record of `tag`, an array of no elements held as a placeholder bit that is no
    // part of it, and `count`, an integer. 33 bits: the placeholder over the integer.
    top.vhdlTypes.push_back(VhdlType{.kind = VhdlType::Kind::Array,
                                     .name = "NONE_T",
                                     .width = 0,
                                     .ranges = {{.left = 0, .right = 1, .ascending = false}},
                                     .element = 0});
    top.vhdlTypes.push_back(VhdlType{.kind = VhdlType::Kind::Record,
                                     .name = "PAIR_T",
                                     .width = 33,
                                     .fields = {{.name = "TAG", .type = 2, .offset = 32},
                                                {.name = "COUNT", .type = 1, .offset = 0}}});
    top.addObject(Object{.name = "pair",
                         .type = Type::bits(33, false, false),
                         .initialValue = literal("33'd7"),
                         .vhdlType = 3});

    Design design;
    design.addModule(std::move(top));
    return design;
}

class Vhpi : public ::testing::Test {
protected:
    Vhpi() : simulation(makeDesign(), "tb"), engine(sources), context(engine, {"enzan"}) {
        sources.addBuffer("design.vhd", std::string(Declarations));
    }

    void SetUp() override {
        ASSERT_TRUE(simulation.ready());
        context.attach(simulation.designImage(), simulation.simulationKernel());
    }

    static int putEnumeration(vhpiHandleT handle, vhpiEnumT position) {
        vhpiValueT value{.format = vhpiEnumVal,
                         .bufSize = 0,
                         .numElems = 0,
                         .unit = {},
                         .value = {.enumv = position}};
        return vhpi_put_value(handle, &value, vhpiDepositPropagate);
    }

    static std::string lastError() {
        vhpiErrorInfoT info{
            .severity = vhpiNote, .message = nullptr, .str = nullptr, .file = nullptr, .line = 0};
        if (vhpi_check_error(&info) == 0 || info.message == nullptr) return {};
        return info.message;
    }

    Simulation simulation;
    enzan::SourceManager sources;
    enzan::DiagnosticEngine engine;
    PliContext context;
};

TEST_F(Vhpi, AFieldWithNoBitsIsReadAsEmptyAndWrittenAsNothing) {
    // `tag`, a field of no elements, lies at the top of `pair` as a placeholder bit that is no part
    // of it: reading it gives the empty string, and writing it changes none of the field below.
    vhpiHandleT pair = vhpi_handle_by_name("tb.pair", nullptr);
    ASSERT_NE(pair, nullptr) << lastError();
    vhpiHandleT fields = vhpi_iterator(vhpiSelectedNames, pair);
    ASSERT_NE(fields, nullptr) << lastError();
    vhpiHandleT tag = vhpi_scan(fields);
    vhpiHandleT count = vhpi_scan(fields);
    ASSERT_NE(tag, nullptr);
    ASSERT_NE(count, nullptr);

    EXPECT_EQ(vhpi_get(vhpiSizeP, tag), 0);
    std::array<vhpiCharT, 8> text{'x'};
    vhpiValueT string{
        .format = vhpiBinStrVal, .bufSize = text.size(), .numElems = 0, .unit = {}, .value = {}};
    string.value.str = text.data();
    ASSERT_EQ(vhpi_get_value(tag, &string), 0) << lastError();
    EXPECT_EQ(string.numElems, 0);
    EXPECT_EQ(text[0], '\0');

    ASSERT_EQ(vhpi_put_value(tag, &string, vhpiDepositPropagate), 0) << lastError();
    vhpiValueT number{.format = vhpiIntVal, .bufSize = 0, .numElems = 0, .unit = {}, .value = {}};
    ASSERT_EQ(vhpi_get_value(count, &number), 0) << lastError();
    EXPECT_EQ(number.value.intg, 7);
}

TEST_F(Vhpi, AnEnumerationTakesOnlyItsLiteralsPositions) {
    // A position past the last literal is no value of the type, and the design relies on there
    // being none: an index of an enumeration is not checked against the array's bounds.
    vhpiHandleT state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(state, nullptr) << lastError();

    EXPECT_EQ(putEnumeration(state, 2), 0) << lastError();
    EXPECT_EQ(putEnumeration(state, 3), -1);
    EXPECT_EQ(lastError(), "vhpi_put_value: ':tb:state' takes the positions of its 3 literals");
}

TEST_F(Vhpi, AnArchitecturesConstantIsAConstantWithAValue) {
    vhpiHandleT limit = vhpi_handle_by_name("tb.limit", nullptr);
    ASSERT_NE(limit, nullptr) << lastError();
    EXPECT_EQ(vhpi_get(vhpiKindP, limit), vhpiConstDeclK);
    vhpiValueT value{.format = vhpiIntVal, .bufSize = 0, .numElems = 0, .unit = {}, .value = {}};
    ASSERT_EQ(vhpi_get_value(limit, &value), 0) << lastError();
    EXPECT_EQ(value.value.intg, 7);

    value.value.intg = 8;
    EXPECT_EQ(vhpi_put_value(limit, &value, vhpiDepositPropagate), -1);
    EXPECT_EQ(lastError(), "vhpi_put_value: ':tb:limit' cannot be written");
}

TEST_F(Vhpi, ADeclaredObjectsCaseNameIsSpelledAsItsDeclarationSpellsIt) {
    vhpiHandleT state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(state, nullptr) << lastError();
    const auto string = [](vhpiStrPropertyT property, vhpiHandleT handle) {
        return std::string(reinterpret_cast<const char*>(vhpi_get_str(property, handle)));
    };
    EXPECT_EQ(string(vhpiNameP, state), "STATE");
    EXPECT_EQ(string(vhpiCaseNameP, state), "State");
    EXPECT_EQ(string(vhpiFullCaseNameP, state), ":TB:State");

    // Nothing to read the spelling from.
    vhpiHandleT limit = vhpi_handle_by_name("tb.limit", nullptr);
    ASSERT_NE(limit, nullptr) << lastError();
    EXPECT_EQ(string(vhpiCaseNameP, limit), "LIMIT");
}

TEST_F(Vhpi, AnExtendedIdentifierIsOneNameAsWritten) {
    // Its dot names no region, and its case is its own.
    vhpiHandleT root = vhpi_handle(vhpiRootInst, nullptr);
    ASSERT_NE(root, nullptr) << lastError();
    EXPECT_EQ(vhpi_iterator(vhpiInternalRegions, root), nullptr) << "no region `\\Odd`";

    std::vector<std::string> names;
    vhpiHandleT iterator = vhpi_iterator(vhpiSigDecls, root);
    ASSERT_NE(iterator, nullptr) << lastError();
    while (vhpiHandleT signal = vhpi_scan(iterator))
        names.emplace_back(reinterpret_cast<const char*>(vhpi_get_str(vhpiNameP, signal)));
    EXPECT_EQ(names, (std::vector<std::string>{"STATE", "\\Odd.Name\\", "PAIR"}));
}

TEST_F(Vhpi, AStringReturnedStaysValidWhenAnotherIsAskedFor) {
    // cocotb formats two of them into one message, the second asked for before the first is read.
    vhpiHandleT state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(state, nullptr) << lastError();
    vhpiHandleT root = vhpi_handle(vhpiRootInst, nullptr);
    ASSERT_NE(root, nullptr) << lastError();

    const auto* name = reinterpret_cast<const char*>(vhpi_get_str(vhpiNameP, state));
    const auto* kind = reinterpret_cast<const char*>(vhpi_get_str(vhpiKindStrP, root));
    const auto* full = reinterpret_cast<const char*>(vhpi_get_str(vhpiFullNameP, state));
    const auto* again = reinterpret_cast<const char*>(vhpi_get_str(vhpiNameP, state));
    ASSERT_NE(name, nullptr);
    ASSERT_NE(kind, nullptr);
    ASSERT_NE(full, nullptr);
    EXPECT_EQ(std::string(name), "STATE");
    EXPECT_EQ(std::string(kind), "vhpiRootInstK");
    EXPECT_EQ(std::string(full), ":TB:STATE");
    EXPECT_EQ(again, name) << "the same handle's name is the same string";
}

/// Counts the callbacks that reach it, in `user_data`.
void countCallback(const vhpiCbDataT* data) {
    ++*static_cast<int*>(data->user_data);
}

vhpiHandleT registerCounter(int reason, int& count, vhpiHandleT object = nullptr,
                            std::uint32_t delay = 0, std::int32_t flags = vhpiReturnCb) {
    vhpiTimeT time{.high = 0, .low = delay};
    vhpiCbDataT data{};
    data.reason = reason;
    data.cb_rtn = countCallback;
    data.obj = object;
    data.time = &time;
    data.user_data = &count;
    return vhpi_register_cb(&data, flags);
}

TEST_F(Vhpi, ADisabledCallbackStaysRegisteredAndFiresOnceEnabled) {
    // cocotb 1.x disables the callback of an edge nothing waits for, and enables it when something
    // next does.
    vhpiHandleT state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(state, nullptr) << lastError();
    int changes = 0;
    vhpiHandleT callback = registerCounter(vhpiCbValueChange, changes, state);
    ASSERT_NE(callback, nullptr) << lastError();
    EXPECT_EQ(vhpi_get(vhpiStateP, callback), vhpiEnable);

    ASSERT_EQ(putEnumeration(state, 1), 0) << lastError();
    simulation.run(1);
    EXPECT_EQ(changes, 1);

    ASSERT_EQ(vhpi_disable_cb(callback), 0) << lastError();
    EXPECT_EQ(vhpi_get(vhpiStateP, callback), vhpiDisable);
    ASSERT_EQ(putEnumeration(state, 2), 0) << lastError();
    simulation.run(2);
    EXPECT_EQ(changes, 1) << "disabled, so the change passed it by";

    ASSERT_EQ(vhpi_enable_cb(callback), 0) << lastError();
    EXPECT_EQ(vhpi_get(vhpiStateP, callback), vhpiEnable);
    simulation.run(3);
    EXPECT_EQ(changes, 1) << "the change it missed is not delivered late";
    ASSERT_EQ(putEnumeration(state, 0), 0) << lastError();
    simulation.run(4);
    EXPECT_EQ(changes, 2);
}

TEST_F(Vhpi, ADisabledRepetitiveCallbackKeepsItsPlace) {
    int steps = 0;
    int timers = 0;
    vhpiHandleT callback = registerCounter(vhpiCbRepNextTimeStep, steps);
    ASSERT_NE(callback, nullptr) << lastError();
    for (const std::uint32_t delay : {5U, 10U, 15U})
        registerCounter(vhpiCbAfterDelay, timers, nullptr, delay);

    simulation.run(5);
    const int before = steps;
    EXPECT_GT(before, 0);
    ASSERT_EQ(vhpi_disable_cb(callback), 0) << lastError();
    simulation.run(10);
    EXPECT_EQ(timers, 2);
    EXPECT_EQ(steps, before);
    ASSERT_EQ(vhpi_enable_cb(callback), 0) << lastError();
    simulation.run(15);
    EXPECT_GT(steps, before);
}

TEST_F(Vhpi, ARepetitiveCallbackFiresAtEveryLastKnownDeltaOfAStep) {
    // What the first firing writes moves the design on, so the same step has a last delta cycle
    // again. cocotb 1.x keeps one callback for all its writes, and a write made late in the step
    // would otherwise wait for the next.
    struct Record {
        vhpiHandleT state = nullptr;
        int fired = 0;
        int timers = 0;
    } record;

    record.state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(record.state, nullptr) << lastError();
    registerCounter(vhpiCbAfterDelay, record.timers, nullptr, 5);
    simulation.run(1);

    vhpiCbDataT data{};
    data.reason = vhpiCbRepLastKnownDeltaCycle;
    data.cb_rtn = [](const vhpiCbDataT* fired) {
        auto& self = *static_cast<Record*>(fired->user_data);
        if (++self.fired == 1) putEnumeration(self.state, 1);
    };
    data.user_data = &record;
    ASSERT_NE(vhpi_register_cb(&data, vhpiReturnCb), nullptr) << lastError();
    simulation.run(4);
    EXPECT_EQ(record.fired, 2) << "again after its own write, and not after that";
    vhpiValueT value{.format = vhpiEnumVal, .bufSize = 0, .numElems = 0, .unit = {}, .value = {}};
    ASSERT_EQ(vhpi_get_value(record.state, &value), 0) << lastError();
    EXPECT_EQ(value.value.enumv, 1U);
    EXPECT_EQ(value.numElems, 1) << "a scalar is one element";
    simulation.run(5);
    EXPECT_EQ(record.timers, 1);
    EXPECT_EQ(record.fired, 3) << "once in a step where nothing changes";
}

TEST_F(Vhpi, ADisabledTimerIsSpentWhenItsTimePasses) {
    int early = 0;
    int late = 0;
    vhpiHandleT spent =
        registerCounter(vhpiCbAfterDelay, early, nullptr, 5, vhpiReturnCb | vhpiDisableCb);
    vhpiHandleT resumed = registerCounter(vhpiCbAfterDelay, late, nullptr, 10);
    ASSERT_NE(spent, nullptr) << lastError();
    ASSERT_NE(resumed, nullptr) << lastError();
    EXPECT_EQ(vhpi_get(vhpiStateP, spent), vhpiDisable) << "registered disabled";

    ASSERT_EQ(vhpi_disable_cb(resumed), 0) << lastError();
    simulation.run(7);
    EXPECT_EQ(vhpi_enable_cb(spent), -1) << "its one occurrence is over";
    ASSERT_EQ(vhpi_enable_cb(resumed), 0) << lastError();
    simulation.run(20);
    EXPECT_EQ(early, 0);
    EXPECT_EQ(late, 1);
}

TEST_F(Vhpi, OnlyACallbackIsEnabledOrDisabled) {
    vhpiHandleT state = vhpi_handle_by_name("tb.state", nullptr);
    ASSERT_NE(state, nullptr) << lastError();
    EXPECT_EQ(vhpi_get(vhpiStateP, state), vhpiUndefined);
    EXPECT_EQ(vhpi_disable_cb(state), -1);
    EXPECT_EQ(lastError(), "vhpi_disable_cb: the handle is not a callback");
    EXPECT_EQ(vhpi_enable_cb(state), -1);
    EXPECT_EQ(lastError(), "vhpi_enable_cb: the handle is not a callback");
}

} // namespace

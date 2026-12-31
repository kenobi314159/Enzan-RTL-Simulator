// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for running NVC's analysis: units reaching the library, NVC's diagnostics reaching
// Enzan's engine where they belong, and NVC's fatal errors stopping the analysis rather than
// Enzan. Each analysis runs against the standard libraries the build analysed
// (tools/vhdl-libraries).

#include "frontend/vhdl/VhdlFrontend.h"

#include "common/Diagnostics.h"
#include "common/SourceManager.h"
#include "support/Workspace.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using enzan::DiagCode;
using enzan::Diagnostic;
using enzan::DiagnosticEngine;
using enzan::SourceManager;
using enzan::frontend::vhdl::analyseUnits;
using enzan::frontend::vhdl::Standard;
using enzan::frontend::vhdl::UnitOptions;
using enzan::test::Workspace;

/// Where the build put the standard libraries.
std::filesystem::path libraries() {
    return ENZAN_VHDL_LIBRARY_ROOT;
}

class CollectingConsumer final : public enzan::DiagnosticConsumer {
public:
    void consume(const Diagnostic& diagnostic) override { received.push_back(diagnostic); }

    std::vector<Diagnostic> received;
};

/// Analyses VHDL text against the standard libraries and the workspace.
class VhdlAnalysisTest : public ::testing::Test {
protected:
    VhdlAnalysisTest() : engine(sources) { engine.addConsumer(consumer); }

    /// Analyses `text` into a library called `name` in the workspace, against the standard
    /// libraries and whatever else the workspace holds.
    bool analyse(std::string_view text, std::string_view name = "work",
                 Standard standard = Standard::Vhdl2008) {
        const enzan::BufferId buffer = sources.addBuffer(
            "design" + std::to_string(sources.bufferCount()) + ".vhd", std::string(text));
        UnitOptions options;
        options.sources = {buffer};
        options.work = {.name = std::string(name), .directory = workspace / name};
        options.searchDirectories = {libraries(), workspace.path()};
        options.standard = standard;
        return analyseUnits(options, sources, engine);
    }

    [[nodiscard]] const Diagnostic* first(DiagCode code) const {
        const auto found = std::ranges::find(consumer.received, code, &Diagnostic::code);
        return found == consumer.received.end() ? nullptr : &*found;
    }

    [[nodiscard]] std::string transcript() const {
        std::string text;
        for (const Diagnostic& diagnostic : consumer.received) text += diagnostic.message + '\n';
        return text;
    }

    Workspace workspace;
    SourceManager sources;
    DiagnosticEngine engine;
    CollectingConsumer consumer;
};

TEST(VhdlLibrariesTest, TheBuildHoldsTheStandardLibrariesOfEachRevision) {
    for (const std::string suffix : {"", ".08", ".19"}) {
        SCOPED_TRACE("revision suffix '" + suffix + "'");
        EXPECT_TRUE(std::filesystem::exists(libraries() / ("std" + suffix) / "STD.STANDARD"));
        EXPECT_TRUE(std::filesystem::exists(libraries() / ("std" + suffix) / "STD.TEXTIO-body"));
        EXPECT_TRUE(
            std::filesystem::exists(libraries() / ("ieee" + suffix) / "IEEE.NUMERIC_STD-body"));
        EXPECT_TRUE(std::filesystem::exists(libraries() / ("nvc" + suffix) / "NVC.PSL_SUPPORT"));
    }
}

TEST_F(VhdlAnalysisTest, AnalysesAgainstIeeeAsVhdl2008HasIt) {
    // A concurrent assertion brings in NVC's psl_support, and stop() is std.env's.
    EXPECT_TRUE(analyse("library ieee;\n"
                        "use ieee.std_logic_1164.all;\n"
                        "use ieee.numeric_std.all;\n"
                        "entity counter is\n"
                        "  port (clk : in std_logic; count : out unsigned(7 downto 0));\n"
                        "end entity;\n"
                        "architecture rtl of counter is\n"
                        "  signal value : unsigned(7 downto 0) := (others => '0');\n"
                        "begin\n"
                        "  value <= value + 1 when rising_edge(clk);\n"
                        "  count <= value;\n"
                        "  assert value /= x\"ff\" report \"wrapped\";\n"
                        "  process begin\n"
                        "    wait for 10 ns;\n"
                        "    std.env.stop;\n"
                        "  end process;\n"
                        "end architecture;\n"))
        << transcript();
}

TEST_F(VhdlAnalysisTest, AnalysesAgainstSynopsysPackagesAsVhdl1993HasThem) {
    EXPECT_TRUE(analyse("library ieee;\n"
                        "use ieee.std_logic_1164.all;\n"
                        "use ieee.std_logic_unsigned.all;\n"
                        "entity adder is\n"
                        "  port (a, b : in std_logic_vector(3 downto 0);\n"
                        "        sum : out std_logic_vector(3 downto 0));\n"
                        "end entity;\n"
                        "architecture rtl of adder is\n"
                        "begin\n"
                        "  sum <= a + b;\n"
                        "end architecture;\n",
                        "work", Standard::Vhdl1993))
        << transcript();
}

TEST_F(VhdlAnalysisTest, AnalysesAgainstVhdl2019sLibraries) {
    EXPECT_TRUE(analyse("library ieee;\n"
                        "use ieee.std_logic_1164.all;\n"
                        "entity inverter is\n"
                        "  port (a : in std_logic; y : out std_logic);\n"
                        "end entity;\n"
                        "architecture rtl of inverter is\n"
                        "begin\n"
                        "  y <= not a;\n"
                        "end architecture;\n",
                        "work", Standard::Vhdl2019))
        << transcript();
}

TEST_F(VhdlAnalysisTest, AnalysesAPackageAsLargeAsAVendorsComponentLibrary) {
    // AMD's unisim package declares 1,364 components with their generics and ports, more than
    // NVC's default arena of 16 MB holds of one unit; this one is of the same order.
    std::string text = "library ieee;\nuse ieee.std_logic_1164.all;\npackage vcomponents is\n";
    for (int component = 0; component < 1500; ++component) {
        text += std::format("  component cell_{}\n    generic (\n", component);
        for (int generic = 0; generic < 12; ++generic)
            text += std::format(
                "      INIT_{} : std_logic_vector(63 downto 0) := (others => '0');\n", generic);
        text += "      MODE : string := \"NONE\"\n    );\n    port (\n";
        for (int port = 0; port < 40; ++port)
            text += std::format("      P{} : in std_logic_vector(31 downto 0);\n", port);
        text += "      O : out std_logic\n    );\n  end component;\n";
    }
    text += "end package;\n";
    EXPECT_TRUE(analyse(text, "unisim")) << transcript();
}

TEST_F(VhdlAnalysisTest, WritesEachUnitIntoTheLibrary) {
    ASSERT_TRUE(analyse("entity counter is\n"
                        "  port (clk : in bit; count : out natural);\n"
                        "end entity;\n"
                        "architecture rtl of counter is\n"
                        "begin\n"
                        "end architecture;\n"))
        << transcript();

    EXPECT_TRUE(std::filesystem::exists(workspace / "work" / "WORK.COUNTER"));
    EXPECT_TRUE(std::filesystem::exists(workspace / "work" / "WORK.COUNTER-RTL"));
    EXPECT_TRUE(consumer.received.empty()) << transcript();
}

TEST_F(VhdlAnalysisTest, ReportsAnErrorWhereItIs) {
    EXPECT_FALSE(analyse("entity e is\n"
                         "end entity;\n"
                         "architecture a of e is\n"
                         "  signal s : bit := 2;\n"
                         "begin\n"
                         "end architecture;\n"));

    const Diagnostic* const error = first(DiagCode::VhdlError);
    ASSERT_NE(error, nullptr) << transcript();
    ASSERT_TRUE(error->location.valid());
    EXPECT_EQ(sources.lineNumber(error->location), 4U);
    EXPECT_EQ(sources.columnNumber(error->location), 21U) << "at the literal 2";
}

TEST_F(VhdlAnalysisTest, LeavesNoTerminalMarkupInAMessage) {
    EXPECT_FALSE(analyse("entity e is\n"
                         "end entity;\n"
                         "architecture a of e is\n"
                         "begin\n"
                         "  nonesuch <= '1';\n"
                         "end architecture;\n"));

    ASSERT_FALSE(consumer.received.empty());
    for (const Diagnostic& diagnostic : consumer.received) {
        EXPECT_EQ(diagnostic.message.find('$'), std::string::npos) << diagnostic.message;
        for (const enzan::DiagnosticNote& note : diagnostic.notes)
            EXPECT_EQ(note.message.find('$'), std::string::npos) << note.message;
    }
}

TEST_F(VhdlAnalysisTest, ResolvesAnotherLibraryOnTheSearchPath) {
    ASSERT_TRUE(analyse("package widths is\n"
                        "  constant word : natural := 32;\n"
                        "end package;\n",
                        "shapes"))
        << transcript();

    EXPECT_TRUE(analyse("library shapes;\n"
                        "use shapes.widths.all;\n"
                        "entity e is\n"
                        "  generic (n : natural := word);\n"
                        "end entity;\n"))
        << transcript();
}

TEST_F(VhdlAnalysisTest, TellsTheUserHowToGiveALibraryTheDesignNames) {
    // NVC ends its process when a library a design names cannot be found, and suggests its own
    // `-L`, which Enzan does not have. This also pins the NVC wording the frontend recognises.
    EXPECT_FALSE(analyse("library nonesuch;\n"
                         "use nonesuch.things.all;\n"
                         "entity e is\n"
                         "end entity;\n"));

    const Diagnostic* const missing = first(DiagCode::VhdlLibraryNotGiven);
    ASSERT_NE(missing, nullptr) << transcript();
    EXPECT_NE(missing->message.find("library 'nonesuch'"), std::string::npos) << missing->message;
    ASSERT_TRUE(missing->location.valid());
    EXPECT_EQ(sources.lineNumber(missing->location), 1U);
    ASSERT_EQ(missing->notes.size(), 1U);
    EXPECT_NE(missing->notes[0].message.find("--in-lib nonesuch=<dir>"), std::string::npos)
        << missing->notes[0].message;
    EXPECT_EQ(missing->notes[0].message.find("-L"), std::string::npos);
}

TEST_F(VhdlAnalysisTest, SaysWhichLibraryAGivenLibraryNeeds) {
    // A library given without the one it was analysed against: NVC names a file of the library
    // and stops, printing rather than reporting.
    const Workspace elsewhere;
    const auto analyseInto = [this](std::string_view text, enzan::frontend::vhdl::UnitLibrary work,
                                    std::vector<enzan::frontend::vhdl::UnitLibrary> given) {
        UnitOptions options;
        options.sources = {sources.addBuffer(work.name + ".vhd", std::string(text))};
        options.work = std::move(work);
        options.libraries = std::move(given);
        options.searchDirectories = {libraries()};
        return analyseUnits(options, sources, engine);
    };
    ASSERT_TRUE(analyseInto("package consts is\n"
                            "  constant word : natural := 8;\n"
                            "end package;\n",
                            {.name = "base", .directory = elsewhere / "base"}, {}))
        << transcript();
    ASSERT_TRUE(analyseInto("library base;\n"
                            "use base.consts.all;\n"
                            "package widths is\n"
                            "  constant w : natural := word;\n"
                            "end package;\n",
                            {.name = "shapes", .directory = workspace / "shapes"},
                            {{.name = "base", .directory = elsewhere / "base"}}))
        << transcript();

    EXPECT_FALSE(analyseInto("library shapes;\n"
                             "use shapes.widths.all;\n"
                             "entity e is\n"
                             "end entity;\n",
                             {.name = "work", .directory = workspace / "work"},
                             {{.name = "shapes", .directory = workspace / "shapes"}}));

    const Diagnostic* const missing = first(DiagCode::VhdlDependencyNotGiven);
    ASSERT_NE(missing, nullptr) << transcript();
    EXPECT_NE(missing->message.find("'shapes.widths' uses 'base.consts'"), std::string::npos)
        << missing->message;
    ASSERT_EQ(missing->notes.size(), 2U);
    EXPECT_NE(missing->notes[0].message.find("--in-lib base=<dir>"), std::string::npos)
        << missing->notes[0].message;
    EXPECT_EQ(missing->notes[1].message, "the library given is 'shapes'");
    EXPECT_EQ(first(DiagCode::VhdlAnalysisStopped), nullptr) << transcript();
}

TEST_F(VhdlAnalysisTest, NamesNoOptionOfNvcsCommandLine) {
    // NVC's hints name its own options: `--std=2008`, which Enzan spells `--std 2008`, and
    // `--relaxed`, which Enzan does not have.
    EXPECT_FALSE(analyse("entity e is\n"
                         "  port (o : out bit);\n"
                         "end entity;\n"
                         "architecture a of e is\n"
                         "  signal s : bit;\n"
                         "begin\n"
                         "  s <= o;\n"
                         "end architecture;\n",
                         "work", Standard::Vhdl1993));
    EXPECT_FALSE(analyse("package p is\n"
                         "  function \"*\"(lhs, rhs : in bit) return bit;\n"
                         "end package;\n"
                         "package body p is\n"
                         "  function \"*\"(lhs : in bit; rhs : in bit) return bit is\n"
                         "  begin\n"
                         "    return lhs;\n"
                         "  end function;\n"
                         "end package body;\n"));

    std::string notes;
    for (const Diagnostic& diagnostic : consumer.received) {
        for (const enzan::DiagnosticNote& note : diagnostic.notes) notes += note.message + '\n';
    }
    EXPECT_NE(notes.find("outputs can be read with --std 2008"), std::string::npos) << notes;
    EXPECT_NE(notes.find("RHS appears first in identifier list"), std::string::npos) << notes;
    EXPECT_EQ(notes.find("--std="), std::string::npos) << notes;
    EXPECT_EQ(notes.find("--relaxed"), std::string::npos) << notes;
}

/// Leaves a file behind when it is destroyed, as any of Enzan's own static objects might act on the
/// world from a destructor.
class ExitMark {
public:
    explicit ExitMark(std::filesystem::path where) : path(std::move(where)) {}

    ExitMark(const ExitMark&) = delete;
    ExitMark& operator=(const ExitMark&) = delete;
    ExitMark(ExitMark&&) = delete;
    ExitMark& operator=(ExitMark&&) = delete;

    ~ExitMark() { std::ofstream(path) << "destroyed\n"; }

private:
    std::filesystem::path path;
};

TEST_F(VhdlAnalysisTest, RunsNoneOfEnzansExitHandlersWhenNvcStops) {
    // NVC leaves a fatal error through exit(), which in the child that runs it would destroy the
    // statics of the Enzan it was forked from. This one is registered before the fork.
    static const ExitMark Mark(workspace / "destroyed");

    EXPECT_FALSE(analyse("library nonesuch;\n"
                         "use nonesuch.things.all;\n"
                         "entity e is\n"
                         "end entity;\n"));

    EXPECT_FALSE(std::filesystem::exists(workspace / "destroyed"));
}

TEST_F(VhdlAnalysisTest, RefusesAnEncryptedEnvelopeWithOneError) {
    // NVC refuses protect tool directives (IEEE 1076-2008 section 24.1) at the first and skips to
    // `end_protected`. Pinned so that an NVC upgrade skipping envelopes silently is noticed. The
    // envelope is the whole file, as in Vivado's encrypted packages, and its blocks hold '+', '/'
    // and '=', as real ones do: NVC skips by tokens, misses `end_protected` after a block with
    // none, and misreads what follows an envelope in its file, refusing the file all the same.
    EXPECT_FALSE(analyse("`protect begin_protected\n"
                         "`protect version = 1\n"
                         "`protect encrypt_agent = \"written for this test\"\n"
                         "`protect key_keyowner = \"nobody\", key_method = \"rsa\"\n"
                         "`protect encoding = (enctype = \"base64\", line_length = 64, bytes = 3)\n"
                         "`protect key_block\n"
                         "AA+/\n"
                         "`protect encoding = (enctype = \"base64\", line_length = 64, bytes = 5)\n"
                         "`protect data_block\n"
                         "AAAA+/8=\n"
                         "`protect end_protected\n"));

    ASSERT_EQ(std::ranges::count(consumer.received, DiagCode::VhdlError, &Diagnostic::code), 1)
        << transcript();
    const Diagnostic* const error = first(DiagCode::VhdlError);
    EXPECT_NE(error->message.find("protect"), std::string::npos) << error->message;
    ASSERT_TRUE(error->location.valid());
    EXPECT_EQ(sources.lineNumber(error->location), 1U);
}

TEST_F(VhdlAnalysisTest, TellsADesignNamingVitalThatItIsOutOfScope) {
    // Enzan's `ieee` has no VITAL, and NVC says only that a unit is missing, which reads as a
    // broken installation. This also pins the NVC wording the frontend recognises.
    EXPECT_FALSE(analyse("library ieee;\n"
                         "use ieee.vital_timing.all;\n"
                         "entity cell is\n"
                         "end entity;\n"));

    const Diagnostic* const vital = first(DiagCode::VhdlVital);
    ASSERT_NE(vital, nullptr) << transcript();
    EXPECT_NE(vital->message.find("'ieee.vital_timing'"), std::string::npos) << vital->message;
    ASSERT_TRUE(vital->location.valid());
    EXPECT_EQ(sources.lineNumber(vital->location), 2U);
    EXPECT_EQ(transcript().find("not found in library"), std::string::npos) << transcript();
}

TEST_F(VhdlAnalysisTest, LeavesOutWarningsOfLegalCodeGivingNothingToActOn) {
    // A pragma before the design unit, and a word VHDL-2008 reserves used as a name in VHDL-1993.
    // This also pins the NVC wording the frontend recognises. A pragma left unmatched in a unit
    // still warns.
    EXPECT_TRUE(analyse("-- pragma translate_off\n"
                        "-- pragma translate_on\n"
                        "entity e is\n"
                        "end entity;\n"
                        "architecture a of e is\n"
                        "  signal default : bit;\n"
                        "begin\n"
                        "  -- pragma translate_off\n"
                        "end architecture;\n",
                        "work", Standard::Vhdl1993))
        << transcript();

    ASSERT_EQ(std::ranges::count(consumer.received, DiagCode::VhdlWarning, &Diagnostic::code), 1)
        << transcript();
    EXPECT_NE(first(DiagCode::VhdlWarning)->message.find("no matching pragma translate_on"),
              std::string::npos)
        << transcript();
}

TEST_F(VhdlAnalysisTest, WarnsOfASharedVariableThatIsNotProtected) {
    // Only this rule of those NVC's `--relaxed` relaxes, so another still fails. This also pins
    // the NVC wording the frontend recognises.
    constexpr const char* Source = "package p is\n"
                                   "  shared variable first : integer;\n"
                                   "  shared variable second : integer;\n"
                                   "end package;\n";
    EXPECT_TRUE(analyse(Source)) << transcript();
    EXPECT_EQ(std::ranges::count(consumer.received, DiagCode::VhdlWarning, &Diagnostic::code), 2)
        << transcript();
    ASSERT_NE(first(DiagCode::VhdlWarning), nullptr);
    EXPECT_EQ(first(DiagCode::VhdlWarning)->message,
              "shared variable FIRST is not of a protected type, which VHDL-2000 and later "
              "require");
    EXPECT_TRUE(first(DiagCode::VhdlWarning)->notes.empty());

    // In VHDL-1993 they are what the language has.
    consumer.received.clear();
    EXPECT_TRUE(analyse(Source, "work", Standard::Vhdl1993)) << transcript();
    EXPECT_TRUE(consumer.received.empty()) << transcript();

    consumer.received.clear();
    EXPECT_FALSE(analyse("package q is\n"
                         "  shared variable count : integer;\n"
                         "  impure function next_count return integer;\n"
                         "  function wrong return integer;\n"
                         "end package;\n"
                         "package body q is\n"
                         "  impure function next_count return integer is\n"
                         "  begin\n"
                         "    count := count + 1;\n"
                         "    return count;\n"
                         "  end function;\n"
                         "  function wrong return integer is\n"
                         "  begin\n"
                         "    return next_count;\n"
                         "  end function;\n"
                         "end package body;\n"));
    ASSERT_NE(first(DiagCode::VhdlError), nullptr) << transcript();
    EXPECT_NE(first(DiagCode::VhdlError)->message.find("cannot call impure function"),
              std::string::npos)
        << transcript();
}

TEST_F(VhdlAnalysisTest, WarnsOfChoicesOnlyElaborationKnows) {
    constexpr const char* Generics = "entity e is\n"
                                     "  generic (N : natural := 2);\n"
                                     "end entity;\n";
    const auto body = [&](const std::string& statements) {
        return std::string(Generics)
               + "architecture a of e is\n"
                 "  signal s : integer;\n"
                 "  signal v : bit_vector(3 downto 0);\n"
                 "begin\n"
                 "  process begin\n"
               + statements + "    wait;\n  end process;\nend architecture;\n";
    };
    EXPECT_TRUE(analyse(body("    case s is\n"
                             "      when N => null;\n"
                             "      when others => null;\n"
                             "    end case;\n"
                             "    v <= (N => '1', others => '0');\n")))
        << transcript();
    ASSERT_EQ(std::ranges::count(consumer.received, DiagCode::VhdlWarning, &Diagnostic::code), 2)
        << transcript();
    EXPECT_EQ(consumer.received[0].message,
              "a case choice that is not locally static, which the standard requires");
    EXPECT_EQ(consumer.received[1].message,
              "a choice that is not locally static in an array aggregate of several, which the "
              "standard requires");

    // What only the run knows is still refused.
    consumer.received.clear();
    EXPECT_FALSE(analyse(body("    case s is\n"
                              "      when s => null;\n"
                              "      when others => null;\n"
                              "    end case;\n")));
    ASSERT_NE(first(DiagCode::VhdlError), nullptr) << transcript();
    EXPECT_EQ(first(DiagCode::VhdlError)->message, "case choice must be locally static");
    consumer.received.clear();
    EXPECT_FALSE(analyse(body("    v <= (s => '1', others => '0');\n")));
    EXPECT_NE(first(DiagCode::VhdlError), nullptr) << transcript();

    // And the checks after the one relaxed still run.
    consumer.received.clear();
    EXPECT_FALSE(analyse(body("    case s is\n"
                              "      when N => null;\n"
                              "      when 1 | 1 => null;\n"
                              "      when others => null;\n"
                              "    end case;\n")));
    ASSERT_NE(first(DiagCode::VhdlError), nullptr) << transcript();
    EXPECT_EQ(first(DiagCode::VhdlError)->message, "value 1 is already covered");
}

TEST_F(VhdlAnalysisTest, WarnsOfAFileInAPureFunction) {
    EXPECT_TRUE(analyse("package p is\n"
                        "  function f return integer;\n"
                        "end package;\n"
                        "package body p is\n"
                        "  function f return integer is\n"
                        "    file source : std.textio.text;\n"
                        "  begin\n"
                        "    return 1;\n"
                        "  end function;\n"
                        "end package body;\n"))
        << transcript();
    ASSERT_EQ(consumer.received.size(), 1U) << transcript();
    EXPECT_EQ(consumer.received[0].code, DiagCode::VhdlWarning);
    EXPECT_EQ(consumer.received[0].message,
              "a file is declared in a pure function, which the standard does not allow");
    EXPECT_TRUE(consumer.received[0].notes.empty());
}

TEST_F(VhdlAnalysisTest, ReportsAMissingLibraryOnce) {
    // NVC reports it at the library clause and again, as the fatal error that stops it, where
    // the use clause needs it.
    EXPECT_FALSE(analyse("library nonesuch;\n"
                         "use nonesuch.things.all;\n"
                         "entity e is\n"
                         "end entity;\n"));

    EXPECT_EQ(consumer.received.size(), 1U) << transcript();
    EXPECT_EQ(first(DiagCode::VhdlAnalysisStopped), nullptr) << transcript();
}

TEST_F(VhdlAnalysisTest, StartsEachAnalysisAfresh) {
    // Two libraries of one name in two places. NVC caches a library by its name for as long as
    // its process lives, so had both analyses run in one process the second would have written
    // into the first's directory.
    const Workspace elsewhere;
    ASSERT_TRUE(analyse("package first is\nend package;\n")) << transcript();

    const enzan::BufferId buffer =
        sources.addBuffer("second.vhd", "package second is\nend package;\n");
    UnitOptions options;
    options.sources = {buffer};
    options.work = {.name = "work", .directory = elsewhere / "work"};
    options.searchDirectories = {libraries()};
    ASSERT_TRUE(analyseUnits(options, sources, engine)) << transcript();

    EXPECT_TRUE(std::filesystem::exists(workspace / "work" / "WORK.FIRST"));
    EXPECT_FALSE(std::filesystem::exists(workspace / "work" / "WORK.SECOND"));
    EXPECT_TRUE(std::filesystem::exists(elsewhere / "work" / "WORK.SECOND"));
}

} // namespace

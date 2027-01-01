// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend/vhdl/NvcAnalysis.h"
#include "frontend/vhdl/SourceOrder.h"

#include "common/Diagnostics.h"
#include "common/SourceManager.h"
#include "eir/Serialization.h"
#include "frontend/vhdl/NvcApi.h"
#include "frontend/vhdl/Translator.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace enzan::frontend::vhdl {

namespace {

/// What NVC's diagnostic callback needs, handed to it through its context pointer.
struct Translation {
    const SourceManager& sources;
    DiagnosticSink& sink;
    const UnitOptions& options;

    /// The buffer of each source NVC was given, by the file reference NVC assigned it.
    std::vector<std::pair<file_ref_t, BufferId>> files;

    /// The libraries reported missing so far, as NVC names them.
    std::set<std::string, std::less<>> missingLibraries;
};

/// Removes NVC's terminal markup from a message.
///
/// NVC writes its messages for a terminal and marks styles inline: `$bold$` and the colour names
/// open one and `$$` closes it (src/printf.c). Enzan's consumers style a diagnostic themselves, so
/// the markup is dropped and the text kept. A `$` that opens nothing NVC knows is left alone, since
/// it is then part of the message — a VHDL bit string literal never contains one, but a file name
/// may.
std::string stripMarkup(std::string_view text) {
    static constexpr std::string_view Styles[] = {
        "", "bold", "black", "red", "green", "yellow", "blue", "magenta", "cyan", "white",
    };

    std::string plain;
    plain.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        if (text[at] == '$') {
            const std::size_t close = text.find('$', at + 1);
            if (close != std::string_view::npos) {
                const std::string_view name = text.substr(at + 1, close - at - 1);
                bool isStyle = false;
                for (const std::string_view style : Styles) isStyle = isStyle || name == style;
                if (isStyle) {
                    at = close + 1;
                    continue;
                }
            }
        }
        plain += text[at];
        ++at;
    }
    return plain;
}

/// The VITAL package an NVC message says `ieee` lacks, in lower case, or an empty string.
///
/// Enzan builds `ieee` without VITAL, gate-level timing being out of scope, so NVC reports a
/// design using it as naming a unit that is missing, as though the installation were broken.
/// NVC gives no more than its message to tell that case apart, so its wording is matched, and a
/// unit test pins it.
std::string missingVitalPackage(std::string_view message) {
    constexpr std::string_view Prefix = "design unit ";
    constexpr std::string_view Suffix = " not found in library IEEE";
    if (!message.starts_with(Prefix) || !message.ends_with(Suffix)) return {};
    std::string unit(message.substr(Prefix.size(), message.size() - Prefix.size() - Suffix.size()));
    if (!unit.starts_with("VITAL_")) return {};
    std::ranges::transform(unit, unit.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    return unit;
}

/// Whether an NVC warning is one Enzan leaves out, as giving the user nothing to act on.
///
/// A pragma comment before a design unit, as `-- pragma translate_off` heading a vendor's file, is
/// ignored, but so is one inside a unit: NVC records pragmas for coverage only, and analyses the
/// code between them either way. An identifier that a later revision made a reserved word is legal
/// in the revision being analysed, and NVC's hint to analyse as the later one would refuse it. NVC
/// gives either no more than its wording, so the wording is matched, and a unit test pins it.
bool isLeftOut(std::string_view message) {
    return message == "ignoring pragma outside of design unit"
           || message.find(" is a reserved word in VHDL-") != std::string_view::npos;
}

/// The library an NVC message says it cannot find, as NVC names it, or an empty string; and
/// whether the message is the fatal error that ends the analysis.
///
/// NVC reports a missing library at the clause naming it, `library X not found`, and again
/// where a name needs it, `required library X not found`, as a fatal error. Neither carries
/// more than its wording to tell it apart, so the wording is matched, and a unit test pins it.
struct MissingLibrary {
    std::string name;
    bool fatal = false;
};

MissingLibrary missingLibrary(std::string_view message) {
    constexpr std::string_view Suffix = " not found";
    if (!message.ends_with(Suffix)) return {};
    message.remove_suffix(Suffix.size());
    for (const auto& [prefix, fatal] : {std::pair{std::string_view("library "), false},
                                        std::pair{std::string_view("required library "), true}}) {
        if (!message.starts_with(prefix)) continue;
        const std::string_view name = message.substr(prefix.size());
        if (name.empty() || name.find(' ') != std::string_view::npos) return {};
        return {.name = std::string(name), .fatal = fatal};
    }
    return {};
}

/// The warning Enzan gives in place of an NVC error about code the standard refuses and other
/// simulators run, or an empty string for an error that stays one.
///
/// Only rules NVC checks last are here, after which it carries on with what it has, so that the
/// error alone would stop the design. Its own `--relaxed` lets a score of others go as well. The
/// two it does not carry on from are relaxed where they are checked
/// (third_party/nvc-analysis/CMakeLists.txt).
///
/// - A shared variable not of a protected type, which VHDL-2000 and later require (IEEE 1076
///   section 6.4.2.4): a memory of two write ports has no other way to be described that
///   synthesises.
/// - A file declared in a pure function (section 4.3): how a memory's initial contents are read.
///
/// NVC gives no more than its wording, so the wording is matched, and a unit test pins it.
std::string acceptedWith(std::string_view message) {
    if (message == "cannot declare a file object in a pure function")
        return "a file is declared in a pure function, which the standard does not allow";

    constexpr std::string_view Prefix = "shared variable ";
    constexpr std::string_view Suffix = " must have protected type";
    if (!message.starts_with(Prefix) || !message.ends_with(Suffix)) return {};
    return std::format(
        "shared variable {} is not of a protected type, which VHDL-2000 and later require",
        message.substr(Prefix.size(), message.size() - Prefix.size() - Suffix.size()));
}

/// One of NVC's hints as Enzan's user should read it, or nothing for one to leave out.
///
/// NVC's hints name the options of its own command line, a word starting with a dash: `-L`,
/// `--relaxed`, `--std=2008`. Enzan spells `--std` with a space and has none of the others, so a
/// hint naming one is left out rather than sending the user to an option that does not exist.
/// Nor is NVC's search path shown, which is where Enzan's own installation keeps the standard
/// libraries and says nothing of the user's.
std::optional<std::string> enzanHint(std::string_view hint) {
    std::string text = stripMarkup(hint);
    if (text.starts_with("library search path contains")) return std::nullopt;

    constexpr std::string_view Standard = "--std=";
    for (std::size_t at = 0; at < text.size(); ++at) {
        const bool wordStarts = at == 0 || text[at - 1] == ' ';
        if (!wordStarts || text[at] != '-' || at + 1 == text.size()) continue;
        const auto next = static_cast<unsigned char>(text[at + 1]);
        if (next != '-' && std::isalpha(next) == 0) continue;
        if (!std::string_view(text).substr(at).starts_with(Standard)) return std::nullopt;
        text[at + Standard.size() - 1] = ' ';
    }
    return text;
}

/// Reports the library `missing` names as Enzan's user gives one, and once, though NVC reports it
/// twice: the fatal error after a library clause's says only that the analysis stopped, which an
/// ENZ2004 with no message tells the parent (VhdlFrontend.cpp).
void reportMissingLibrary(Translation& translation, const MissingLibrary& missing,
                          SourceLocation location) {
    if (!missing.fatal || !translation.missingLibraries.contains(missing.name)) {
        translation.missingLibraries.insert(missing.name);
        const std::string name = sourceCase(missing.name);
        Diagnostic diagnostic;
        diagnostic.code = DiagCode::VhdlLibraryNotGiven;
        diagnostic.severity = defaultSeverity(diagnostic.code);
        diagnostic.message =
            std::vformat(formatString(diagnostic.code), std::make_format_args(name));
        diagnostic.location = location;
        for (std::string& note : missingLibraryNotes(name, translation.options))
            diagnostic.notes.push_back({.location = {}, .message = std::move(note)});
        translation.sink.deliver(diagnostic);
    }
    if (missing.fatal) {
        Diagnostic stopped;
        stopped.code = DiagCode::VhdlAnalysisStopped;
        stopped.severity = defaultSeverity(stopped.code);
        translation.sink.deliver(stopped);
    }
}

/// The buffer of the source NVC knows as `file`, or an invalid one when it is not one of the
/// sources handed in.
BufferId bufferOf(const Translation& translation, file_ref_t file) {
    for (const auto& [reference, buffer] : translation.files) {
        if (reference == file) return buffer;
    }
    return {};
}

/// Translates an NVC location into a position in its source's buffer.
///
/// NVC counts lines from one and columns from zero, which is the convention of a byte offset into
/// the line, so the column is added to the start of the line as it stands.
SourceLocation locate(const Translation& translation, const loc_t* location) {
    if (location == nullptr || loc_invalid_p(location)) return {};

    const BufferId buffer = bufferOf(translation, location->file_ref);
    if (!buffer.valid()) return {};

    const std::uint32_t line = location->first_line;
    if (line == 0 || line > translation.sources.lineCount(buffer)) return {};

    const SourceLocation start = translation.sources.lineStart(buffer, line);
    const std::uint32_t lineLength =
        static_cast<std::uint32_t>(translation.sources.lineText(start).size());
    return start.advanced(location->first_column <= lineLength ? location->first_column : 0U);
}

/// The diagnostic code an NVC level becomes, or nothing for a level Enzan does not report.
bool codeFor(diag_level_t level, DiagCode& code) {
    switch (level) {
    case DIAG_DEBUG: return false;
    case DIAG_NOTE: code = DiagCode::VhdlNote; return true;
    case DIAG_WARN: code = DiagCode::VhdlWarning; return true;
    case DIAG_ERROR:
    case DIAG_FAILURE: code = DiagCode::VhdlError; return true;
    case DIAG_FATAL: code = DiagCode::VhdlAnalysisStopped; return true;
    }
    return false;
}

/// NVC's diagnostic consumer: translates one of NVC's diagnostics and hands it to the sink.
///
/// Registering a consumer stops NVC printing the diagnostic itself, and it still counts it, at the
/// level the consumer leaves it at, so error_count() goes on meaning what NVC's analysis loop
/// relies on it meaning.
void translate(diag_t* nvcDiagnostic, void* context) {
    Translation& translation = *static_cast<Translation*>(context);

    DiagCode code = DiagCode::VhdlError;
    if (!codeFor(diag_level(nvcDiagnostic, nullptr), code)) return;

    Diagnostic diagnostic;
    diagnostic.code = code;
    diagnostic.severity = defaultSeverity(code);
    diagnostic.message = stripMarkup(diag_get_text(nvcDiagnostic));
    if (code == DiagCode::VhdlWarning && isLeftOut(diagnostic.message)) return;
    if (const std::string vital = missingVitalPackage(diagnostic.message); !vital.empty()) {
        diagnostic.code = DiagCode::VhdlVital;
        diagnostic.severity = defaultSeverity(DiagCode::VhdlVital);
        diagnostic.message =
            std::vformat(formatString(DiagCode::VhdlVital), std::make_format_args(vital));
    }

    if (code == DiagCode::VhdlError) {
        if (std::string accepted = acceptedWith(diagnostic.message); !accepted.empty()) {
            constexpr diag_level_t Warning = DIAG_WARN;
            diag_level(nvcDiagnostic, &Warning);
            diagnostic.code = DiagCode::VhdlWarning;
            diagnostic.severity = defaultSeverity(DiagCode::VhdlWarning);
            diagnostic.message = std::move(accepted);
        }
    }

    const loc_t* const location = diag_get_loc(nvcDiagnostic);
    diagnostic.location = locate(translation, location);

    if (const MissingLibrary missing = missingLibrary(diagnostic.message); !missing.name.empty()) {
        reportMissingLibrary(translation, missing, diagnostic.location);
        return;
    }

    if (!diagnostic.location.valid() && location != nullptr && !loc_invalid_p(location)) {
        // A position in a file that is not one of the sources: a unit of another library.
        diagnostic.notes.push_back({.location = {},
                                    .message = std::string("at ") + loc_file_str(location) + ":"
                                               + std::to_string(location->first_line)});
    }

    const int hints = diag_hints(nvcDiagnostic);
    for (int index = 0; index < hints; ++index) {
        if (std::optional<std::string> hint = enzanHint(diag_get_hint(nvcDiagnostic, index)))
            diagnostic.notes.push_back({.location = {}, .message = std::move(*hint)});
    }

    translation.sink.deliver(diagnostic);
}

vhdl_standard_t nvcStandard(Standard standard) {
    switch (standard) {
    case Standard::Vhdl1993: return STD_93;
    case Standard::Vhdl2000: return STD_00;
    case Standard::Vhdl2002: return STD_02;
    case Standard::Vhdl2008: return STD_08;
    case Standard::Vhdl2019: return STD_19;
    }
    return STD_08;
}

/// Forwards what the adapter reports to the sink NVC's own diagnostics go to, so that the parent
/// receives both as one stream in the order they were made.
class SinkConsumer final : public DiagnosticConsumer {
public:
    explicit SinkConsumer(DiagnosticSink& destination) noexcept : sink(destination) {}

    void consume(const Diagnostic& diagnostic) override { sink.deliver(diagnostic); }

private:
    DiagnosticSink& sink;
};

/// NVC, set up for one run, and what the run analysed.
class Run {
public:
    Run(const UnitOptions& unitOptions, const SourceManager& sourceManager, DiagnosticSink& sink)
        : options(unitOptions),
          sources(sourceManager),
          translation{.sources = sourceManager,
                      .sink = sink,
                      .options = unitOptions,
                      .files = {},
                      .missingLibraries = {}} {
        // What NVC's own driver does before anything else (src/nvc.c), less what concerns a
        // terminal or the simulation it would go on to run.
        term_init();
        thread_init();
        set_default_options();
        intern_strings();

        // A unit's objects live in one arena, 16 MB by NVC's default, which a package of 1,364
        // component declarations overflows. The arena is reserved rather than touched, so a larger
        // one costs no memory a unit does not use.
        opt_set_size(OPT_ARENA_SIZE, std::size_t{64} << 20U);

        // The translator refuses a process that never waits (VhdlProcessNeverWaits), so NVC's
        // warning of one would say it twice.
        opt_set_int(OPT_MISSING_WAIT, 0);

        set_standard(nvcStandard(options.standard));
        if (options.bootstrap) opt_set_int(OPT_BOOTSTRAP, 1);
        for (const UnitLibrary& library : options.libraries)
            lib_add_map(library.name.c_str(), library.directory.c_str());
        for (const std::filesystem::path& directory : options.searchDirectories)
            lib_add_search_path(directory.c_str());

        diag_set_consumer(translate, &translation);

        // NAME:DIRECTORY names the library and fixes where it lives, rather than searching for
        // it; with no directory the library is NVC's in-memory one, which nothing writes out.
        if (options.work.directory.empty()) {
            work = lib_tmp(options.work.name.c_str());
        } else {
            const std::string spec = options.work.name + ":" + options.work.directory.string();
            work = lib_new(spec.c_str());
        }
        lib_set_work(work);
    }

    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;
    Run(Run&&) = delete;
    Run& operator=(Run&&) = delete;

    ~Run() { diag_set_consumer(nullptr, nullptr); }

    /// Exactly the loop of NVC's `nvc -a` (src/nvc.c), with the constant evaluator replaced
    /// (third_party/nvc-analysis/enzan_nvc_seam.c), so simplification is given no JIT, over the
    /// sources in an order that analyses each after the units it names. Returns the error count.
    unsigned analyse() {
        for (const BufferId buffer : dependencyOrder(options.sources, sources, options.work.name)) {
            const std::string name(sources.bufferName(buffer));
            const std::string_view text = sources.bufferText(buffer);
            // NVC keeps the pointer to quote lines from, which it stops at a newline; the source
            // manager's text is terminated besides.
            // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
            const file_ref_t reference = loc_file_ref(name.c_str(), text.data());
            translation.files.emplace_back(reference, buffer);

            input_from_buffer(text.data(), text.size(), reference, SOURCE_VHDL);
            for (;;) {
                const unsigned before = error_count();
                tree_t unit = parse();
                if (unit == nullptr) break;

                if (error_count() == before) {
                    lib_put(work, unit);
                    simplify_local(unit, nullptr, nullptr, nullptr);
                    bounds_check(unit);
                    units.push_back(unit);
                } else {
                    lib_put_error(work, unit);
                }
            }
        }

        // A run that analysed nothing, translating from a library's units, leaves the library as
        // it found it: it may be one the user only reads.
        if (error_count() == 0 && !options.work.directory.empty() && !options.sources.empty())
            lib_save(work);
        return error_count();
    }

    [[nodiscard]] SourceLocation locate(const loc_t* location) const {
        return vhdl::locate(translation, location);
    }

    [[nodiscard]] lib_t workLibrary() const noexcept { return work; }

    [[nodiscard]] const std::vector<tree_t>& analysed() const noexcept { return units; }

private:
    const UnitOptions& options;
    const SourceManager& sources;
    Translation translation;
    lib_t work = nullptr;
    std::vector<tree_t> units;
};

} // namespace

std::vector<std::string> missingLibraryNotes(std::string_view name, const UnitOptions& options) {
    std::vector<std::string> notes{
        std::format("name the directory holding library '{0}' with --in-lib <dir>, or with "
                    "--in-lib {0}=<dir> if the library was created under another name",
                    name)};
    if (!options.libraries.empty()) {
        std::string given;
        for (std::size_t index = 0; index < options.libraries.size(); ++index) {
            if (index != 0) given += index + 1 == options.libraries.size() ? " and " : ", ";
            given += "'" + options.libraries[index].name + "'";
        }
        notes.push_back(std::format("the {} given {}",
                                    options.libraries.size() == 1 ? "library" : "libraries",
                                    (options.libraries.size() == 1 ? "is " : "are ") + given));
    }
    return notes;
}

std::string sourceCase(std::string_view name) {
    std::string written(name);
    if (written.find('\\') != std::string::npos) return written;
    std::ranges::transform(written, written.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    });
    return written;
}

unsigned runNvcAnalysis(const UnitOptions& options, const SourceManager& sources,
                        DiagnosticSink& sink) {
    Run run(options, sources, sink);
    return run.analyse();
}

unsigned runNvcDesign(const DesignOptions& options, const SourceManager& sources,
                      DiagnosticSink& sink, std::string& encoded,
                      std::vector<std::string>& libraries, Exchange& exchange, bool& analysed) {
    Run run(options.units, sources, sink);
    const unsigned analysisErrors = run.analyse();
    analysed = analysisErrors == 0;
    if (analysisErrors != 0) return analysisErrors;

    DiagnosticEngine engine(sources);
    SinkConsumer consumer(sink);
    engine.addConsumer(consumer);

    DesignRequest request{.top = options.top,
                          .timeUnitExponent = options.timeUnitExponent,
                          .work = run.workLibrary(),
                          .analysed = run.analysed(),
                          .ieeeWarnings = options.ieeeWarnings,
                          .generics = options.generics,
                          .modules = options.modules,
                          .requests = options.requests,
                          .described = options.described,
                          .onlyRequested = options.onlyRequested,
                          .libraries = {},
                          .sources = &sources};
    for (const UnitLibrary& library : options.units.libraries)
        request.libraries.push_back(library.name);
    const std::vector<eir::ModuleDefinition> modules = translateDesign(
        request, [&run](const loc_t* location) { return run.locate(location); }, engine, exchange);

    const unsigned errors = engine.errorCount() + error_count();
    if (errors == 0) {
        encoded = eir::encodeModules(modules, sources);
        for (const eir::ModuleDefinition& definition : modules)
            libraries.push_back(definition.library);
    }
    engine.removeConsumer(consumer);
    return errors;
}

unsigned runNvcResolutions(const DesignOptions& options, const SourceManager& sources,
                           const std::vector<ResolutionRequest>& requests, DiagnosticSink& sink,
                           std::string& encoded, std::vector<std::string>& libraries,
                           std::vector<ResolutionAnswer>& answers) {
    Run run(options.units, sources, sink);
    const unsigned analysisErrors = run.analyse();
    if (analysisErrors != 0) return analysisErrors;

    DiagnosticEngine engine(sources);
    SinkConsumer consumer(sink);
    engine.addConsumer(consumer);

    const DesignRequest request{.top = options.top,
                                .timeUnitExponent = options.timeUnitExponent,
                                .work = run.workLibrary(),
                                .analysed = run.analysed(),
                                .ieeeWarnings = options.ieeeWarnings};
    const std::vector<eir::ModuleDefinition> modules = translateResolutions(
        request, requests, answers, [&run](const loc_t* location) { return run.locate(location); },
        engine);

    const unsigned errors = engine.errorCount() + error_count();
    if (errors == 0) {
        encoded = eir::encodeModules(modules, sources);
        for (const eir::ModuleDefinition& definition : modules)
            libraries.push_back(definition.library);
    }
    engine.removeConsumer(consumer);
    return errors;
}

} // namespace enzan::frontend::vhdl

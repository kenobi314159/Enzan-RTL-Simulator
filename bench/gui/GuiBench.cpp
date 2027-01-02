// SPDX-License-Identifier: GPL-3.0-or-later
// Measures the real window and kernel protocol on the fixed cells.sv design.

#include "common/Diagnostics.h"
#include "common/SourceManager.h"
#include "gui/KernelSession.h"
#include "gui/MainWindow.h"
#include "gui/Theme.h"
#include "gui/WaveformModel.h"
#include "gui/WaveformView.h"
#include "ipc/KernelServer.h"
#include "session/Session.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QPlainTextEdit>
#include <QTemporaryDir>

#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <string_view>

#include <sys/resource.h>

namespace {

class Collector final : public enzan::DiagnosticConsumer {
public:
    void consume(const enzan::Diagnostic& diagnostic) override {
        std::fprintf(stderr, "%s\n", diagnostic.message.c_str());
    }
};

/// The clock cycles of a run, when the command line names no other number: enough for what is held
/// and drawn of them to grow past what a short run shows.
constexpr int RunCycles = 2000;

/// Long enough for a run of ten times as many, which bench/README.md describes.
constexpr qint64 PumpLimitMs = 600'000;

/// The most memory the process has held at once, in MiB: the kernel's recording and the window's
/// copy of it, and everything else.
long peakMemoryMb() {
    rusage usage{};
    return getrusage(RUSAGE_SELF, &usage) == 0 ? usage.ru_maxrss / 1024 : 0;
}

template<typename Predicate>
bool pumpUntil(enzan::ipc::KernelServer& server, Predicate done) {
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < PumpLimitMs) {
        if (!server.step(0)) return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    return done();
}

int signalRows(const enzan::gui::WaveformModel& model, const QModelIndex& parent = {}) {
    int count = 0;
    for (int position = 0; position < model.rowCount(parent); ++position) {
        const QModelIndex index = model.index(position, 0, parent);
        const auto* row = model.row(model.rowIdOf(index));
        if (row != nullptr && row->kind == enzan::gui::WaveRow::Kind::Signal) ++count;
        count += signalRows(model, index);
    }
    return count;
}

/// Runs the design to its end with every signal shown, then draws the window with the cursor at
/// each of a number of times. Returns the milliseconds both took, or -1 on failure.
qint64 timeRun(enzan::ipc::KernelServer& server, enzan::gui::KernelSession& session,
               enzan::gui::MainWindow& window) {
    constexpr std::uint64_t CursorMoves = 20;

    auto* view = window.findChild<enzan::gui::WaveformView*>();
    if (view == nullptr) return -1;

    QElapsedTimer timer;
    timer.start();
    session.runUntilFinished();
    if (!pumpUntil(server, [&] {
            return session.state() == enzan::ipc::SimulationState::Finished
                   && session.heldTime() == session.currentTime();
        })) {
        std::fprintf(stderr, "the window did not receive the whole run\n");
        return -1;
    }
    if (session.currentTime() == 0) return -1;

    view->zoomFit();
    for (std::uint64_t move = 1; move <= CursorMoves; ++move) {
        view->setCursorTime(view->activeCursor(), session.currentTime() * move / CursorMoves);
        static_cast<void>(window.grab());
    }
    return timer.elapsed();
}

int run(const char* source, int width, int cycles, bool waves, bool simulate) {
    const QTemporaryDir directory;
    if (!directory.isValid()) return 1;

    enzan::SourceManager sources;
    enzan::DiagnosticEngine diagnostics(sources);
    Collector collector;
    diagnostics.addConsumer(collector);
    enzan::session::Session kernel(sources, diagnostics);
    enzan::session::Session::AnalysisRequest request;
    request.files.emplace_back(source);
    request.parameters.push_back("WIDTH=" + std::to_string(width));
    request.parameters.push_back("CYCLES=" + std::to_string(cycles));

    QElapsedTimer startup;
    startup.start();
    if (!kernel.analyse(request) || !kernel.elaborate("bench")) return 1;

    enzan::ipc::ServerOptions options;
    options.kernelVersion = "enzan gui benchmark";
    std::ostringstream transcript;
    options.localTranscript = &transcript;
    enzan::ipc::KernelServer server(kernel, diagnostics, options);
    server.start();
    std::string error;
    const QString socket = directory.filePath(QStringLiteral("k.sock"));
    if (!server.listen(socket.toStdString(), error)) {
        std::fprintf(stderr, "listen: %s\n", error.c_str());
        return 1;
    }

    enzan::gui::KernelSession session;
    enzan::gui::Theme theme;
    theme.loadBuiltIn();
    enzan::gui::MainWindow window(session, theme,
                                  enzan::gui::ConfigurationDirectory(directory.path()));
    window.resize(1920, 1080);
    window.show();
    bool topObjectsReceived = false;
    QObject::connect(&session, &enzan::gui::KernelSession::objectsReceived,
                     [&](const QString& path, const auto&) {
                         if (path == QStringLiteral("/bench")) topObjectsReceived = true;
                     });
    QString attachError;
    if (!session.attach(socket, attachError)) {
        std::fprintf(stderr, "attach: %s\n", qPrintable(attachError));
        return 1;
    }
    if (!pumpUntil(server, [&] { return topObjectsReceived; })) {
        std::fprintf(stderr, "the window did not receive the top scope\n");
        return 1;
    }
    const qint64 startupMs = startup.elapsed();
    const qsizetype scopes = session.instances().size();
    if (scopes < width) {
        std::fprintf(stderr, "expected at least %d scopes, received %lld\n", width,
                     static_cast<long long>(scopes));
        return 1;
    }

    qint64 waveMs = 0;
    int signals = 0;
    if (waves) {
        const QString path = directory.filePath(QStringLiteral("waves.tcl"));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write("add wave -r /bench\n") < 0) return 1;
        file.close();
        const auto* text = window.findChild<QPlainTextEdit*>();
        const auto* model = window.findChild<enzan::gui::WaveformModel*>();
        if (text == nullptr || model == nullptr) return 1;
        QElapsedTimer timer;
        timer.start();
        if (!window.loadSignalList(path) || !pumpUntil(server, [&] {
                return text->toPlainText().contains(
                    QStringLiteral("Loaded the signal list %1").arg(path));
            })) {
            std::fprintf(stderr, "the recursive wave list did not finish loading\n");
            return 1;
        }
        waveMs = timer.elapsed();
        signals = signalRows(*model);
        if (signals < width * 7) {
            std::fprintf(stderr, "expected at least %d signal rows, received %d\n", width * 7,
                         signals);
            return 1;
        }
    }
    if (simulate) {
        waveMs = timeRun(server, session, window);
        if (waveMs < 0) return 1;
    }
    std::printf("result\t%lld\t%lld\t%ld\t%lld\t%d\n", static_cast<long long>(startupMs),
                static_cast<long long>(waveMs), peakMemoryMb(), static_cast<long long>(scopes),
                signals);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        std::fprintf(stderr, "usage: %s <cells.sv> <width> <startup|waves|run> [cycles]\n",
                     argv[0]);
        return 2;
    }
    const std::string_view mode(argv[3]);
    if (mode != "startup" && mode != "waves" && mode != "run") return 2;
    bool valid = false;
    const int width = QString::fromLocal8Bit(argv[2]).toInt(&valid);
    if (!valid || width <= 0 || width > 100'000 || width % 32 != 0) return 2;
    const int cycles = argc == 5 ? QString::fromLocal8Bit(argv[4]).toInt(&valid) : RunCycles;
    if (!valid || cycles <= 0) return 2;
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QApplication application(argc, argv);
    return run(argv[1], width, cycles, mode != "startup", mode == "run");
}

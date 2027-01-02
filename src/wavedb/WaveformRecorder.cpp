// SPDX-License-Identifier: GPL-3.0-or-later

#include "wavedb/WaveformRecorder.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace enzan::wavedb {

WaveformRecorder::WaveformRecorder(const runtime::Image& imageToRecord, const runtime::Arena& arena,
                                   runtime::TimeScale timeScaleToUse,
                                   WaveformDatabase& databaseToFill)
    : WaveformWriter(imageToRecord, arena, timeScaleToUse), database(&databaseToFill) {}

WaveformRecorder::~WaveformRecorder() {
    // Every concrete writer's destructor must close, because the base class's cannot: the
    // format hooks it would need are already gone by the time it runs.
    close();
}

void WaveformRecorder::start() {
    std::string ignored;
    static_cast<void>(WaveformWriter::open(std::filesystem::path(), ignored));
    handOver();
}

void WaveformRecorder::recordFromNow(std::uint32_t signalIndex, runtime::SimTime now) {
    if (!addRecorded(signalIndex)) return;
    database->append(addToDatabase(signalIndex), now, valueOf(signalIndex));
}

std::uint32_t WaveformRecorder::addToDatabase(std::uint32_t signalIndex) {
    const std::uint32_t width = widthOf(signalIndex);
    const std::uint32_t entry =
        database->addSignal(signalIndex, image().signals()[signalIndex].path, width);
    if (entry >= held.size()) held.resize(std::size_t{entry} + 1);
    if (width <= Held::MaxWidth) held[entry].width = static_cast<std::uint8_t>(width);
    return entry;
}

void WaveformRecorder::flush() {
    WaveformWriter::flush();
    handOver();
}

void WaveformRecorder::handOver() {
    for (std::uint32_t entry = 0; entry < held.size(); ++entry) handOver(entry);
}

void WaveformRecorder::handOver(std::uint32_t entry) {
    Held& changes = held[entry];
    for (std::size_t change = 0; change < changes.count; ++change) {
        const std::array<eir::Word, 2> planes{changes.known[change], changes.unknown[change]};
        database->append(entry, changes.since + changes.after[change],
                         eir::ConstBitRef(planes.data(), changes.width));
    }
    changes.count = 0;
}

bool WaveformRecorder::openOutput(const std::filesystem::path& /*path*/, std::string& /*error*/) {
    return true;
}

void WaveformRecorder::writeHeader() {}

void WaveformRecorder::enterScope(std::string_view /*name*/) {}

void WaveformRecorder::leaveScope() {}

void WaveformRecorder::declareSignal(std::uint32_t /*signalIndex*/, std::string_view /*leafName*/) {
    // A signal is declared once per hierarchical *name*, and a collapsed port has two. The
    // database keys on the signal rather than on the name, so the names are ignored here and
    // the signals are added in one pass below; the GUI resolves a path to a signal through the
    // elaborated hierarchy it is sent separately, which is where both names already live.
}

void WaveformRecorder::endDeclarations() {
    for (const std::uint32_t signalIndex : recordedIndices()) {
        static_cast<void>(addToDatabase(signalIndex));
    }
}

void WaveformRecorder::writeTimestamp(runtime::SimTime time) {
    currentTime = time;
}

void WaveformRecorder::writeChange(std::uint32_t signalIndex) {
    const std::uint32_t entry = database->recordIndexOf(signalIndex);
    if (entry == WaveformDatabase::NotRecorded) return;

    const eir::ConstBitRef value = valueOf(signalIndex);
    Held& changes = held[entry];
    if (changes.width == 0) {
        database->append(entry, currentTime, value);
        return;
    }
    if (changes.count == Held::Changes
        || (changes.count != 0
            && currentTime - changes.since > std::numeric_limits<std::uint32_t>::max()))
        handOver(entry);
    if (changes.count == 0) changes.since = currentTime;
    changes.after[changes.count] = static_cast<std::uint32_t>(currentTime - changes.since);
    changes.known[changes.count] = static_cast<std::uint8_t>(value.aval()[0]);
    changes.unknown[changes.count] = static_cast<std::uint8_t>(value.bval()[0]);
    ++changes.count;
}

void WaveformRecorder::closeOutput() {
    handOver();
}

} // namespace enzan::wavedb

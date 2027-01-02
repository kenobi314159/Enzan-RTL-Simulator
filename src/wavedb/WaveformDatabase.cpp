// SPDX-License-Identifier: GPL-3.0-or-later

#include "wavedb/WaveformDatabase.h"

#include "common/Assert.h"
#include "eir/BitOps.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <numeric>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace enzan::wavedb {

namespace {

constexpr std::uint64_t BytesPerWord = sizeof(eir::Word);

/// Ceiling on the number of columns `sample` will summarise into.
///
/// The rounding arithmetic multiplies a remainder below the column count by a column index,
/// so the product stays inside 64 bits only while the count does not approach 2^32. A million
/// columns is already far more than any display has, so the limit costs nothing and removes
/// the overflow from consideration.
///
/// Marked maybe_unused because its only use is an assertion, and a Release build compiles
/// those away — which leaves the name with no reader and earns clang's
/// `-Wunused-const-variable`. The alternative is to write the number into the assertion, and a
/// bound worth eight lines of explanation is worth a name.
[[maybe_unused]] constexpr std::size_t MaxSampleColumns = 1U << 20U;

/// Where `column` of the `columns` that partition `[from, to)` starts.
///
/// The rounding remainder is spread across them, so that the last column ends exactly at `to`.
/// Accumulating a truncated width instead would leave the right-hand edge of a zoomed-out view
/// short by up to one column.
constexpr runtime::SimTime columnStart(runtime::SimTime from, runtime::SimTime to,
                                       std::uint64_t columns, std::uint64_t column) {
    const runtime::SimTime span = (to - from) / columns;
    const runtime::SimTime remainder = (to - from) % columns;
    return from + (span * column) + ((remainder * column) / columns);
}

} // namespace

WaveformDatabase::WaveformDatabase(DatabaseOptions databaseOptions)
    : options(std::move(databaseOptions)) {
    ENZAN_ASSERT(options.chunkCapacity > 0, "a chunk must hold at least one change");
}

WaveformDatabase::~WaveformDatabase() {
    if (scratchFd >= 0) ::close(scratchFd);
}

std::uint32_t WaveformDatabase::addSignal(std::uint32_t signalIndex, std::string path,
                                          std::uint32_t width) {
    ENZAN_ASSERT(width > 0, "a recorded signal must have at least one bit");

    if (const std::uint32_t existing = recordIndexOf(signalIndex); existing != NotRecorded)
        return existing;

    const auto recordIndex = static_cast<std::uint32_t>(signalList.size());

    SignalStore store;
    store.info.signalIndex = signalIndex;
    store.info.path = std::move(path);
    store.info.width = width;
    store.valueWords = eir::storageWordsFor(width);
    store.capacityBits = std::uint64_t{options.chunkCapacity} * width;
    signalList.push_back(std::move(store));

    if (signalIndex >= indexBySignal.size()) indexBySignal.resize(signalIndex + 1, NotRecorded);
    indexBySignal[signalIndex] = recordIndex;
    return recordIndex;
}

const RecordedSignal& WaveformDatabase::signal(std::uint32_t recordIndex) const {
    return storeAt(recordIndex).info;
}

std::uint32_t WaveformDatabase::recordIndexOf(std::uint32_t signalIndex) const {
    return signalIndex < indexBySignal.size() ? indexBySignal[signalIndex] : NotRecorded;
}

WaveformDatabase::SignalStore& WaveformDatabase::storeAt(std::uint32_t recordIndex) {
    ENZAN_ASSERT(recordIndex < signalList.size(), "no such recorded signal");
    return signalList[recordIndex];
}

const WaveformDatabase::SignalStore& WaveformDatabase::storeAt(std::uint32_t recordIndex) const {
    ENZAN_ASSERT(recordIndex < signalList.size(), "no such recorded signal");
    return signalList[recordIndex];
}

void WaveformDatabase::append(std::uint32_t recordIndex, runtime::SimTime time,
                              eir::ConstBitRef value) {
    SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(value.width() == store.info.width, "a change must carry the signal's width");
    ENZAN_ASSERT(store.times.empty() || store.times.back() <= time,
                 "value changes must be appended in non-decreasing time order");

    const std::uint64_t changeIndex = store.times.size();
    const auto chunkIndex = static_cast<std::uint32_t>(changeIndex / options.chunkCapacity);
    const std::uint64_t within = changeIndex % options.chunkCapacity;

    if (chunkIndex == store.chunks.size()) store.chunks.emplace_back();

    Chunk& chunk = store.chunks[chunkIndex];
    ENZAN_ASSERT(chunk.resident, "the chunk being filled is never spilled");

    if (store.packed()) {
        appendPacked(store, chunk, within, value);
    } else {
        chunk.values.insert(chunk.values.end(), value.aval(), value.aval() + store.valueWords);
        residentBytes += std::uint64_t{store.valueWords} * BytesPerWord;
    }

    store.times.append(time, value.hasUnknown());

    latest = std::max(time, latest);

    // Sealing the chunk is what makes it a candidate for eviction, so it is also the moment
    // the budget can first be met by spilling something.
    if (within + 1 == options.chunkCapacity) {
        chunk.values.insert(chunk.values.end(), chunk.unknownPlanes.begin(),
                            chunk.unknownPlanes.end());
        chunk.unknownPlanes = {};
        chunk.values.shrink_to_fit();
        chunk.sealedWords = static_cast<std::uint32_t>(chunk.values.size());

        residentChunks.emplace_front(recordIndex, chunkIndex);
        chunk.lruPosition = residentChunks.begin();
        chunk.evictable = true;
        enforceBudget();
    }
}

void WaveformDatabase::appendPacked(const SignalStore& store, Chunk& chunk, std::uint64_t within,
                                    eir::ConstBitRef value) {
    // A reader's copy of the chunk lacks the value.
    if (chunk.isUnpacked) dropUnpacked(chunk);

    const std::uint32_t width = store.info.width;
    const std::uint64_t bit = within * width;
    const std::size_t words = eir::wordsFor(static_cast<std::uint32_t>(bit + width));
    const auto put = [&](std::vector<eir::Word>& run, eir::Word plane) {
        residentBytes += (words - run.size()) * BytesPerWord;
        run.resize(words, 0);
        const auto shift = static_cast<unsigned>(bit % eir::BitsPerWord);
        run[bit / eir::BitsPerWord] |= plane << shift;
        if (shift + width > eir::BitsPerWord)
            run[(bit / eir::BitsPerWord) + 1] |= plane >> (eir::BitsPerWord - shift);
    };
    put(chunk.values, value.aval()[0]);
    if (value.bval()[0] != 0 || !chunk.unknownPlanes.empty())
        put(chunk.unknownPlanes, value.bval()[0]);
}

std::pair<eir::Word, eir::Word> WaveformDatabase::packedValue(const SignalStore& store,
                                                              const Chunk& chunk,
                                                              std::uint64_t within) noexcept {
    const std::uint32_t width = store.info.width;
    const std::uint64_t bit = within * width;
    const auto shift = static_cast<unsigned>(bit % eir::BitsPerWord);
    const eir::Word mask = (eir::Word{1} << width) - 1;
    const auto take = [&](const eir::Word* run) {
        eir::Word plane = run[bit / eir::BitsPerWord] >> shift;
        if (shift + width > eir::BitsPerWord)
            plane |= run[(bit / eir::BitsPerWord) + 1] << (eir::BitsPerWord - shift);
        return plane & mask;
    };

    eir::Word unknown = 0;
    if (chunk.sealedWords != 0) {
        // Sealed with the unknown planes' run or without, which the length says.
        const std::uint64_t known = (store.capacityBits + eir::BitsPerWord - 1) / eir::BitsPerWord;
        if (chunk.sealedWords > known) unknown = take(chunk.values.data() + known);
    } else if (!chunk.unknownPlanes.empty()) {
        unknown = take(chunk.unknownPlanes.data());
    }
    return {take(chunk.values.data()), unknown};
}

void WaveformDatabase::setLatestTime(runtime::SimTime time) noexcept {
    latest = std::max(time, latest);
}

std::uint64_t WaveformDatabase::changeCount(std::uint32_t recordIndex) const {
    return storeAt(recordIndex).times.size();
}

runtime::SimTime WaveformDatabase::timeOfChange(std::uint32_t recordIndex,
                                                std::uint64_t changeIndex) const {
    const SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(changeIndex < store.times.size(), "no such value change");
    return store.times[changeIndex];
}

eir::BitVector WaveformDatabase::valueOfChange(std::uint32_t recordIndex,
                                               std::uint64_t changeIndex) const {
    const SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(changeIndex < store.times.size(), "no such value change");

    if (store.packed()) {
        // Taken from the packed chunk, which one value is no reason to unpack.
        const auto chunkIndex = static_cast<std::uint32_t>(changeIndex / options.chunkCapacity);
        hold(recordIndex, chunkIndex);
        const auto [known, unknown] =
            packedValue(store, store.chunks[chunkIndex], changeIndex % options.chunkCapacity);
        const std::array<eir::Word, 2> planes{known, unknown};
        return eir::BitVector::from(eir::ConstBitRef(planes.data(), store.info.width));
    }

    const std::span<const eir::Word> words = valueWordsOf(store, changeIndex, recordIndex);
    return eir::BitVector::from(eir::ConstBitRef(words.data(), store.info.width));
}

void WaveformDatabase::copyChanges(std::uint32_t recordIndex, std::uint64_t first,
                                   std::uint64_t end, std::vector<runtime::SimTime>& times,
                                   std::vector<eir::Word>& values) const {
    const SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(first <= end && end <= store.times.size(), "a range must lie inside the changes");

    times.reserve(times.size() + (end - first));
    values.reserve(values.size() + ((end - first) * store.valueWords));
    for (std::uint64_t change = first; change < end; ++change) times.push_back(store.times[change]);

    for (std::uint64_t change = first; change < end;) {
        const auto chunkIndex = static_cast<std::uint32_t>(change / options.chunkCapacity);
        const std::uint64_t chunkStart = std::uint64_t{chunkIndex} * options.chunkCapacity;
        const std::uint64_t until = std::min(end, chunkStart + options.chunkCapacity);
        hold(recordIndex, chunkIndex);
        const Chunk& chunk = store.chunks[chunkIndex];
        if (store.packed()) {
            for (; change < until; ++change) {
                const auto [known, unknown] = packedValue(store, chunk, change - chunkStart);
                values.push_back(known);
                values.push_back(unknown);
            }
        } else {
            const eir::Word* const words = chunk.values.data();
            values.insert(values.end(), words + ((change - chunkStart) * store.valueWords),
                          words + ((until - chunkStart) * store.valueWords));
            change = until;
        }
    }
}

std::optional<eir::BitVector> WaveformDatabase::valueAt(std::uint32_t recordIndex,
                                                        runtime::SimTime time) const {
    const SignalStore& store = storeAt(recordIndex);

    const auto after = std::ranges::upper_bound(store.times, time);
    if (after == store.times.begin()) return std::nullopt;

    const auto changeIndex = static_cast<std::uint64_t>(std::prev(after) - store.times.begin());
    return valueOfChange(recordIndex, changeIndex);
}

std::uint64_t WaveformDatabase::nextChangeAfter(std::uint32_t recordIndex,
                                                runtime::SimTime time) const {
    const SignalStore& store = storeAt(recordIndex);

    const auto after = std::ranges::upper_bound(store.times, time);
    if (after == store.times.end()) return NoChange;
    return static_cast<std::uint64_t>(after - store.times.begin());
}

std::uint64_t WaveformDatabase::previousChangeBefore(std::uint32_t recordIndex,
                                                     runtime::SimTime time) const {
    const SignalStore& store = storeAt(recordIndex);

    const auto notBefore = std::ranges::lower_bound(store.times, time);
    if (notBefore == store.times.begin()) return NoChange;
    return static_cast<std::uint64_t>(notBefore - store.times.begin()) - 1;
}

std::uint64_t WaveformDatabase::nearestChange(std::uint32_t recordIndex,
                                              runtime::SimTime time) const {
    const SignalStore& store = storeAt(recordIndex);
    if (store.times.empty()) return NoChange;

    const std::uint64_t later = nextChangeAfter(recordIndex, time);
    const std::uint64_t earlier = previousChangeBefore(recordIndex, time);

    // A change exactly at `time` is neither strictly before nor strictly after it, so it is
    // looked for separately rather than being missed by both.
    const auto atTime = std::ranges::lower_bound(store.times, time);
    if (atTime != store.times.end() && *atTime == time) {
        return static_cast<std::uint64_t>(atTime - store.times.begin());
    }

    if (later == NoChange) return earlier;
    if (earlier == NoChange) return later;

    const runtime::SimTime forward = store.times[later] - time;
    const runtime::SimTime backward = time - store.times[earlier];
    return backward <= forward ? earlier : later;
}

// ---------------------------------------------------------------------------
// Searching for a value
// ---------------------------------------------------------------------------

BitPattern::BitPattern(std::uint32_t width)
    : bits(width),
      planeWords(eir::wordsFor(width)),
      expected(eir::storageWordsFor(width)),
      mask(planeWords) {}

bool BitPattern::require(std::uint32_t highBit, std::uint32_t lowBit, eir::ConstBitRef value) {
    ENZAN_ASSERT(lowBit <= highBit && highBit < bits, "a bit range must lie inside the signal");
    ENZAN_ASSERT(value.width() == highBit - lowBit + 1, "a value must be as wide as its bits");

    eir::BitVector placed = eir::BitVector::filled(bits, eir::Logic::Zero);
    eir::bitops::assignPartAt(placed.mutableRef(), value, lowBit);
    const eir::Word* words = placed.ref().aval();

    std::vector<eir::Word> asked(planeWords);
    for (std::uint32_t bit = lowBit; bit <= highBit; ++bit)
        asked[bit / eir::BitsPerWord] |= eir::Word{1} << (bit % eir::BitsPerWord);

    // Checked whole before anything is changed, so that a refusal leaves the pattern as it was.
    for (std::uint32_t word = 0; word < planeWords; ++word) {
        const eir::Word differs = (expected[word] ^ words[word])
                                  | (expected[planeWords + word] ^ words[planeWords + word]);
        if ((differs & mask[word] & asked[word]) != 0) return false;
    }

    for (std::uint32_t word = 0; word < planeWords; ++word) {
        expected[word] |= words[word] & asked[word];
        expected[planeWords + word] |= words[planeWords + word] & asked[word];
        mask[word] |= asked[word];
    }
    firstWord = std::min(firstWord, lowBit / eir::BitsPerWord);
    lastWord = std::max(lastWord, highBit / eir::BitsPerWord);
    return true;
}

void DigitTerm::cover(std::uint32_t term, std::uint32_t bit) {
    const std::uint32_t word = bit / eir::BitsPerWord;
    const eir::Word mask = eir::Word{1} << (bit % eir::BitsPerWord);
    if (!bits.empty() && bits.back().term == term && bits.back().word == word
        && (bits.back().mask & mask) == 0) {
        bits.back().mask |= mask;
    } else {
        bits.push_back(Bits{.term = term, .word = word, .mask = mask});
    }
    ++count;
}

void DigitTerm::coverFixed(eir::Logic value) {
    fixedUnknown += value == eir::Logic::Unknown ? 1 : 0;
    fixedHighZ += value == eir::Logic::HighZ ? 1 : 0;
    ++count;
}

bool DigitTerm::shows(std::uint32_t unknown, std::uint32_t highZ) const noexcept {
    // As the value column decides between a capital and a lowercase digit.
    const std::uint32_t allUnknown = unknown + fixedUnknown;
    const std::uint32_t allHighZ = highZ + fixedHighZ;
    if (kind == eir::Logic::Unknown) return allUnknown > 0 && allUnknown < count;
    return allUnknown == 0 && allHighZ > 0 && allHighZ < count;
}

/// A search's place in one signal's changes, and whether the signal holds its term there.
///
/// It keeps the address of the chunk it last read rather than asking for it at every change,
/// which is most of what reading a value costs, and asks again once the chunk changes or any
/// chunk has been evicted since, so that it never reads values a reload has freed.
struct WaveformDatabase::SearchCursor {
    const SearchTerm* term = nullptr;
    const SignalStore* store = nullptr;

    /// Forwards, the first change not yet examined; backwards, one past the last.
    std::uint64_t next = 0;

    bool holds = false;

    /// The changes of the chunk last read, `[chunkStart, chunkEnd)`, where its values are, and
    /// how many chunks had been evicted when they were read.
    std::uint64_t chunkStart = 0;
    std::uint64_t chunkEnd = 0;
    const eir::Word* words = nullptr;
    std::uint64_t evictionsSeen = 0;
};

const eir::Word* WaveformDatabase::wordsAt(SearchCursor& cursor, std::uint64_t change) const {
    // Compared with the bounds of the chunk rather than divided into one, since a division costs
    // more than the comparison the values are read for.
    if (change < cursor.chunkStart || change >= cursor.chunkEnd
        || cursor.evictionsSeen != evictions) {
        const auto chunkIndex = static_cast<std::uint32_t>(change / options.chunkCapacity);
        cursor.words = chunkWordsOf(cursor.term->recordIndex, chunkIndex).data();
        cursor.chunkStart = std::uint64_t{chunkIndex} * options.chunkCapacity;
        cursor.chunkEnd = cursor.chunkStart + options.chunkCapacity;
        cursor.evictionsSeen = evictions;
    }
    return cursor.words + ((change - cursor.chunkStart) * cursor.store->valueWords);
}

bool WaveformDatabase::holdsAt(SearchCursor& cursor, std::uint64_t change) const {
    return cursor.term->pattern.matches(wordsAt(cursor, change));
}

bool WaveformDatabase::digitsShow(std::vector<SearchCursor>& cursors,
                                  std::span<const DigitTerm> digits) const {
    for (const DigitTerm& digit : digits) {
        std::uint32_t unknown = 0;
        std::uint32_t highZ = 0;
        for (const DigitTerm::Bits& bits : digit.bits) {
            // Read and counted at once: reading the next cursor's value may free this one's.
            SearchCursor& cursor = cursors[bits.term];
            const eir::Word* value = wordsAt(cursor, cursor.next - 1);
            const eir::Word aval = value[bits.word];
            const eir::Word bval = value[(cursor.store->valueWords / 2) + bits.word];
            unknown += static_cast<std::uint32_t>(std::popcount(aval & bval & bits.mask));
            highZ += static_cast<std::uint32_t>(std::popcount(~aval & bval & bits.mask));
        }
        if (!digit.shows(unknown, highZ)) return false;
    }
    return true;
}

SearchResult WaveformDatabase::nextTimeHolding(std::span<const SearchTerm> terms,
                                               runtime::SimTime after, runtime::SimTime limit,
                                               std::uint64_t budget,
                                               std::span<const DigitTerm> digits) const {
    if (terms.empty()) return {};
    if (terms.size() == 1 && digits.empty())
        return nextTimeHoldingOne(terms.front(), after, limit, budget);

    std::vector<SearchCursor> cursors(terms.size());
    std::size_t holding = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
        SearchCursor& cursor = cursors[index];
        cursor.term = &terms[index];
        cursor.store = &storeAt(terms[index].recordIndex);
        cursor.next = static_cast<std::uint64_t>(
            std::ranges::upper_bound(cursor.store->times, after) - cursor.store->times.begin());
        cursor.holds = cursor.next > 0 && holdsAt(cursor, cursor.next - 1);
        holding += cursor.holds ? 1 : 0;
    }

    // The cursors by the time of their next change, earliest first.
    using Pending = std::pair<runtime::SimTime, std::size_t>;
    std::priority_queue<Pending, std::vector<Pending>, std::greater<>> pending;
    for (std::size_t index = 0; index < cursors.size(); ++index) {
        const SearchCursor& cursor = cursors[index];
        if (cursor.next < cursor.store->times.size())
            pending.emplace(cursor.store->times[cursor.next], index);
    }

    // Every term holding, and every digit showing, which the digits are asked only once the
    // terms are.
    const auto whole = [&] { return holding == cursors.size() && digitsShow(cursors, digits); };

    const std::uint64_t allowed = std::max(budget, std::uint64_t{8} * terms.size());
    std::uint64_t examined = 0;
    bool shownBefore = whole();
    while (!pending.empty()) {
        const runtime::SimTime time = pending.top().first;
        if (time >= limit) return {};

        // Every signal changing at this time changes before the terms are tested, since they all
        // change at once.
        while (!pending.empty() && pending.top().first == time) {
            SearchCursor& cursor = cursors[pending.top().second];
            const std::size_t index = pending.top().second;
            pending.pop();

            const ChangeIndex& times = cursor.store->times;
            while (cursor.next < times.size() && times[cursor.next] == time) {
                ++cursor.next;
                ++examined;
            }
            const bool holds = holdsAt(cursor, cursor.next - 1);
            holding = holding - (cursor.holds ? 1 : 0) + (holds ? 1 : 0);
            cursor.holds = holds;
            if (cursor.next < times.size()) pending.emplace(times[cursor.next], index);
        }

        const bool shown = whole();
        if (shown && !shownBefore) return {.outcome = SearchResult::Outcome::Found, .time = time};
        shownBefore = shown;
        if (examined >= allowed)
            return {.outcome = SearchResult::Outcome::Unfinished, .time = time};
    }
    return {};
}

SearchResult WaveformDatabase::previousTimeHolding(std::span<const SearchTerm> terms,
                                                   runtime::SimTime before, runtime::SimTime limit,
                                                   std::uint64_t budget,
                                                   std::span<const DigitTerm> digits) const {
    if (terms.empty()) return {};
    if (terms.size() == 1 && digits.empty())
        return previousTimeHoldingOne(terms.front(), before, limit, budget);

    // Nothing at or past the limit is known yet, so the search starts below it.
    const runtime::SimTime bound = std::min(before, limit);

    std::vector<SearchCursor> cursors(terms.size());
    std::size_t holding = 0;
    for (std::size_t index = 0; index < terms.size(); ++index) {
        SearchCursor& cursor = cursors[index];
        cursor.term = &terms[index];
        cursor.store = &storeAt(terms[index].recordIndex);
        cursor.next = static_cast<std::uint64_t>(
            std::ranges::lower_bound(cursor.store->times, bound) - cursor.store->times.begin());
        cursor.holds = cursor.next > 0 && holdsAt(cursor, cursor.next - 1);
        holding += cursor.holds ? 1 : 0;
    }

    // The cursors by the time of the change they stand on, latest first. What the signals hold
    // from the latest of them is what they hold now; stepping each back past it gives what they
    // held an instant before.
    using Pending = std::pair<runtime::SimTime, std::size_t>;
    std::priority_queue<Pending> pending;
    for (std::size_t index = 0; index < cursors.size(); ++index) {
        const SearchCursor& cursor = cursors[index];
        if (cursor.next > 0) pending.emplace(cursor.store->times[cursor.next - 1], index);
    }

    const auto whole = [&] { return holding == cursors.size() && digitsShow(cursors, digits); };

    const std::uint64_t allowed = std::max(budget, std::uint64_t{8} * terms.size());
    std::uint64_t examined = 0;
    bool shown = whole();
    while (!pending.empty()) {
        const runtime::SimTime time = pending.top().first;

        while (!pending.empty() && pending.top().first == time) {
            SearchCursor& cursor = cursors[pending.top().second];
            const std::size_t index = pending.top().second;
            pending.pop();

            const ChangeIndex& times = cursor.store->times;
            while (cursor.next > 0 && times[cursor.next - 1] == time) {
                --cursor.next;
                ++examined;
            }
            const bool held = cursor.next > 0 && holdsAt(cursor, cursor.next - 1);
            holding = holding - (cursor.holds ? 1 : 0) + (held ? 1 : 0);
            cursor.holds = held;
            if (cursor.next > 0) pending.emplace(times[cursor.next - 1], index);
        }

        const bool shownBefore = whole();
        if (shown && !shownBefore) return {.outcome = SearchResult::Outcome::Found, .time = time};
        shown = shownBefore;
        if (examined >= allowed)
            return {.outcome = SearchResult::Outcome::Unfinished, .time = time};
    }
    return {};
}

SearchResult WaveformDatabase::nextTimeHoldingOne(const SearchTerm& term, runtime::SimTime after,
                                                  runtime::SimTime limit,
                                                  std::uint64_t budget) const {
    const ChangeIndex& times = storeAt(term.recordIndex).times;
    const auto first =
        static_cast<std::uint64_t>(std::ranges::upper_bound(times, after) - times.begin());
    const auto stop =
        static_cast<std::uint64_t>(std::ranges::lower_bound(times, limit) - times.begin());
    if (first >= stop) return {};

    // As many changes as the budget allows, ending with a whole time, so that a search going on
    // from that time starts where this one stopped.
    std::uint64_t last = std::min(stop, first + std::max(budget, std::uint64_t{1}));
    while (last < stop && times[last] == times[last - 1]) ++last;

    const std::uint64_t found = firstStartIn(term, first, last);
    if (found != NoChange) return {.outcome = SearchResult::Outcome::Found, .time = times[found]};
    if (last == stop) return {};
    return {.outcome = SearchResult::Outcome::Unfinished, .time = times[last - 1]};
}

SearchResult WaveformDatabase::previousTimeHoldingOne(const SearchTerm& term,
                                                      runtime::SimTime before,
                                                      runtime::SimTime limit,
                                                      std::uint64_t budget) const {
    const ChangeIndex& times = storeAt(term.recordIndex).times;
    const auto end = static_cast<std::uint64_t>(
        std::ranges::lower_bound(times, std::min(before, limit)) - times.begin());
    if (end == 0) return {};

    // As many changes as the budget allows, beginning with a whole time, as forwards.
    const std::uint64_t allowed = std::max(budget, std::uint64_t{1});
    std::uint64_t begin = end > allowed ? end - allowed : 0;
    while (begin > 0 && times[begin] == times[begin - 1]) --begin;

    const std::uint64_t found = lastStartIn(term, begin, end);
    if (found != NoChange) return {.outcome = SearchResult::Outcome::Found, .time = times[found]};
    if (begin == 0) return {};
    return {.outcome = SearchResult::Outcome::Unfinished, .time = times[begin]};
}

std::uint64_t WaveformDatabase::firstStartIn(const SearchTerm& term, std::uint64_t from,
                                             std::uint64_t to) const {
    const SignalStore& store = storeAt(term.recordIndex);
    ENZAN_ASSERT(term.pattern.width() == store.info.width, "a pattern must fit its signal");
    ENZAN_ASSERT(from <= to && to <= store.times.size(), "a range must lie inside the changes");
    if (from == to) return NoChange;

    const ChangeIndex& times = store.times;
    const auto lastOfItsTime = [&](std::uint64_t change) {
        return change + 1 == times.size() || times[change + 1] != times[change];
    };

    // Whether the signal held the term an instant before the range: at the last change of an
    // earlier time, which is read before the walk, so that the walk holds one chunk at a time.
    std::uint64_t earlier = from;
    while (earlier > 0 && times[earlier - 1] == times[from]) --earlier;
    const BitPattern& pattern = term.pattern;
    bool held =
        earlier > 0 && pattern.matches(valueWordsOf(store, earlier - 1, term.recordIndex).data());

    // A chunk at a time, so that a change costs its comparison and nothing more.
    for (std::uint64_t change = from; change < to;) {
        const auto chunkIndex = static_cast<std::uint32_t>(change / options.chunkCapacity);
        const eir::Word* words = chunkWordsOf(term.recordIndex, chunkIndex).data();
        const std::uint64_t chunkStart = std::uint64_t{chunkIndex} * options.chunkCapacity;
        const std::uint64_t end = std::min(to, chunkStart + options.chunkCapacity);

        for (; change < end; ++change) {
            if (!lastOfItsTime(change)) continue;
            const bool holds = pattern.matches(words + ((change - chunkStart) * store.valueWords));
            if (holds && !held) return change;
            held = holds;
        }
    }
    return NoChange;
}

std::uint64_t WaveformDatabase::lastStartIn(const SearchTerm& term, std::uint64_t from,
                                            std::uint64_t to) const {
    const SignalStore& store = storeAt(term.recordIndex);
    ENZAN_ASSERT(term.pattern.width() == store.info.width, "a pattern must fit its signal");
    ENZAN_ASSERT(from <= to && to <= store.times.size(), "a range must lie inside the changes");
    if (from == to) return NoChange;

    const ChangeIndex& times = store.times;
    const auto lastOfItsTime = [&](std::uint64_t change) {
        return change + 1 == times.size() || times[change + 1] != times[change];
    };

    // Walking back, a change holding the term is a start when the time before it did not hold
    // it, which is the next change the walk examines. The last one it examines has the time before
    // it outside the range, and is settled after the walk.
    const BitPattern& pattern = term.pattern;
    std::uint64_t candidate = NoChange;
    for (std::uint64_t next = to; next > from;) {
        const auto chunkIndex = static_cast<std::uint32_t>((next - 1) / options.chunkCapacity);
        const eir::Word* words = chunkWordsOf(term.recordIndex, chunkIndex).data();
        const std::uint64_t chunkStart = std::uint64_t{chunkIndex} * options.chunkCapacity;
        const std::uint64_t begin = std::max(from, chunkStart);

        for (; next > begin; --next) {
            const std::uint64_t change = next - 1;
            if (!lastOfItsTime(change)) continue;
            const bool holds = pattern.matches(words + ((change - chunkStart) * store.valueWords));
            if (candidate != NoChange && !holds) return candidate;
            candidate = holds ? change : NoChange;
        }
    }
    if (candidate == NoChange) return NoChange;

    std::uint64_t first = candidate;
    while (first > 0 && times[first - 1] == times[candidate]) --first;
    const bool heldBefore =
        first > 0 && pattern.matches(valueWordsOf(store, first - 1, term.recordIndex).data());
    return heldBefore ? NoChange : candidate;
}

void WaveformDatabase::changesIn(std::uint32_t recordIndex, runtime::SimTime from,
                                 runtime::SimTime to, std::vector<Change>& out) const {
    const SignalStore& store = storeAt(recordIndex);
    if (from >= to) return;

    const auto first = std::ranges::lower_bound(store.times, from);
    const auto last = std::lower_bound(first, store.times.end(), to);

    for (auto position = first; position != last; ++position) {
        const auto changeIndex = static_cast<std::uint64_t>(position - store.times.begin());
        out.push_back(Change{.time = *position, .value = valueOfChange(recordIndex, changeIndex)});
    }
}

bool WaveformDatabase::rangeEquals(std::uint32_t recordIndex, std::uint64_t left,
                                   std::uint64_t right, std::uint32_t highBit,
                                   std::uint32_t lowBit) const {
    const SignalStore& store = storeAt(recordIndex);
    const auto compare = [&](eir::ConstBitRef a) {
        const eir::ConstBitRef b(valueWordsOf(store, right, recordIndex).data(), store.info.width);
        for (std::uint32_t bit = lowBit; bit <= highBit; ++bit) {
            if (a.get(bit) != b.get(bit)) return false;
        }
        return true;
    };

    // Reading the right value may bring its chunk back, which under a small budget may send the
    // left one's out, so a value in another chunk is copied first.
    if (left / options.chunkCapacity != right / options.chunkCapacity)
        return compare(valueOfChange(recordIndex, left).ref());
    return compare(
        eir::ConstBitRef(valueWordsOf(store, left, recordIndex).data(), store.info.width));
}

bool WaveformDatabase::rangeUnknown(std::uint32_t recordIndex, std::uint64_t change,
                                    std::uint32_t highBit, std::uint32_t lowBit) const {
    const SignalStore& store = storeAt(recordIndex);
    const eir::ConstBitRef value(valueWordsOf(store, change, recordIndex).data(), store.info.width);
    for (std::uint32_t bit = lowBit; bit <= highBit; ++bit) {
        const eir::Logic logic = value.get(bit);
        if (logic == eir::Logic::Unknown || logic == eir::Logic::HighZ) return true;
    }
    return false;
}

void WaveformDatabase::sample(std::uint32_t recordIndex, runtime::SimTime from, runtime::SimTime to,
                              std::uint32_t highBit, std::uint32_t lowBit,
                              std::span<Sample> out) const {
    const SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(lowBit <= highBit, "a bit range runs from low to high");
    ENZAN_ASSERT(highBit < store.info.width, "a bit range must lie inside the signal");

    // The whole signal is the cheap case and it is asked for constantly — every row that has not
    // been sliced. Recognising it here rather than at each call site keeps the callers from
    // having to know which overload is the expensive one.
    if (lowBit == 0 && highBit + 1 == store.info.width) {
        sample(recordIndex, from, to, out);
        return;
    }

    sample(recordIndex, from, to, out);

    // What the cheap pass got right: the column boundaries, and which change is in effect at
    // each. What it could not know: whether any of the changes it counted moved *these* bits.
    // So each column's count and unknown flag are recomputed from the values, and everything
    // else it worked out is kept.
    const auto sliceEquals = [&](std::uint64_t left, std::uint64_t right) {
        return rangeEquals(recordIndex, left, right, highBit, lowBit);
    };
    const auto sliceUnknown = [&](std::uint64_t change) {
        return rangeUnknown(recordIndex, change, highBit, lowBit);
    };

    for (Sample& column : out) {
        // The changes the cheap pass counted are the ones strictly inside the column, which sit
        // immediately after the change in effect at its left edge. Recovered from the sample
        // rather than searched for again, since that pass has just worked it out.
        const std::uint64_t counted = column.transitions;
        const std::uint64_t low = column.changeIndex == NoChange ? 0 : column.changeIndex + 1;
        const std::uint64_t high = low + counted;

        column.transitions = 0;

        // The change in effect at the left edge is part of what the column shows, so it counts
        // towards the unknown flag — as it does in the whole-signal pass.
        column.anyUnknown = column.changeIndex != NoChange && sliceUnknown(column.changeIndex);

        for (std::uint64_t change = low; change < high; ++change) {
            // The very first change of a record has no predecessor to differ from: it is the
            // value appearing, which is a transition of everything it covers.
            if (change == 0 || !sliceEquals(change - 1, change)) ++column.transitions;
            column.anyUnknown = column.anyUnknown || sliceUnknown(change);
        }
    }

    // `changeIndex` remains an index into the source signal, because callers can use it to
    // retrieve that complete value. It cannot identify a displayed run of this slice, though:
    // an unrelated part of the source may have changed since the last change of these bits.
    // Give the renderer a separate run identity, comparing only successive columns so this
    // remains bounded by pixels rather than by changes in the trace.
    std::uint64_t run = 0;
    std::uint64_t previous = NoChange;
    for (Sample& column : out) {
        if (column.changeIndex == NoChange) {
            column.valueRun = NoChange;
            previous = NoChange;
            continue;
        }

        if (previous != NoChange && previous != column.changeIndex
            && !sliceEquals(previous, column.changeIndex)) {
            ++run;
        }
        column.valueRun = run;
        previous = column.changeIndex;
    }
}

void WaveformDatabase::sample(std::uint32_t recordIndex, runtime::SimTime from, runtime::SimTime to,
                              std::span<Sample> out) const {
    ENZAN_ASSERT(from < to, "a sampled range must cover some time");
    ENZAN_ASSERT(!out.empty(), "sampling needs somewhere to put the result");
    ENZAN_ASSERT(out.size() <= MaxSampleColumns, "far more columns than any display has");

    const SignalStore& store = storeAt(recordIndex);

    const auto edgeAt = [&](std::uint64_t column) {
        return columnStart(from, to, out.size(), column);
    };

    // The columns are scanned in increasing time, so each binary search starts where the last
    // one ended. That is what keeps the whole pass logarithmic in the trace length rather than
    // linear in the changes it covers.
    auto searchFrom = store.times.begin();

    for (std::size_t column = 0; column < out.size(); ++column) {
        const runtime::SimTime start = edgeAt(column);
        const runtime::SimTime end = column + 1 == out.size() ? to : edgeAt(column + 1);

        const auto after = std::upper_bound(searchFrom, store.times.end(), start);
        const auto beforeEnd = std::lower_bound(after, store.times.end(), end);

        const auto low = static_cast<std::uint64_t>(after - store.times.begin());
        const auto high = static_cast<std::uint64_t>(beforeEnd - store.times.begin());

        // The change in effect at the left edge is the one before the first change after it,
        // and it is part of what the column shows, so the unknown test spans it too.
        const std::uint64_t base = low > 0 ? low - 1 : 0;

        out[column] = Sample{
            .startTime = start,
            .transitions = high - low,
            .changeIndex = low > 0 ? low - 1 : NoChange,
            .valueRun = low > 0 ? low - 1 : NoChange,
            .anyUnknown = store.times.unknownBefore(high) > store.times.unknownBefore(base),
        };

        searchFrom = beforeEnd;
    }
}

MergedColumns::MergedColumns(runtime::SimTime from, runtime::SimTime to, std::size_t columns)
    : edges(columns + 1),
      busy(columns, 0),
      quiet(columns),
      boundary(columns, 0),
      unknownSteps(columns + 1, 0),
      missingSteps(columns + 1, 0) {
    ENZAN_ASSERT(from < to, "a sampled range must cover some time");
    ENZAN_ASSERT(columns > 0, "sampling needs somewhere to put the result");
    for (std::size_t column = 0; column < columns; ++column)
        edges[column] = columnStart(from, to, columns, column);
    edges[columns] = to;
    perTime = static_cast<double>(columns) / static_cast<double>(to - from);
    std::iota(quiet.begin(), quiet.end(), std::size_t{0});
}

std::size_t MergedColumns::startingFrom(runtime::SimTime time) const noexcept {
    // The columns are all but evenly spaced, so a proportion is at most a column or two out.
    if (time <= edges.front()) return 0;
    auto column = static_cast<std::size_t>(static_cast<double>(time - edges.front()) * perTime);
    column = std::min(column, busy.size());
    while (column > 0 && edges[column - 1] >= time) --column;
    while (column < busy.size() && edges[column] < time) ++column;
    return column;
}

void MergedColumns::makeBusy(std::size_t column) {
    if (busy[column] != 0) return;
    busy[column] = 1;
    quietIsStale = true;
    if (column + 1 < busy.size()) boundary[column + 1] = 1;
}

void MergedColumns::addSpan(std::vector<std::int64_t>& steps, std::size_t first, std::size_t end) {
    if (first >= end) return;
    ++steps[first];
    --steps[end];
}

void MergedColumns::addConstant(bool unknown) {
    if (unknown) ++unknownSteps.front();
}

void MergedColumns::finish(std::span<Sample> out) const {
    ENZAN_ASSERT(out.size() == busy.size(), "a summary has one entry a column");

    std::int64_t unknown = 0;
    std::int64_t missing = 0;
    std::uint64_t run = 0;
    for (std::size_t column = 0; column < out.size(); ++column) {
        unknown += unknownSteps[column];
        missing += missingSteps[column];
        if (boundary[column] != 0) ++run;
        out[column] = Sample{
            .startTime = edges[column],
            .transitions = busy[column],
            .changeIndex = NoChange,
            .valueRun = missing > 0 ? NoChange : run,
            .anyUnknown = unknown > 0,
        };
    }
}

void WaveformDatabase::merge(std::uint32_t recordIndex, std::uint32_t highBit, std::uint32_t lowBit,
                             MergedColumns& into) const {
    const SignalStore& store = storeAt(recordIndex);
    ENZAN_ASSERT(lowBit <= highBit, "a bit range runs from low to high");
    ENZAN_ASSERT(highBit < store.info.width, "a bit range must lie inside the signal");

    const std::size_t columns = into.busy.size();

    // Most signals of a long trace shown whole start and end inside it, which needs no search.
    const auto after =
        store.times.empty() || store.times[0] > into.edges.front()
            ? store.times.begin()
            : std::upper_bound(store.times.begin(), store.times.end(), into.edges.front());
    const auto beforeEnd = store.times.empty() || store.times.back() < into.edges.back()
                               ? store.times.end()
                               : std::lower_bound(after, store.times.end(), into.edges.back());
    const auto low = static_cast<std::uint64_t>(after - store.times.begin());
    const auto high = static_cast<std::uint64_t>(beforeEnd - store.times.begin());

    if (lowBit == 0 && highBit + 1 == store.info.width) {
        mergeWhole(store.times, low, high, into);
        return;
    }

    // Busier than the columns can show: summarised a column at a time, which bounds the work.
    if (high - low > columns) {
        std::vector<Sample> part(columns);
        sample(recordIndex, into.edges.front(), into.edges.back(), highBit, lowBit, part);
        for (std::size_t column = 0; column < columns; ++column) {
            if (part[column].transitions > 0) into.makeBusy(column);
            if (part[column].anyUnknown)
                MergedColumns::addSpan(into.unknownSteps, column, column + 1);
            if (part[column].valueRun == NoChange)
                MergedColumns::addSpan(into.missingSteps, column, column + 1);
            if (column > 0 && part[column].valueRun != part[column - 1].valueRun)
                into.boundary[column] = 1;
        }
        return;
    }

    // The value in effect at the left edge, if there is one, and the column it is first seen in.
    bool held = low > 0;
    bool unknown = held && rangeUnknown(recordIndex, low - 1, highBit, lowBit);
    std::size_t since = 0;
    if (!held && low == high) {
        MergedColumns::addSpan(into.missingSteps, 0, columns);
        return;
    }

    auto searchFrom = into.edges.begin();
    for (std::uint64_t change = low; change < high; ++change) {
        const runtime::SimTime time = store.times[change];

        // The first column starting at the change or after it: the first to start with its value.
        const auto next = std::lower_bound(searchFrom, into.edges.end() - 1, time);
        searchFrom = next;
        const auto starts = static_cast<std::size_t>(next - into.edges.begin());
        const bool onEdge = starts < columns && *next == time;

        if (!held) MergedColumns::addSpan(into.missingSteps, 0, starts);

        // A change that moved none of these bits leaves the value there was.
        if (held && rangeEquals(recordIndex, change - 1, change, highBit, lowBit)) continue;

        if (!onEdge) into.makeBusy(starts - 1);
        if (starts > 0 && starts < columns) into.boundary[starts] = 1;

        if (unknown) MergedColumns::addSpan(into.unknownSteps, since, starts);
        held = true;
        unknown = rangeUnknown(recordIndex, change, highBit, lowBit);
        since = onEdge ? starts : starts - 1;
    }
    if (unknown) MergedColumns::addSpan(into.unknownSteps, since, columns);
}

void WaveformDatabase::mergeWhole(const ChangeIndex& times, std::uint64_t low, std::uint64_t high,
                                  MergedColumns& into) {
    const std::vector<runtime::SimTime>& edges = into.edges;
    const std::size_t columns = into.busy.size();
    const auto at = [&](std::uint64_t change) {
        return times.begin() + static_cast<std::ptrdiff_t>(change);
    };
    // The first column to show what changes at `time`: the first to start then, or else the one it
    // is in. A range shorter than its columns has several of them start at once.
    const auto showing = [&](runtime::SimTime time) {
        const std::size_t column = into.startingFrom(time);
        return column < columns && edges[column] == time ? column : column - 1;
    };

    if (low == 0) {
        MergedColumns::addSpan(into.missingSteps, 0,
                               low == high ? columns : into.startingFrom(times[low]));
    }

    // Where the value is unknown: a stretch of unknown changes at a time, going on from the change
    // in effect where the columns it covers end, so that there are no more steps than columns.
    for (std::uint64_t change = low > 0 ? low - 1 : 0; change < high;) {
        change = times.firstAtOrAfter(change, true);
        if (change >= high) break;
        const std::size_t first = change < low ? 0 : showing(times[change]);
        const std::uint64_t known = times.firstAtOrAfter(change, false);
        const std::size_t end = known < high ? into.startingFrom(times[known]) : columns;
        MergedColumns::addSpan(into.unknownSteps, first, end);
        if (end == columns) break;
        const auto after = std::upper_bound(at(known), at(high), edges[end]);
        change = std::max(known, static_cast<std::uint64_t>(after - times.begin()) - 1);
    }

    // Which columns it makes busy, or starts anew: asked of its changes where they are the fewer,
    // and otherwise of the columns still quiet.
    std::vector<std::size_t>& quiet = into.quiet;
    if (std::exchange(into.quietIsStale, false))
        std::erase_if(quiet, [&](std::size_t column) { return into.busy[column] != 0; });
    if (quiet.empty()) return;
    if (high - low < quiet.size()) {
        for (std::uint64_t change = low; change < high; ++change) {
            const runtime::SimTime time = times[change];
            const std::size_t column = showing(time);
            if (edges[column] == time) {
                into.boundary[column] = 1;
            } else {
                into.makeBusy(column);
            }
        }
        return;
    }
    std::uint64_t change = low;
    for (auto next = quiet.begin(); next != quiet.end();) {
        const std::size_t column = *next;
        change = static_cast<std::uint64_t>(std::lower_bound(at(change), at(high), edges[column])
                                            - times.begin());
        if (change < high && times[change] == edges[column]) {
            into.boundary[column] = 1;
            change = static_cast<std::uint64_t>(
                std::upper_bound(at(change), at(high), edges[column]) - times.begin());
        }
        if (change >= high) break;
        if (times[change] < edges[column + 1]) {
            into.makeBusy(column);
            ++next;
        } else {
            next = std::lower_bound(next, quiet.end(), showing(times[change]));
        }
    }
}

std::uint64_t WaveformDatabase::indexBytes() const noexcept {
    std::uint64_t total = 0;
    for (const SignalStore& store : signalList) total += store.times.bytes();
    return total;
}

// ---------------------------------------------------------------------------
// Residency
// ---------------------------------------------------------------------------

std::span<const eir::Word> WaveformDatabase::valueWordsOf(const SignalStore& store,
                                                          std::uint64_t changeIndex,
                                                          std::uint32_t signalRecordIndex) const {
    const auto chunkIndex = static_cast<std::uint32_t>(changeIndex / options.chunkCapacity);
    const std::size_t offset = (changeIndex % options.chunkCapacity) * store.valueWords;
    return chunkWordsOf(signalRecordIndex, chunkIndex).subspan(offset, store.valueWords);
}

std::span<const eir::Word> WaveformDatabase::chunkWordsOf(std::uint32_t recordIndex,
                                                          std::uint32_t chunkIndex) const {
    if (signalList[recordIndex].packed()) return unpackedWordsOf(recordIndex, chunkIndex);
    hold(recordIndex, chunkIndex);
    return signalList[recordIndex].chunks[chunkIndex].values;
}

void WaveformDatabase::hold(std::uint32_t recordIndex, std::uint32_t chunkIndex) const {
    if (signalList[recordIndex].chunks[chunkIndex].resident) {
        touch(recordIndex, chunkIndex);
    } else {
        reload(recordIndex, chunkIndex);
    }
}

std::span<const eir::Word> WaveformDatabase::unpackedWordsOf(std::uint32_t recordIndex,
                                                             std::uint32_t chunkIndex) const {
    const SignalStore& store = signalList[recordIndex];
    const Chunk& chunk = store.chunks[chunkIndex];
    if (chunk.isUnpacked) {
        unpackedChunks.splice(unpackedChunks.begin(), unpackedChunks, chunk.unpackedPosition);
        return chunk.unpackedPosition->words;
    }

    hold(recordIndex, chunkIndex);
    const std::uint64_t first = std::uint64_t{chunkIndex} * options.chunkCapacity;
    const std::uint64_t changes =
        std::min<std::uint64_t>(store.times.size() - first, options.chunkCapacity);
    Unpacked copy{.recordIndex = recordIndex, .chunkIndex = chunkIndex, .words = {}};
    copy.words.reserve(static_cast<std::size_t>(changes) * store.valueWords);
    for (std::uint64_t within = 0; within < changes; ++within) {
        const auto [known, unknown] = packedValue(store, chunk, within);
        copy.words.push_back(known);
        copy.words.push_back(unknown);
    }

    unpackedBytes += copy.words.size() * BytesPerWord;
    unpackedChunks.push_front(std::move(copy));
    chunk.unpackedPosition = unpackedChunks.begin();
    chunk.isUnpacked = true;

    // The one just made stays, whatever the limit, since it is about to be read.
    while (unpackedBytes > options.memoryBudgetBytes / 8 && unpackedChunks.size() > 1) {
        const Unpacked& oldest = unpackedChunks.back();
        dropUnpacked(signalList[oldest.recordIndex].chunks[oldest.chunkIndex]);
    }
    return chunk.unpackedPosition->words;
}

void WaveformDatabase::dropUnpacked(const Chunk& chunk) const {
    unpackedBytes -= chunk.unpackedPosition->words.size() * BytesPerWord;
    unpackedChunks.erase(chunk.unpackedPosition);
    chunk.isUnpacked = false;
    ++evictions;
}

void WaveformDatabase::touch(std::uint32_t recordIndex, std::uint32_t chunkIndex) const {
    const Chunk& chunk = signalList[recordIndex].chunks[chunkIndex];
    if (!chunk.evictable) return;
    residentChunks.splice(residentChunks.begin(), residentChunks, chunk.lruPosition);
}

void WaveformDatabase::reload(std::uint32_t recordIndex, std::uint32_t chunkIndex) const {
    const Chunk& chunk = signalList[recordIndex].chunks[chunkIndex];

    ENZAN_ASSERT(chunk.fileOffset != Chunk::NotSpilled, "a chunk was freed without being written");

    const std::uint64_t bytes = std::uint64_t{chunk.sealedWords} * BytesPerWord;

    // Room is made before the read rather than after it, so that enforcing the budget cannot
    // evict the chunk this call is in the middle of bringing back.
    while (residentBytes + bytes > options.memoryBudgetBytes && !residentChunks.empty()) {
        const auto victim = std::prev(residentChunks.end());
        spill(victim->first, victim->second);
    }

    chunk.values.resize(bytes / BytesPerWord);

    const ssize_t read =
        ::pread(scratchFd, chunk.values.data(), bytes, static_cast<off_t>(chunk.fileOffset));
    ENZAN_ASSERT(read >= 0 && std::cmp_equal(read, bytes),
                 "the waveform scratch file could not be read back");
    (void)read;

    chunk.resident = true;
    residentBytes += bytes;
    residentChunks.emplace_front(recordIndex, chunkIndex);
    chunk.lruPosition = residentChunks.begin();
    chunk.evictable = true;
}

void WaveformDatabase::enforceBudget() const {
    while (residentBytes > options.memoryBudgetBytes && !residentChunks.empty()) {
        const auto victim = std::prev(residentChunks.end());
        spill(victim->first, victim->second);
    }
}

void WaveformDatabase::spill(std::uint32_t recordIndex, std::uint32_t chunkIndex) const {
    const Chunk& chunk = signalList[recordIndex].chunks[chunkIndex];

    residentChunks.erase(chunk.lruPosition);
    chunk.evictable = false;

    if (!openScratchFile()) {
        // Without a scratch file the only alternative to holding the data is losing it, and
        // losing a waveform silently is worse than exceeding a budget. The chunk stays
        // resident and simply leaves the eviction order, so it is not reconsidered.
        return;
    }

    const std::uint64_t bytes = std::uint64_t{chunk.sealedWords} * BytesPerWord;

    // A sealed chunk's values never change, so a chunk that has been written once keeps its
    // region for the life of the database and re-evicting it costs no I/O at all.
    if (chunk.fileOffset == Chunk::NotSpilled) {
        chunk.fileOffset = scratchSize;
        scratchSize += bytes;
        spilledBytes += bytes;

        const ssize_t written =
            ::pwrite(scratchFd, chunk.values.data(), bytes, static_cast<off_t>(chunk.fileOffset));
        if (written < 0 || std::cmp_not_equal(written, bytes)) {
            // The write failed — a full filesystem is the usual reason. Keep the chunk in
            // memory and forget the region, rather than freeing data that cannot be read back.
            chunk.fileOffset = Chunk::NotSpilled;
            spilledBytes -= bytes;
            return;
        }
    }

    chunk.values.clear();
    chunk.values.shrink_to_fit();
    chunk.resident = false;
    residentBytes -= bytes;
    ++evictions;
}

bool WaveformDatabase::openScratchFile() const {
    if (scratchFd >= 0) return true;
    if (scratchTried) return false;
    scratchTried = true;

    std::filesystem::path directory = options.spillDirectory;
    if (directory.empty()) {
        std::error_code ignored;
        directory = std::filesystem::temp_directory_path(ignored);
        if (directory.empty()) return false;
    }

    std::string pattern = (directory / "enzan-wave-XXXXXX").string();
    scratchFd = ::mkstemp(pattern.data());
    if (scratchFd < 0) return false;

    // Unlinked immediately: the file is scratch space with no value outside this process, and
    // unlinking now means it cannot survive a crash and fill the user's temporary directory.
    ::unlink(pattern.c_str());
    return true;
}

} // namespace enzan::wavedb

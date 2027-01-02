// SPDX-License-Identifier: GPL-3.0-or-later

#include "wavedb/ChangeIndex.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <utility>

namespace enzan::wavedb {

namespace {

template<typename Number>
runtime::SimTime numberAt(const std::byte* numbers, std::uint64_t position) noexcept {
    Number number = 0;
    std::memcpy(&number, numbers + (position * sizeof(Number)), sizeof(Number));
    return number;
}

/// `dividend` by `divisor`, and the remainder. Two numbers of 32 bits, which times within a block
/// mostly are, are divided as such: the processors Enzan runs on take several times as long over
/// wider ones, whatever they hold.
std::pair<runtime::SimTime, runtime::SimTime> divided(runtime::SimTime dividend,
                                                      runtime::SimTime divisor) noexcept {
    if (((dividend | divisor) >> 32U) != 0) return {dividend / divisor, dividend % divisor};
    const auto narrowDividend = static_cast<std::uint32_t>(dividend);
    const auto narrowDivisor = static_cast<std::uint32_t>(divisor);
    return {narrowDividend / narrowDivisor, narrowDividend % narrowDivisor};
}

template<typename Number>
std::unique_ptr<std::byte[]> packed(std::span<const runtime::SimTime> times,
                                    runtime::SimTime step) {
    auto numbers = std::make_unique<std::byte[]>(times.size() * sizeof(Number));
    for (std::size_t position = 0; position < times.size(); ++position) {
        const auto number =
            static_cast<Number>(divided(times[position] - times.front(), step).first);
        std::memcpy(numbers.get() + (position * sizeof(Number)), &number, sizeof(Number));
    }
    return numbers;
}

std::uint64_t countBelow(std::span<const std::uint64_t> bits, std::uint64_t end) noexcept {
    std::uint64_t count = 0;
    for (std::uint64_t word = 0; word < end / 64; ++word)
        count += static_cast<std::uint64_t>(std::popcount(bits[word]));
    if (end % 64 != 0) {
        const std::uint64_t mask = (std::uint64_t{1} << (end % 64)) - 1;
        count += static_cast<std::uint64_t>(std::popcount(bits[end / 64] & mask));
    }
    return count;
}

} // namespace

runtime::SimTime ChangeIndex::Block::timeAt(std::uint64_t within) const noexcept {
    switch (multipleBytes) {
    case 0: return base + (step * within);
    case 1: return base + (step * numberAt<std::uint8_t>(multiples.get(), within));
    case 2: return base + (step * numberAt<std::uint16_t>(multiples.get(), within));
    case 4: return base + (step * numberAt<std::uint32_t>(multiples.get(), within));
    default: return base + (step * numberAt<std::uint64_t>(multiples.get(), within));
    }
}

void ChangeIndex::append(runtime::SimTime time, bool unknown) {
    const std::size_t within = tail.size();
    tail.push_back(time);
    if (unknown) tailUnknown[within / 64] |= std::uint64_t{1} << (within % 64);
    if (tail.size() == BlockChanges) seal();
}

void ChangeIndex::seal() {
    Block block;
    block.base = tail.front();

    // The widest step every time of the block is a whole number of from the first.
    for (const runtime::SimTime time : tail) {
        const runtime::SimTime offset = time - block.base;
        if (block.step == 0 || divided(offset, block.step).second != 0)
            block.step = std::gcd(block.step, offset);
    }

    bool steady = true;
    for (std::size_t position = 1; position < tail.size() && steady; ++position)
        steady = tail[position] - tail[position - 1] == block.step;
    if (!steady) {
        const runtime::SimTime largest = (tail.back() - block.base) / block.step;
        if (largest <= std::numeric_limits<std::uint8_t>::max()) {
            block.multipleBytes = 1;
            block.multiples = packed<std::uint8_t>(tail, block.step);
        } else if (largest <= std::numeric_limits<std::uint16_t>::max()) {
            block.multipleBytes = 2;
            block.multiples = packed<std::uint16_t>(tail, block.step);
        } else if (largest <= std::numeric_limits<std::uint32_t>::max()) {
            block.multipleBytes = 4;
            block.multiples = packed<std::uint32_t>(tail, block.step);
        } else {
            block.multipleBytes = 8;
            block.multiples = packed<std::uint64_t>(tail, block.step);
        }
    }

    const std::uint64_t unknown = countBelow(tailUnknown, BlockChanges);
    block.unknownBefore = unknownBeforeTail;
    block.allUnknown = unknown == BlockChanges;
    if (unknown != 0 && !block.allUnknown)
        block.unknown = std::make_unique<UnknownBits>(tailUnknown);

    blocks.push_back(std::move(block));
    tail.clear();
    tailUnknown.fill(0);
    unknownBeforeTail += unknown;
}

std::uint64_t ChangeIndex::unknownBefore(std::uint64_t change) const noexcept {
    ENZAN_ASSERT(change <= size(), "no such value change");
    const std::uint64_t within = change % BlockChanges;
    if (change / BlockChanges >= blocks.size())
        return unknownBeforeTail + countBelow(tailUnknown, within);
    const Block& block = blocks[change / BlockChanges];
    if (block.allUnknown) return block.unknownBefore + within;
    return block.unknownBefore + (block.unknown ? countBelow(*block.unknown, within) : 0);
}

std::uint64_t ChangeIndex::firstAtOrAfter(std::uint64_t from, bool unknown) const noexcept {
    const auto countBefore = [&](std::uint64_t change) {
        const std::uint64_t unknowns = unknownBefore(change);
        return unknown ? unknowns : change - unknowns;
    };

    // Halved down to the first change with which the count has grown.
    const std::uint64_t count = countBefore(from);
    std::uint64_t low = from;
    std::uint64_t high = size();
    while (low < high) {
        const std::uint64_t middle = low + ((high - low) / 2);
        if (countBefore(middle + 1) > count) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

std::uint64_t ChangeIndex::bytes() const noexcept {
    std::uint64_t total =
        (blocks.size() * sizeof(Block)) + (tail.size() * sizeof(runtime::SimTime));
    for (const Block& block : blocks) {
        total += BlockChanges * block.multipleBytes;
        if (block.unknown) total += sizeof(UnknownBits);
    }
    return total;
}

} // namespace enzan::wavedb

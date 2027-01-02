// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/Assert.h"
#include "runtime/Time.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <vector>

namespace enzan::wavedb {

/// When each change of one signal happened, and which of them were to a value with an X or Z bit.
///
/// Read as a sorted array of times, which it stands in for: a time is found in it by binary
/// search, and read by index, at a constant cost. It is resident for the whole of a run, so its
/// size is what bounds how long a run of a large design can be shown. The times are kept in blocks,
/// each as multiples of the one step its times have in common: the signals of a clocked design
/// change on multiples of the clock's period, so a time mostly takes two bytes rather than eight,
/// and nothing where the signal changes at a steady rate. The unknown changes are kept as a count
/// to the start of each block, and a bit a change only in a block that has both kinds.
class ChangeIndex {
public:
    /// A random-access iterator over the times, for the searches of `<algorithm>`.
    class Iterator {
    public:
        // NOLINTBEGIN(readability-identifier-naming): the standard library looks for these names.
        using iterator_category = std::random_access_iterator_tag;
        using value_type = runtime::SimTime;
        using difference_type = std::ptrdiff_t;
        using pointer = void;
        using reference = runtime::SimTime;
        // NOLINTEND(readability-identifier-naming)

        Iterator() noexcept = default;

        Iterator(const ChangeIndex& of, std::uint64_t at) noexcept : index(&of), position(at) {}

        [[nodiscard]] runtime::SimTime operator*() const noexcept { return (*index)[position]; }

        [[nodiscard]] runtime::SimTime operator[](difference_type offset) const noexcept {
            return *(*this + offset);
        }

        Iterator& operator+=(difference_type offset) noexcept {
            position += static_cast<std::uint64_t>(offset);
            return *this;
        }

        Iterator& operator-=(difference_type offset) noexcept { return *this += -offset; }

        Iterator& operator++() noexcept { return *this += 1; }

        Iterator& operator--() noexcept { return *this += -1; }

        Iterator operator++(int) noexcept {
            const Iterator before = *this;
            ++*this;
            return before;
        }

        Iterator operator--(int) noexcept {
            const Iterator before = *this;
            --*this;
            return before;
        }

        friend Iterator operator+(Iterator from, difference_type offset) noexcept {
            return from += offset;
        }

        friend Iterator operator+(difference_type offset, Iterator from) noexcept {
            return from += offset;
        }

        friend Iterator operator-(Iterator from, difference_type offset) noexcept {
            return from -= offset;
        }

        friend difference_type operator-(const Iterator& left, const Iterator& right) noexcept {
            return static_cast<difference_type>(left.position - right.position);
        }

        friend bool operator==(const Iterator& left, const Iterator& right) noexcept {
            return left.position == right.position;
        }

        friend auto operator<=>(const Iterator& left, const Iterator& right) noexcept {
            return left.position <=> right.position;
        }

    private:
        const ChangeIndex* index = nullptr;
        std::uint64_t position = 0;
    };

    /// Appends a change at `time`, no earlier than the last.
    void append(runtime::SimTime time, bool unknown);

    [[nodiscard]] std::uint64_t size() const noexcept {
        return (std::uint64_t{blocks.size()} * BlockChanges) + tail.size();
    }

    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    [[nodiscard]] runtime::SimTime operator[](std::uint64_t change) const noexcept {
        ENZAN_ASSERT(change < size(), "no such value change");
        const std::uint64_t block = change / BlockChanges;
        const std::uint64_t within = change % BlockChanges;
        return block < blocks.size() ? blocks[block].timeAt(within) : tail[within];
    }

    [[nodiscard]] runtime::SimTime back() const noexcept { return (*this)[size() - 1]; }

    [[nodiscard]] Iterator begin() const noexcept { return {*this, 0}; }

    [[nodiscard]] Iterator end() const noexcept { return {*this, size()}; }

    /// How many of the changes before `change` were to a value with an X or Z bit, so that a range
    /// of changes is asked of by a subtraction. `change` may be one past the last.
    [[nodiscard]] std::uint64_t unknownBefore(std::uint64_t change) const noexcept;

    /// Whether `change` was to a value with an X or Z bit.
    [[nodiscard]] bool unknownAt(std::uint64_t change) const noexcept {
        ENZAN_ASSERT(change < size(), "no such value change");
        const std::uint64_t block = change / BlockChanges;
        const std::uint64_t within = change % BlockChanges;
        const UnknownBits* bits = &tailUnknown;
        if (block < blocks.size()) {
            if (!blocks[block].unknown) return blocks[block].allUnknown;
            bits = blocks[block].unknown.get();
        }
        return (((*bits)[within / 64] >> (within % 64)) & 1U) != 0;
    }

    /// The first change at or after `from` whose value has an X or Z bit, or with `unknown` false
    /// the first whose value has none. `size()` when there is no such change.
    [[nodiscard]] std::uint64_t firstAtOrAfter(std::uint64_t from, bool unknown) const noexcept;

    /// Bytes of storage the index occupies.
    [[nodiscard]] std::uint64_t bytes() const noexcept;

private:
    static constexpr std::uint64_t BlockChanges = 256;

    /// One bit for each change of a block, set where its value has an X or Z bit.
    using UnknownBits = std::array<std::uint64_t, BlockChanges / 64>;

    /// `BlockChanges` changes, complete and never changed again.
    struct Block {
        /// The time of change `i` is `base + step * m`, with `m` the `i`th number of `multiples`,
        /// `multipleBytes` wide, or `i` itself where there are none.
        runtime::SimTime base = 0;
        runtime::SimTime step = 0;
        std::unique_ptr<std::byte[]> multiples;

        /// Null where the block's changes are all known, or all unknown.
        std::unique_ptr<UnknownBits> unknown;

        /// How many changes before the block were unknown.
        std::uint64_t unknownBefore = 0;

        std::uint8_t multipleBytes = 0;
        bool allUnknown = false;

        [[nodiscard]] runtime::SimTime timeAt(std::uint64_t within) const noexcept;
    };

    /// Packs the full tail into a block and empties it.
    void seal();

    std::vector<Block> blocks;

    /// The changes since the last full block, as they came.
    std::vector<runtime::SimTime> tail;
    UnknownBits tailUnknown{};
    std::uint64_t unknownBeforeTail = 0;
};

} // namespace enzan::wavedb

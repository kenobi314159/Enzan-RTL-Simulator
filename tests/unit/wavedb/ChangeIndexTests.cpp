// SPDX-License-Identifier: GPL-3.0-or-later

#include "wavedb/ChangeIndex.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

namespace {

using enzan::wavedb::ChangeIndex;

/// The changes of one signal, as the index is given them and as plain arrays.
struct Trace {
    std::vector<std::uint64_t> times;
    std::vector<bool> unknown;
    ChangeIndex index;

    void append(std::uint64_t time, bool isUnknown) {
        times.push_back(time);
        unknown.push_back(isUnknown);
        index.append(time, isUnknown);
    }
};

/// Holds every question the index answers to what the plain arrays say.
void expectSame(const Trace& trace) {
    const ChangeIndex& index = trace.index;
    ASSERT_EQ(index.size(), trace.times.size());
    ASSERT_TRUE(std::ranges::equal(index, trace.times));

    std::uint64_t unknowns = 0;
    for (std::size_t change = 0; change < trace.times.size(); ++change) {
        ASSERT_EQ(index[change], trace.times[change]) << change;
        ASSERT_EQ(index.unknownAt(change), trace.unknown[change]) << change;
        ASSERT_EQ(index.unknownBefore(change), unknowns) << change;
        if (trace.unknown[change]) ++unknowns;
    }
    ASSERT_EQ(index.unknownBefore(index.size()), unknowns);

    for (const bool sought : {false, true}) {
        std::uint64_t next = trace.times.size();
        ASSERT_EQ(index.firstAtOrAfter(next, sought), next);
        for (std::size_t change = trace.times.size(); change-- > 0;) {
            if (trace.unknown[change] == sought) next = change;
            ASSERT_EQ(index.firstAtOrAfter(change, sought), next) << change;
        }
    }

    for (const std::uint64_t time : trace.times) {
        for (const std::uint64_t near : {time - 1, time, time + 1}) {
            ASSERT_EQ(std::ranges::lower_bound(index, near) - index.begin(),
                      std::ranges::lower_bound(trace.times, near) - trace.times.begin());
            ASSERT_EQ(std::ranges::upper_bound(index, near) - index.begin(),
                      std::ranges::upper_bound(trace.times, near) - trace.times.begin());
        }
    }
}

TEST(ChangeIndexTests, AnIndexReadsAsTheTimesAndTheUnknownChangesItWasGiven) {
    // Steps that take each of the widths a block's times may be stored at, and two changes at one
    // time, which a deposit between runs records.
    std::mt19937 random(20270102);
    for (const std::uint64_t step : {0ULL, 1ULL, 5000ULL, 1'000'000'007ULL}) {
        for (const std::uint64_t most : {1ULL, 2ULL, 300ULL, 10'000'000ULL, 1ULL << 33U}) {
            for (const std::uint32_t unknownOf : {0U, 1U, 3U, 400U}) {
                SCOPED_TRACE(testing::Message()
                             << step << " by up to " << most << ", one unknown in " << unknownOf);
                Trace trace;
                std::uint64_t time = 7;
                for (int change = 0; change < 1000; ++change) {
                    trace.append(time, unknownOf != 0 && random() % unknownOf == 0);
                    time += step * (random() % most);
                }
                expectSame(trace);
            }
        }
    }
}

TEST(ChangeIndexTests, ASteadySignalsTimesTakeNextToNothing) {
    Trace clock;
    for (std::uint64_t edge = 0; edge < 100'000; ++edge) clock.append(5000 * edge, edge == 0);
    expectSame(clock);
    EXPECT_LT(clock.index.bytes(), 100'000U);
}

TEST(ChangeIndexTests, TheTimesOfAClockedSignalTakeAByteOrTwoEach) {
    std::mt19937 random(1);
    Trace signal;
    for (std::uint64_t edge = 0; edge < 200'000; ++edge)
        if (random() % 2 == 0) signal.append((10'000 * edge) + 5000, false);
    EXPECT_LT(signal.index.bytes(), 3 * signal.index.size());
}

TEST(ChangeIndexTests, AnEmptyIndexHoldsNothing) {
    const ChangeIndex index;
    EXPECT_TRUE(index.empty());
    EXPECT_EQ(index.begin(), index.end());
    EXPECT_EQ(index.unknownBefore(0), 0U);
    EXPECT_EQ(index.bytes(), 0U);
}

} // namespace

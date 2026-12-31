// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/VhdlImage.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>

namespace {

using enzan::formattedReal;
using enzan::realImage;
using enzan::timeImage;

TEST(VhdlImage, ARealHasOneDigitBeforeItsPointAndNoZeroExponent) {
    EXPECT_EQ(realImage(0.0), "0.0");
    EXPECT_EQ(realImage(1.5), "1.5");
    EXPECT_EQ(realImage(-3.0), "-3.0");
    EXPECT_EQ(realImage(0.1), "1.0e-1");
    EXPECT_EQ(realImage(123456.0), "1.23456e5");
    EXPECT_EQ(realImage(-1.0e20), "-1.0e20");
    EXPECT_EQ(realImage(1.0 / 3.0), "3.333333333333333e-1");
    EXPECT_EQ(realImage(1.0e-100), "1.0e-100");
}

TEST(VhdlImage, ARealWithDigitsHasThatManyAfterItsPoint) {
    EXPECT_EQ(realImage(0.5, 3), "0.500");
    EXPECT_EQ(realImage(-1.0 / 3.0, 2), "-0.33");
    EXPECT_EQ(realImage(0.1, 0), "1.0e-1");
}

TEST(VhdlImage, ARealIsWrittenAsAFormatOfPrintfHasIt) {
    EXPECT_EQ(formattedReal(1.5, "%f"), "1.500000");
    EXPECT_EQ(formattedReal(98.765, "%3.2f"), "98.77");
    EXPECT_EQ(formattedReal(1.5, "%8.2f|"), std::nullopt);
    EXPECT_EQ(formattedReal(1.5, "%8.2f"), "    1.50");
    EXPECT_EQ(formattedReal(1.5, "%-8.1f"), "1.5     ");
    EXPECT_EQ(formattedReal(-1.5, "%08.2f"), "-0001.50");
    EXPECT_EQ(formattedReal(1.5, "%+.0e"), "+2e+00");
    EXPECT_EQ(formattedReal(100000.0, "%g"), "100000");
    EXPECT_EQ(formattedReal(1.5, "% .f"), " 2");
}

TEST(VhdlImage, WhatIsNotAFormatOfARealIsRefused) {
    for (const char* format : {"", "f", "%", "%d", "%s", "%.2", "%f%f", "%99999f", "%.x"})
        EXPECT_EQ(formattedReal(1.5, format), std::nullopt) << format;
}

TEST(VhdlImage, ATimeIsCountedExactlyInItsUnit) {
    constexpr std::int64_t Nanosecond = 1'000'000;
    EXPECT_EQ(timeImage(12'500'000, Nanosecond), "12.5 ns");
    EXPECT_EQ(timeImage(0, Nanosecond), "0 ns");
    EXPECT_EQ(timeImage(1, Nanosecond), "0.000001 ns");
    EXPECT_EQ(timeImage(-1'500'000, Nanosecond), "-1.5 ns");
    EXPECT_EQ(timeImage(90'000'000'000'000'000, 60'000'000'000'000'000), "1.5 min");
    EXPECT_EQ(timeImage(1'200'000'000'000'000'000, 3'600'000'000'000'000'000),
              "0.33333333333333333 hr");
    EXPECT_EQ(timeImage(std::numeric_limits<std::int64_t>::min(), 1), "-9223372036854775808 fs");
}

TEST(VhdlImage, WhatIsNotAUnitCountsAsFemtoseconds) {
    EXPECT_EQ(timeImage(42, 7), "42 fs");
}

} // namespace

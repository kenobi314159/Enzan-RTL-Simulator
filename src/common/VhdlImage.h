// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace enzan {

/// What VHDL's `'image` and `to_string` make of a real, which the VHDL frontend computes for a
/// static value and the runtime for any other: the shortest decimal that reads back as `value`, one
/// digit before its point, and an exponent unless it is 0, as GHDL has it. IEEE 1076
/// section 5.2.5.1 leaves the number of digits open.
[[nodiscard]] std::string realImage(double value);

/// `value` with `digits` digits after its point, or its `realImage` when that is 0: `to_string` of
/// a real and std.textio's `write` of one, given how many.
[[nodiscard]] std::string realImage(double value, std::uint64_t digits);

/// `value` as `format`, a conversion of C's printf for a double such as `%3.2f`, writes it, which
/// is `to_string` of a real given a format (IEEE 1076 section 16.3); nothing when it is not one.
[[nodiscard]] std::optional<std::string> formattedReal(double value, std::string_view format);

/// The time `femtoseconds` counted in `unit`, itself femtoseconds, with the unit's name after it:
/// `12.5 ns`. That is `to_string` of a time and std.textio's `write` of one, given a unit. One that
/// is not a unit of `time` counts as fs.
[[nodiscard]] std::string timeImage(std::int64_t femtoseconds, std::int64_t unit);

} // namespace enzan

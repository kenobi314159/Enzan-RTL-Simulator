// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/VhdlImage.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <string_view>
#include <utility>

namespace enzan {

namespace {

/// The units of `time` and how many femtoseconds each is.
constexpr std::array<std::pair<std::int64_t, std::string_view>, 8> TimeUnits{
    {{1, "fs"},
     {1'000, "ps"},
     {1'000'000, "ns"},
     {1'000'000'000, "us"},
     {1'000'000'000'000, "ms"},
     {1'000'000'000'000'000, "sec"},
     {60'000'000'000'000'000, "min"},
     {3'600'000'000'000'000'000, "hr"}}};

/// How many digits after the point a time shows at most. Every unit up to a second divides the ones
/// above it in no more than 15; a minute's and an hour's fractions may never end.
constexpr int TimeDigits = 17;

} // namespace

std::string realImage(double value) {
    if (!std::isfinite(value)) return std::format("{}", value);
    std::array<char, 32> buffer{};
    const std::to_chars_result written = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                                       value, std::chars_format::scientific);
    const std::string_view text(buffer.data(), written.ptr);

    // `1.5e+00`, `1e-07`: a point always, and the exponent without a plus or leading zeros.
    const std::size_t mark = text.find('e');
    std::string image(text.substr(0, mark));
    if (image.find('.') == std::string::npos) image += ".0";
    std::string_view exponent = text.substr(mark + 1);
    const bool negative = exponent.front() == '-';
    exponent.remove_prefix(1);
    exponent.remove_prefix(std::min(exponent.find_first_not_of('0'), exponent.size()));
    if (!exponent.empty()) image += std::format("e{}{}", negative ? "-" : "", exponent);
    return image;
}

std::string realImage(double value, std::uint64_t digits) {
    if (digits == 0) return realImage(value);
    // More digits than any double has say nothing.
    return std::format("{:.{}f}", value, std::min<std::uint64_t>(digits, 1100));
}

std::optional<std::string> formattedReal(double value, std::string_view format) {
    // `%`, flags, a width, a precision and the conversion, whose letters std::format shares.
    if (!format.starts_with('%')) return std::nullopt;
    format.remove_prefix(1);
    bool left = false;
    bool zeros = false;
    bool alternate = false;
    std::string_view sign;
    for (; !format.empty()
           && std::string_view("-+ 0#").find(format.front()) != std::string_view::npos;
         format.remove_prefix(1)) {
        switch (format.front()) {
        case '-': left = true; break;
        case '0': zeros = true; break;
        case '#': alternate = true; break;
        case '+': sign = "+"; break;
        default:
            if (sign.empty()) sign = " ";
            break;
        }
    }
    const auto number = [&format]() -> std::optional<unsigned> {
        unsigned count = 0;
        const std::from_chars_result read =
            std::from_chars(format.data(), format.data() + format.size(), count);
        if (read.ec != std::errc() || count > 1100) return std::nullopt;
        format.remove_prefix(static_cast<std::size_t>(read.ptr - format.data()));
        return count;
    };
    const auto digit = [&format] {
        return !format.empty() && format.front() >= '0' && format.front() <= '9';
    };
    std::string width;
    if (digit()) {
        const std::optional<unsigned> given = number();
        if (!given) return std::nullopt;
        width = std::to_string(*given);
    }
    unsigned precision = 6;
    if (format.starts_with('.')) {
        format.remove_prefix(1);
        const std::optional<unsigned> given = digit() ? number() : std::optional(0U);
        if (!given) return std::nullopt;
        precision = *given;
    }
    if (format.size() != 1
        || std::string_view("eEfFgG").find(format.front()) == std::string_view::npos)
        return std::nullopt;
    // Zeros are written only where no alignment is asked for
    std::string_view alignment = zeros ? "" : ">";
    if (left) alignment = "<";
    const std::string spec =
        std::format("{{:{}{}{}{}{}.{}{}}}", alignment, sign, alternate ? "#" : "",
                    zeros && !left ? "0" : "", width, precision, format);
    return std::vformat(spec, std::make_format_args(value));
}

std::string timeImage(std::int64_t femtoseconds, std::int64_t unit) {
    const auto* found =
        std::ranges::find(TimeUnits, unit, &std::pair<std::int64_t, std::string_view>::first);
    if (found == TimeUnits.end()) found = TimeUnits.begin();
    const auto scale = static_cast<std::uint64_t>(found->first);

    // Exact, by long division. The remainder times ten fits, an hour being less than a fifth of
    // what 64 bits hold.
    const std::uint64_t magnitude =
        femtoseconds < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(femtoseconds)
                         : static_cast<std::uint64_t>(femtoseconds);
    std::string image = std::format("{}{}", femtoseconds < 0 ? "-" : "", magnitude / scale);
    std::uint64_t remainder = magnitude % scale;
    if (remainder != 0) image += '.';
    for (int digit = 0; remainder != 0 && digit < TimeDigits; ++digit) {
        __extension__ using Wide = unsigned __int128;
        const Wide next = static_cast<Wide>(remainder) * 10;
        image += static_cast<char>('0' + static_cast<int>(next / scale));
        remainder = static_cast<std::uint64_t>(next % scale);
    }
    return image + ' ' + std::string(found->second);
}

} // namespace enzan

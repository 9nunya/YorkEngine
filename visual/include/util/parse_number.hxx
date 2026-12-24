#ifndef YORK_UTIL_PARSE_NUMBER_HXX
#define YORK_UTIL_PARSE_NUMBER_HXX

#include <charconv>
#include <concepts>

#if defined(__APPLE__)
#include <cmath>
#include <cstdlib>
#include <string>
#include <xlocale.h>
#endif

namespace york::util {
    // std::from_chars for a decimal float or double. Apple's standard library
    // has that only from macOS 26 on; before it, the C parser does the same
    // job in the "C" locale, whatever the user's decimal separator is.
    template <std::floating_point T>
    [[nodiscard]] std::from_chars_result parseNumber(const char *first, const char *last, T &value) {
#if defined(__APPLE__)
        // What strtod takes and from_chars does not: leading spaces, a plus
        // sign, hexadecimal. Only the characters of a decimal are handed over.
        const auto digit = [](const char c) { return c >= '0' && c <= '9'; };
        const char *end = first;
        bool digits = false;
        if (end != last && *end == '-') ++end;
        for (; end != last && digit(*end); ++end) digits = true;
        if (end != last && *end == '.')
            for (++end; end != last && digit(*end); ++end) digits = true;
        if (!digits) return {first, std::errc::invalid_argument};
        if (end != last && (*end == 'e' || *end == 'E')) {
            const char *exponent = end + 1;
            if (exponent != last && (*exponent == '-' || *exponent == '+')) ++exponent;
            if (exponent != last && digit(*exponent)) {
                while (exponent != last && digit(*exponent)) ++exponent;
                end = exponent;
            }
        }
        const std::string text{first, end};
        T parsed{};
        if constexpr (std::same_as<T, float>)
            parsed = ::strtof_l(text.c_str(), nullptr, nullptr);
        else
            parsed = static_cast<T>(::strtod_l(text.c_str(), nullptr, nullptr));
        if (!std::isfinite(parsed)) return {end, std::errc::result_out_of_range};
        value = parsed;
        return {end, std::errc{}};
#else
        return std::from_chars(first, last, value);
#endif
    }
}

#endif // YORK_UTIL_PARSE_NUMBER_HXX

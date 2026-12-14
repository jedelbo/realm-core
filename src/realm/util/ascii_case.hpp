// Copyright 2026 Jørgen Edelbo
// SPDX-License-Identifier: Apache-2.0

#ifndef REALM_UTIL_ASCII_CASE_HPP
#define REALM_UTIL_ASCII_CASE_HPP

#include <string>
#include <string_view>

namespace realm::util {

// Case of ASCII letters only, independent of the locale. Realm paths on the
// sync server are compared and stored in lower case, because on a
// case-insensitive filesystem paths that differ only by case name the same
// file.

constexpr char to_lower_ascii(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

inline std::string to_lower_ascii(std::string_view s)
{
    std::string result(s);
    for (char& c : result)
        c = to_lower_ascii(c);
    return result;
}

constexpr bool equal_ignoring_ascii_case(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (to_lower_ascii(a[i]) != to_lower_ascii(b[i]))
            return false;
    }
    return true;
}

} // namespace realm::util

#endif // REALM_UTIL_ASCII_CASE_HPP

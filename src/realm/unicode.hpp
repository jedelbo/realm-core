/*************************************************************************
 *
 * Copyright 2016 Realm Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 **************************************************************************/

#ifndef REALM_UNICODE_HPP
#define REALM_UNICODE_HPP

#include <cstdint>
#include <memory>
#include <string>

#include <realm/string_data.hpp>
#include <realm/util/features.h>
#include <realm/utilities.hpp>


namespace realm {

// Return size in bytes of utf8 character. No error checking
size_t sequence_length(char lead);

// Limitations for case insensitive string search
// Case insensitive search (equal, begins_with, ends_with, like and contains)
// only works for unicodes 0...0x7f which is the same as the 0...127
// ASCII character set (letters a-z and A-Z).

// In does *not* work for the 0...255 ANSI character set that contains
// characters from many European countries like Germany, France, Denmark,
// etc.

// It also does not work for characters from non-western countries like
// Japan, Russia, Arabia, etc.

// If there exists characters outside the ASCII range either in the text
// to be searched for, or in the Realm string column which is searched
// in, then the compare yields a random result such that the row may or
// may not be included in the result set.

// Return unicode value of character.
uint32_t utf8value(const char* character);

inline bool equal_sequence(const char*& begin, const char* end, const char* begin2);

// FIXME: The current approach to case insensitive comparison requires
// that case mappings can be done in a way that does not change he
// number of bytes used to encode the individual Unicode
// character. This is not generally the case, so, as far as I can see,
// this approach has no future.
//
// FIXME: The current approach to case insensitive comparison relies
// on checking each "haystack" character against the corresponding
// character in both a lower cased and an upper cased version of the
// "needle". While this leads to efficient comparison, it ignores the
// fact that "case folding" is the only correct approach to case
// insensitive comparison in a locale agnostic Unicode
// environment.
//
// See
//   http://www.w3.org/International/wiki/Case_folding
//   http://userguide.icu-project.org/transforms/casemappings#TOC-Case-Folding.
//
// The ideal API would probably be something like this:
//
//   case_fold:        utf_8 -> case_folded
//   equal_case_fold:  (needle_case_folded, single_haystack_entry_utf_8) -> found
//   search_case_fold: (needle_case_folded, huge_haystack_string_utf_8) -> found_at_position
//
// The case folded form would probably be using UTF-32 or UTF-16.


/// If successful, returns a string of the same size as \a source.
/// Returns none if invalid UTF-8 encoding was encountered.
util::Optional<std::string> case_map(StringData source, bool upper);

enum IgnoreErrorsTag { IgnoreErrors };
std::string case_map(StringData source, bool upper, IgnoreErrorsTag);

/// Assumes that the sizes of \a needle_upper and \a needle_lower are
/// identical to the size of \a haystack. Returns false if the needle
/// is different from the haystack.
bool equal_case_fold(StringData haystack, const char* needle_upper, const char* needle_lower);

/// Assumes that the sizes of \a needle_upper and \a needle_lower are
/// both equal to \a needle_size. Returns haystack.size() if the
/// needle was not found.
size_t search_case_fold(StringData haystack, const char* needle_upper, const char* needle_lower, size_t needle_size);

/// Assumes that the sizes of \a needle_upper and \a needle_lower are
/// both equal to \a needle_size. Returns false if the
/// needle was not found.
bool contains_ins(StringData haystack, const char* needle_upper, const char* needle_lower, size_t needle_size,
                  const std::array<uint8_t, 256>& charmap);

/// Case insensitive wildcard matching ('?' for single char, '*' for zero or more chars)
bool string_like_ins(StringData text, StringData pattern) noexcept;
bool string_like_ins(StringData text, StringData upper, StringData lower) noexcept;


// Canonical case folding
//
// fold_case() defines what "equal ignoring case" means for Realm on every
// platform. It lowercases ASCII 'A'..'Z' and the Latin-1 capitals
// U+00C0..U+00DE except U+00D7 (multiplication sign). Every other byte is
// copied unchanged.
//
// Properties that callers may rely on:
// - Deterministic and platform independent.
// - Length preserving: the output has exactly as many bytes as the input, so
//   byte offsets into the folded string are valid offsets into the source.
// - Idempotent: fold_case(fold_case(s)) == fold_case(s).
// - Total: never fails, also not on invalid UTF-8. A byte in 0x80..0x9E
//   (except 0x97) is folded iff the byte before it is 0xC3, which in valid
//   UTF-8 is exactly the second byte of U+00C0..U+00DE.
//
// Because folding a byte may depend on the byte before it, always fold a
// whole string and slice the result, never fold a slice in isolation.
//
// The folded form is stored in search indexes, which makes this function part
// of the file format: changing its output requires a file format upgrade that
// rebuilds the affected indexes.

/// Fold a single byte, given the (unfolded) byte preceding it in the source,
/// or 0 if \a c is the first byte.
inline char fold_case(char prev, char c) noexcept
{
    auto u = static_cast<unsigned char>(c);
    if (u >= 'A' && u <= 'Z')
        return char(u + 0x20);
    if (static_cast<unsigned char>(prev) == 0xC3 && u >= 0x80 && u <= 0x9E && u != 0x97)
        return char(u + 0x20);
    return c;
}

/// Write the folded form of \a source to \a dest, which must have room for
/// source.size() bytes. \a dest may be equal to source.data().
void fold_case(StringData source, char* dest) noexcept;

/// Lexicographic comparison of fold_case(a) and fold_case(b) as unsigned
/// bytes, a proper prefix ordering first. Does not allocate. A null string
/// orders before any non-null string, including the empty string.
int compare_folded(StringData a, StringData b) noexcept;

/// Same as compare_folded(a, b) == 0, but faster when the sizes differ.
bool equal_folded(StringData a, StringData b) noexcept;

/// Holds the folded form of a string. Strings of up to inline_capacity bytes
/// do not allocate. Null is preserved: folding a null string gives a null
/// string, folding an empty string gives an empty, non-null string.
class FoldedString {
public:
    static constexpr size_t inline_capacity = 64;

    FoldedString() noexcept = default;
    explicit FoldedString(StringData source)
    {
        assign(source);
    }
    FoldedString(const FoldedString&) = delete;
    FoldedString& operator=(const FoldedString&) = delete;

    void assign(StringData source);

    StringData get() const noexcept
    {
        return m_value;
    }
    operator StringData() const noexcept
    {
        return m_value;
    }

private:
    char m_inline[inline_capacity];
    std::unique_ptr<char[]> m_heap;
    size_t m_heap_capacity = 0;
    StringData m_value;
};

} // namespace realm

#endif // REALM_UNICODE_HPP

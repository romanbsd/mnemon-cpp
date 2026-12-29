#pragma once

#include <cstdint>

namespace mnemon {

// Unicode general categories, as coarse as Go's unicode.IsLetter (L), IsMark
// (M), IsDigit (Nd) and the remaining numbers (Nl, No).
enum class UnicodeClass : uint8_t { other, letter, mark, digit, number };

UnicodeClass unicode_class(uint32_t cp);

} // namespace mnemon

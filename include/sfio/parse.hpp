// Correctly rounded text -> double.
//
// Pipeline:
//   1. scan        sign, significand w (first 19 significant digits, eight at a
//                  time with SWAR), decimal exponent q, so value = w * 10^q
//   2. Clinger     if w <= 2^53 and |q| <= 22, one exact IEEE multiply or
//                  divide gives the correctly rounded result
//   3. Eisel-Lemire  multiply w by a 128-bit truncated 5^q and read the
//                  rounded result from the high bits; a second 64-bit product
//                  resolves almost every case where the first is too close
//   4. fallback    the rare cases left over (subnormal results, an ambiguous
//                  product, more than 19 digits that the w / w+1 check cannot
//                  settle, inf/nan spellings) go to strtod, which is exact
//
// Syntax follows std::from_chars(first, last, double&) with chars_format::general:
// optional '-', digits with an optional '.', optional exponent; no leading '+'.
// The fallback uses strtod, so it assumes the "C" locale.
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "tables.hpp"

namespace sfio {

struct from_chars_result {
  const char* ptr;
  std::errc ec;
};

namespace detail {

using pu64 = std::uint64_t;
using pu128 = unsigned __int128;

inline constexpr double kExactPow10[23] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                            1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                            1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

inline bool is_digit(char c) { return static_cast<unsigned char>(c - '0') < 10; }

/// True if all 8 bytes of v are ASCII digits.
inline bool is_eight_digits(pu64 v) {
  return (((v & 0xF0F0F0F0F0F0F0F0ULL) | (((v + 0x0606060606060606ULL) & 0xF0F0F0F0F0F0F0F0ULL) >> 4)) ==
          0x3333333333333333ULL);
}

/// Value of 8 ASCII digits (first byte most significant), three multiplications.
inline pu64 parse_eight_digits(pu64 v) {
  v -= 0x3030303030303030ULL;
  v = (v * 10) + (v >> 8);  // pairs
  constexpr pu64 mask = 0x000000FF000000FFULL;
  constexpr pu64 mul1 = 0x000F424000000064ULL;  // 100 + (1000000 << 32)
  constexpr pu64 mul2 = 0x0000271000000001ULL;  // 1 + (10000 << 32)
  return (((v & mask) * mul1) + (((v >> 16) & mask) * mul2)) >> 32;
}

/// Eisel-Lemire: correctly rounded bits of w * 10^q (w != 0), or false if the
/// case needs the exact fallback.
inline bool eisel_lemire(pu64 w, std::int64_t q, pu64& bits) {
  if (q < tables::kP5_min) {
    bits = 0;  // below half the smallest subnormal
    return true;
  }
  if (q > tables::kP5_max) {
    bits = 0x7FF0000000000000ULL;  // infinity
    return true;
  }
  const int lz = std::countl_zero(w);
  w <<= lz;
  const auto& t = tables::kP5[q - tables::kP5_min];
  pu128 first = pu128{w} * t.hi;
  pu64 hi = static_cast<pu64>(first >> 64);
  pu64 lo = static_cast<pu64>(first);
  if ((hi & 0x1FF) == 0x1FF) {  // the low 9 bits decide rounding and are all ones
    const pu64 second_hi = static_cast<pu64>((pu128{w} * t.lo) >> 64);
    lo += second_hi;
    if (lo < second_hi) ++hi;
    if (lo == ~pu64{0} && (q < -27 || q > 55)) return false;  // still ambiguous
  }
  const int upperbit = static_cast<int>(hi >> 63);
  pu64 mantissa = hi >> (upperbit + 9);
  int power2 = static_cast<int>((((152170 + 65536) * q) >> 16) + 63) + upperbit - lz + 1023;
  if (power2 <= 0) return false;  // subnormal result: leave to the fallback
  // Exactly halfway between two doubles: round to even.
  if (lo <= 1 && q >= -4 && q <= 23 && (mantissa & 3) == 1 && (mantissa << (upperbit + 9)) == hi) {
    mantissa &= ~pu64{1};
  }
  mantissa += mantissa & 1;
  mantissa >>= 1;
  if (mantissa >= (pu64{2} << 52)) {  // rounding carried into a new bit
    mantissa = pu64{1} << 52;
    ++power2;
  }
  mantissa &= ~(pu64{1} << 52);
  if (power2 >= 0x7FF) {
    bits = 0x7FF0000000000000ULL;
    return true;
  }
  bits = mantissa | (static_cast<pu64>(power2) << 52);
  return true;
}

#ifdef SFIO_STATS
inline std::uint64_t fallback_count = 0;  // how often the exact fallback ran (for benchmarks)
#endif

inline from_chars_result fallback(const char* first, const char* end, double& value) {
#ifdef SFIO_STATS
  ++fallback_count;
#endif
  char buf[512];
  const auto n = static_cast<std::size_t>(end - first);
  char* heap = nullptr;
  char* s = buf;
  if (n + 1 > sizeof buf) s = heap = static_cast<char*>(std::malloc(n + 1));
  std::memcpy(s, first, n);
  s[n] = '\0';
  value = std::strtod(s, nullptr);
  std::free(heap);
  return {end, std::errc{}};
}

}  // namespace detail

/// Parses a double from [first, last). On success value is the correctly
/// rounded result and ptr points past the number; if there is no number,
/// returns errc::invalid_argument with ptr == first and value unchanged.
inline from_chars_result from_chars(const char* first, const char* last, double& value) {
  using namespace detail;
  const char* p = first;
  const bool neg = p != last && *p == '-';
  p += neg;

  if (p == last || (!is_digit(*p) && *p != '.')) {
    // inf / infinity / nan[(...)]: rare, delegate the spelling rules to strtod
    if (p != last && (*p == 'i' || *p == 'I' || *p == 'n' || *p == 'N')) {
      char buf[64];
      const auto n = static_cast<std::size_t>(std::min<std::ptrdiff_t>(last - first, 63));
      std::memcpy(buf, first, n);
      buf[n] = '\0';
      char* end = nullptr;
      const double v = std::strtod(buf, &end);
      if (end != buf) {
        value = v;
        return {first + (end - buf), std::errc{}};
      }
    }
    return {first, std::errc::invalid_argument};
  }

  pu64 w = 0;
  int sig = 0;              // significant digits accumulated into w
  std::int64_t q = 0;       // decimal exponent of w
  bool truncated = false;   // a nonzero digit beyond the 19th was dropped
  bool any_digit = false;

  // Integer part. Leading zeros are not significant.
  const char* digits_start = p;
  while (p != last && *p == '0') ++p;
  while (last - p >= 8 && sig + 8 <= 19) {
    pu64 v;
    std::memcpy(&v, p, 8);
    if (!is_eight_digits(v)) break;
    w = w * 100000000 + parse_eight_digits(v);
    sig += 8;  // leading zeros were skipped, so all eight are significant
    p += 8;
  }
  while (p != last && is_digit(*p)) {
    if (sig < 19) {
      w = w * 10 + static_cast<pu64>(*p - '0');
      ++sig;
    } else {
      ++q;
      truncated |= *p != '0';
    }
    ++p;
  }
  any_digit = p != digits_start;

  // Fraction.
  if (p != last && *p == '.') {
    ++p;
    const char* frac_start = p;
    if (w == 0) {  // leading zeros of the fraction only shift the exponent
      while (p != last && *p == '0') {
        ++p;
        --q;
      }
    }
    while (last - p >= 8 && sig + 8 <= 19) {
      pu64 v;
      std::memcpy(&v, p, 8);
      if (!is_eight_digits(v)) break;
      w = w * 100000000 + parse_eight_digits(v);
      sig += 8;
      q -= 8;
      p += 8;
    }
    while (p != last && is_digit(*p)) {
      if (sig < 19) {
        w = w * 10 + static_cast<pu64>(*p - '0');
        ++sig;
        --q;
      } else {
        truncated |= *p != '0';
      }
      ++p;
    }
    any_digit |= p != frac_start;
  }
  if (!any_digit) return {first, std::errc::invalid_argument};

  // Exponent (only consumed if at least one digit follows).
  if (p != last && (*p == 'e' || *p == 'E')) {
    const char* e = p + 1;
    bool eneg = false;
    if (e != last && (*e == '+' || *e == '-')) {
      eneg = *e == '-';
      ++e;
    }
    if (e != last && is_digit(*e)) {
      std::int64_t ex = 0;
      while (e != last && is_digit(*e)) {
        if (ex < 100000) ex = ex * 10 + (*e - '0');
        ++e;
      }
      q += eneg ? -ex : ex;
      p = e;
    }
  }

  pu64 bits;
  if (w == 0) {
    bits = 0;
  } else if (!truncated && q >= -22 && q <= 22 && w <= (pu64{1} << 53)) {
    // Clinger: both operands exact, so one IEEE operation rounds correctly.
    double d = static_cast<double>(w);
    d = q < 0 ? d / kExactPow10[-q] : d * kExactPow10[q];
    value = neg ? -d : d;
    return {p, std::errc{}};
  } else if (!truncated) {
    if (!eisel_lemire(w, q, bits)) return fallback(first, p, value);
  } else {
    // The true significand lies in (w, w+1): if both ends round the same way, done.
    pu64 b1, b2;
    if (w == ~pu64{0} || !eisel_lemire(w, q, b1) || !eisel_lemire(w + 1, q, b2) || b1 != b2) {
      return fallback(first, p, value);
    }
    bits = b1;
  }
  if (neg) bits |= pu64{1} << 63;
  value = std::bit_cast<double>(bits);
  return {p, std::errc{}};
}

}  // namespace sfio

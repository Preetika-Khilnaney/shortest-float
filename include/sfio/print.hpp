// Shortest round-trip float/double -> text.
//
// Pipeline (see docs/writeup.pdf for the proofs):
//   1. decode      v = c * 2^q
//   2. schubfach   the shortest correctly rounded decimal f * 10^k inside the
//                  rounding interval of v, with 128-bit fixed-point arithmetic
//   3. digits      f -> ASCII with SWAR (8 digits per 64-bit word, a few
//                  multiplications), kept in registers and stored once at
//                  their final position; trailing zeros stripped with one
//                  count-leading-zeros instead of a division loop
//   4. layout      fixed or scientific, whichever is shorter (fixed on ties):
//                  byte-for-byte the output of std::to_chars(first, last, v)
//
// Requires a little-endian target and unsigned __int128 (GCC, Clang).
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "tables.hpp"

namespace sfio {

static_assert(std::endian::native == std::endian::little, "SWAR digit code assumes little-endian");

/// Room to leave at `first` for one value. The longest output is 24 chars
/// ("-2.2250738585072014e-308"); the extra space lets the digit code use
/// fixed-size copies instead of variable-length ones.
inline constexpr std::size_t kMaxChars = 64;

namespace detail {

// Force-inlined so that small structs (digit_seq) stay in registers. Without
// it, Clang 18 passes digit_seq through the stack and reloads its two digit
// words with one 16-byte vector load right after two 8-byte stores: a
// store-to-load forwarding failure that cost ~25 ns per value in measurements.
#define SFIO_INLINE [[gnu::always_inline]] inline

using u64 = std::uint64_t;
using u128 = unsigned __int128;

// ---------------------------------------------------------------------------
// Fixed-point logarithms (verified exhaustively by tools/gen_tables.py)
// ---------------------------------------------------------------------------
constexpr int flog10_pow2(int q) { return static_cast<int>((std::int64_t{q} * 661971961083LL) >> 41); }
constexpr int flog10_three_quarters_pow2(int q) {
  return static_cast<int>((std::int64_t{q} * 661971961083LL - 274743187321LL) >> 41);
}
constexpr int flog2_pow10(int e) { return static_cast<int>((std::int64_t{e} * 913124641741LL) >> 38); }

// ---------------------------------------------------------------------------
// Round-to-odd product: approximately floor(G * cp / 2^127), with the lowest
// bit forced to 1 when the discarded part is nonzero ("sticky"). The low 64
// bits of g0 * cp are deliberately ignored; Schubfach's error analysis
// accounts for this (and exhaustive testing confirms it).
// ---------------------------------------------------------------------------
SFIO_INLINE u64 round_to_odd(u64 g1, u64 g0, u64 cp) {
  const u64 x1 = static_cast<u64>((u128{g0} * cp) >> 64);
  const u128 w = u128{g1} * cp + x1;  // G * cp / 2^64, truncated
  constexpr u64 mask63 = (u64{1} << 63) - 1;
  return static_cast<u64>(w >> 63) | ((static_cast<u64>(w) & mask63) != 0);
}

template <class F> struct traits;
template <> struct traits<double> {
  using bits_t = u64;
  static constexpr int kPrecision = 53;  // significand bits incl. hidden bit
  static constexpr int kExpBits = 11;
  static constexpr int kBias = 1023;
};
template <> struct traits<float> {
  using bits_t = std::uint32_t;
  static constexpr int kPrecision = 24;
  static constexpr int kExpBits = 8;
  static constexpr int kBias = 127;
};

struct decimal {
  u64 f;  // significand (may still carry trailing zeros)
  int k;  // value = f * 10^k
};

/// Schubfach: the shortest decimal in the rounding interval of v = c * 2^q,
/// closest to v, ties to even. c includes the hidden bit for normal numbers.
template <class F>
SFIO_INLINE decimal schubfach(u64 c, int q) {
  using T = traits<F>;
  constexpr u64 c_min = u64{1} << (T::kPrecision - 1);
  constexpr int q_min = 2 - T::kBias - T::kPrecision;  // exponent of subnormals

  const u64 out = c & 1;  // odd significand: interval endpoints excluded
  const u64 cb = c << 2;
  const u64 cbr = cb + 2;
  u64 cbl;
  int k;
  if (c != c_min || q == q_min) {  // regular spacing: interval symmetric
    cbl = cb - 2;
    k = flog10_pow2(q);
  } else {  // at a power of two the gap below is half the gap above
    cbl = cb - 1;
    k = flog10_three_quarters_pow2(q);
  }
  const int h = q + flog2_pow10(-k) + 2;
  const auto& g = tables::kG[-k - tables::kG_min];

  const u64 vb = round_to_odd(g.hi, g.lo, cb << h);
  const u64 vbl = round_to_odd(g.hi, g.lo, cbl << h);
  const u64 vbr = round_to_odd(g.hi, g.lo, cbr << h);

  const u64 s = vb >> 2;
  if (s >= 10) {
    // Is there a decimal with one digit fewer in the interval?
    const u64 sp10 = 10 * (s / 10);
    const u64 tp10 = sp10 + 10;
    const bool upin = vbl + out <= sp10 << 2;
    const bool wpin = (tp10 << 2) + out <= vbr;
    if (upin != wpin) return {upin ? sp10 : tp10, k};
  }
  const u64 t = s + 1;
  const bool uin = vbl + out <= s << 2;
  const bool win = (t << 2) + out <= vbr;
  if (uin != win) return {uin ? s : t, k};
  // Both candidates are inside: take the closer one, ties to even.
  const std::int64_t cmp = static_cast<std::int64_t>(vb - ((s + t) << 1));
  return {(cmp < 0 || (cmp == 0 && (s & 1) == 0)) ? s : t, k};
}

// ---------------------------------------------------------------------------
// Digits. Eight decimal digits of x < 10^8 into one 64-bit word, most
// significant digit in the lowest byte (little-endian memory order), as
// digit values 0..9 (add 0x30 per byte for ASCII). Verified for every x < 10^8.
// ---------------------------------------------------------------------------
SFIO_INLINE u64 digits8(u64 x) {
  u64 v = (x / 10000) | ((x % 10000) << 32);             // two 4-digit lanes
  u64 q = ((v * 10486) >> 20) & 0x0000007F0000007FULL;   // /100 in each lane
  v = q | ((v - q * 100) << 16);                         // four 2-digit lanes
  q = ((v * 103) >> 10) & 0x000F000F000F000FULL;         // /10 in each lane
  return q | ((v - q * 10) << 8);                        // eight 1-digit lanes
}

inline constexpr u64 kPow10[20] = {1ULL,
                                   10ULL,
                                   100ULL,
                                   1000ULL,
                                   10000ULL,
                                   100000ULL,
                                   1000000ULL,
                                   10000000ULL,
                                   100000000ULL,
                                   1000000000ULL,
                                   10000000000ULL,
                                   100000000000ULL,
                                   1000000000000ULL,
                                   10000000000000ULL,
                                   100000000000000ULL,
                                   1000000000000000ULL,
                                   10000000000000000ULL,
                                   100000000000000000ULL,
                                   1000000000000000000ULL,
                                   10000000000000000000ULL};

/// Number of decimal digits of x > 0.
SFIO_INLINE int count_digits(u64 x) {
  const int t = ((64 - std::countl_zero(x | 1)) * 1233) >> 12;  // ~ floor(log10)
  return t + 1 - (x < kPow10[t]);
}

/// The shortest digits held in registers: an optional 17th leading digit and
/// two words of eight digit values each (0..9 per byte, most significant
/// first in memory order). Keeping them in registers and storing each byte
/// once at its final position avoids reloading freshly stored bytes at a
/// shifted offset, which defeats store-to-load forwarding and stalls the CPU.
struct digit_seq {
  u64 lead;  // leading digit value if has_lead
  u64 w1, w2;
  bool has_lead;
  int nd;  // significant digits after trailing zeros are stripped
};

/// f in (0, 10^17). Every significand is first normalised to 16 or 17 digits
/// (multiplying by a power of ten and lowering k), so one code path serves
/// floats, doubles and subnormals; the padding zeros are stripped together
/// with the genuine trailing zeros by a single count-leading-zeros.
SFIO_INLINE digit_seq make_digits(u64 f, int& k) {
  digit_seq d;
  const int nd0 = count_digits(f);
  if (nd0 == 17) {
    d.has_lead = true;
    d.lead = f / 10000000000000000ULL;
    f %= 10000000000000000ULL;
  } else {
    d.has_lead = false;
    d.lead = 0;
    f *= kPow10[16 - nd0];
    k -= 16 - nd0;
  }
  d.w1 = digits8(f / 100000000);
  d.w2 = digits8(f % 100000000);
  int tz;
  if (d.w2 != 0) tz = std::countl_zero(d.w2) >> 3;
  else if (d.w1 != 0) tz = 8 + (std::countl_zero(d.w1) >> 3);
  else tz = 16;  // only the leading digit is nonzero
  k += tz;
  d.nd = 16 + d.has_lead - tz;
  return d;
}

SFIO_INLINE void store8(char* p, u64 w) { std::memcpy(p, &w, 8); }

/// Store all 16 or 17 digit bytes at p (bytes past nd are '0' padding that
/// callers overwrite or leave past the end).
SFIO_INLINE void store_all(char* p, const digit_seq& d) {
  constexpr u64 ascii = 0x3030303030303030ULL;
  if (d.has_lead) *p++ = static_cast<char>('0' + d.lead);
  store8(p, d.w1 | ascii);
  store8(p + 8, d.w2 | ascii);
}

/// Store the digits from index i onwards (0 <= i < nd) at p.
SFIO_INLINE void store_tail(char* p, const digit_seq& d, int i) {
  constexpr u64 ascii = 0x3030303030303030ULL;
  if (d.has_lead) {
    if (i == 0) {
      store_all(p, d);
      return;
    }
    --i;  // skip the leading digit
  }
  const u128 v = (u128{d.w2} << 64) | d.w1;
  const u128 t = v >> (8 * i);  // i <= 15
  store8(p, static_cast<u64>(t) | ascii);
  store8(p + 8, static_cast<u64>(t >> 64) | ascii);
}

/// Exact decimal digits of c * 2^q, which must be an integer below 10^25
/// (q may be negative when c has enough trailing zero bits).
inline char* write_exact_integer(char* p, u64 c, int q) {
  const u128 n = q >= 0 ? u128{c} << q : u128{c >> -q};
  const u64 hi = static_cast<u64>(n / 10000000000000000ULL);  // < 10^9
  const u64 lo = static_cast<u64>(n % 10000000000000000ULL);
  constexpr u64 ascii = 0x3030303030303030ULL;
  if (hi == 0) {
    const int nd = count_digits(lo);
    char tmp[48] = {};
    const u64 w1 = digits8(lo / 100000000) | ascii, w2 = digits8(lo % 100000000) | ascii;
    std::memcpy(tmp, &w1, 8);
    std::memcpy(tmp + 8, &w2, 8);
    std::memcpy(p, tmp + 16 - nd, 16);
    return p + nd;
  }
  const int nh = count_digits(hi);
  char tmp[16] = {};
  const u64 wh = digits8(hi % 100000000) | ascii;
  tmp[7] = static_cast<char>('0' + hi / 100000000);
  std::memcpy(tmp + 8, &wh, 8);
  std::memcpy(p, tmp + 16 - nh, nh);
  p += nh;
  const u64 w1 = digits8(lo / 100000000) | ascii, w2 = digits8(lo % 100000000) | ascii;
  std::memcpy(p, &w1, 8);
  std::memcpy(p + 8, &w2, 8);
  return p + 16;
}

/// Lay out the shortest digits. (c, q) is the exact value, needed for one
/// case: when fixed notation would pad with zeros (k > 0), the exact integer
/// has the same length and is closer to the value, so the standard picks it.
template <class F>
SFIO_INLINE char* format(char* p, const digit_seq& d, int k, u64 c, int q) {
  const int nd = d.nd;
  const int x = k + nd - 1;  // exponent in scientific notation
  const int sci_len = nd + (nd > 1) + 2 + (x >= 100 || x <= -100 ? 3 : 2);
  int fixed_len;
  if (k >= 0) fixed_len = nd + k;
  else if (-k < nd) fixed_len = nd + 1;
  else fixed_len = 2 - k;

  if (fixed_len <= sci_len) {
    if (k > 0) return write_exact_integer(p, c, q);  // v is an integer here (ulp > 1)
    if (k == 0) {
      store_all(p, d);
      return p + nd;
    }
    if (-k < nd) {  // point inside the digits
      const int int_part = nd + k;
      store_all(p, d);
      p[int_part] = '.';
      store_tail(p + int_part + 1, d, int_part);
      return p + nd + 1;
    }
    const int zeros = -k - nd;  // 0.000ddd
    std::memset(p, '0', static_cast<std::size_t>(zeros) + 2);
    p[1] = '.';
    store_all(p + 2 + zeros, d);
    return p + 2 + zeros + nd;
  }
  // scientific: d[.ddd]e(+|-)XX[X]
  p[0] = static_cast<char>('0' + (d.has_lead ? d.lead : (d.w1 & 0xFF)));
  if (nd > 1) {
    p[1] = '.';
    store_tail(p + 2, d, 1);
    p += nd + 1;
  } else {
    p += 1;
  }
  int ax = x;
  if (x < 0) {
    std::memcpy(p, "e-", 2);
    ax = -x;
  } else {
    std::memcpy(p, "e+", 2);
  }
  p += 2;
  if (ax >= 100) {
    *p++ = static_cast<char>('0' + ax / 100);
    ax %= 100;
  }
  p[0] = static_cast<char>('0' + ax / 10);
  p[1] = static_cast<char>('0' + ax % 10);
  return p + 2;
}

template <class F>
inline char* to_chars_impl(char* p, F value) {
  using T = traits<F>;
  using B = typename T::bits_t;
  constexpr int frac_bits = T::kPrecision - 1;
  constexpr B frac_mask = (B{1} << frac_bits) - 1;
  constexpr int exp_mask = (1 << T::kExpBits) - 1;

  const B bits = std::bit_cast<B>(value);
  const int be = static_cast<int>(bits >> frac_bits) & exp_mask;
  const B frac = bits & frac_mask;
  if (bits >> (sizeof(B) * 8 - 1)) *p++ = '-';

  if (be == exp_mask) {  // inf / nan, spelled as std::to_chars does
    if (frac == 0) {
      std::memcpy(p, "inf", 3);
      return p + 3;
    }
    // std::to_chars prints "nan" or "-nan" depending on the sign bit.
    std::memcpy(p, "nan", 3);
    return p + 3;
  }
  u64 c;
  int q;
  if (be != 0) {
    c = u64{frac} | (u64{1} << frac_bits);
    q = be - T::kBias - frac_bits;
  } else {
    if (frac == 0) {
      *p = '0';
      return p + 1;
    }
    c = frac;
    q = 1 - T::kBias - frac_bits;
  }
  decimal d = schubfach<F>(c, q);
  const digit_seq ds = make_digits(d.f, d.k);
  return format<F>(p, ds, d.k, c, q);
}

}  // namespace detail

/// Writes the shortest round-trip representation of v, exactly as
/// std::to_chars(first, last, v) does. `first` needs kMaxChars bytes of room
/// (the code may write scratch bytes past the returned end, within that room).
/// Returns one past the last character written.
inline char* to_chars(char* first, double v) { return detail::to_chars_impl<double>(first, v); }
inline char* to_chars(char* first, float v) { return detail::to_chars_impl<float>(first, v); }

/// Decimal significand and exponent only (v = f * 10^k, f shortest), for
/// callers that want their own layout. v must be finite and nonzero.
inline detail::decimal to_decimal(double v) {
  const auto bits = std::bit_cast<std::uint64_t>(v);
  const int be = static_cast<int>(bits >> 52) & 0x7FF;
  const std::uint64_t frac = bits & ((std::uint64_t{1} << 52) - 1);
  return be ? detail::schubfach<double>(frac | (std::uint64_t{1} << 52), be - 1075)
            : detail::schubfach<double>(frac, -1074);
}

/// Batch conversion: writes values separated by `sep` into `out` (which needs
/// n * kMaxChars bytes). Returns one past the last character written.
/// The four Schubfach computations in each group are independent, which lets
/// the CPU overlap their multiplications.
inline char* to_chars_batch(const double* v, std::size_t n, char* out, char sep = '\n') {
  std::size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    detail::decimal d[4];
    bool special[4];
    std::uint64_t c[4];
    int q[4];
    for (int j = 0; j < 4; ++j) {
      const auto bits = std::bit_cast<std::uint64_t>(v[i + j]);
      const int be = static_cast<int>(bits >> 52) & 0x7FF;
      const std::uint64_t frac = bits & ((std::uint64_t{1} << 52) - 1);
      special[j] = be == 0x7FF || (be == 0 && frac == 0);
      c[j] = be ? frac | (std::uint64_t{1} << 52) : (frac | !frac);  // frac|!frac avoids c = 0
      q[j] = be ? be - 1075 : -1074;
      d[j] = detail::schubfach<double>(c[j], q[j]);
    }
    for (int j = 0; j < 4; ++j) {
      if (special[j]) {
        out = to_chars(out, v[i + j]);
      } else {
        if (std::bit_cast<std::uint64_t>(v[i + j]) >> 63) *out++ = '-';
        const detail::digit_seq ds = detail::make_digits(d[j].f, d[j].k);
        out = detail::format<double>(out, ds, d[j].k, c[j], q[j]);
      }
      *out++ = sep;
    }
  }
  for (; i < n; ++i) {
    out = to_chars(out, v[i]);
    *out++ = sep;
  }
  return out;
}

}  // namespace sfio

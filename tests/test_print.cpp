// Correctness tests for the printer.
//
//   test_print exhaustive-float   every one of the 2^32 float bit patterns
//   test_print doubles [N]        N random doubles + structured hard cases
//   test_print digits             SWAR digit conversion for all x < 10^8
//   test_print batch [N]          batch API output identical to the scalar API
//
// The oracle is std::to_chars(first, last, v) from the C++ standard library,
// which the standard requires to be the shortest round-trip representation
// (fixed or scientific, whichever is shorter, fixed on ties). Every output is
// also parsed back to check the round trip independently of the oracle.
#include <atomic>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "sfio/print.hpp"

namespace {

std::atomic<std::uint64_t> g_fail{0};

template <class F>
bool check_one(F v) {
  char a[sfio::kMaxChars], b[64];
  char* ea = sfio::to_chars(a, v);
  auto rb = std::to_chars(b, b + sizeof b, v);
  const std::size_t na = static_cast<std::size_t>(ea - a), nb = static_cast<std::size_t>(rb.ptr - b);
  bool ok = na == nb && std::memcmp(a, b, na) == 0;
  if (v != v) {  // NaN spelling is implementation-defined (libc++ prints "nan(snan)"); we print [-]nan
    const bool neg = std::signbit(v);
    ok = std::string(a, ea) == (neg ? "-nan" : "nan");
  }
  if (ok && v == v && v - v == 0) {  // finite: independent round-trip check with the C library
    *ea = '\0';
    char* end = nullptr;
    F back;
    if constexpr (std::is_same_v<F, float>) back = std::strtof(a, &end);
    else back = std::strtod(a, &end);
    ok = end == ea && std::memcmp(&back, &v, sizeof v) == 0;
  }
  if (!ok && g_fail.fetch_add(1) < 10) {
    std::printf("MISMATCH  ours=%.*s  std=%.*s\n", static_cast<int>(na), a, static_cast<int>(nb), b);
  }
  return ok;
}

int exhaustive_float() {
  const unsigned nt = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  std::atomic<std::uint64_t> done{0};
  for (unsigned t = 0; t < nt; ++t) {
    pool.emplace_back([t, nt, &done] {
      const std::uint64_t lo = (std::uint64_t{1} << 32) * t / nt;
      const std::uint64_t hi = (std::uint64_t{1} << 32) * (t + 1) / nt;
      for (std::uint64_t u = lo; u < hi; ++u) {
        check_one(std::bit_cast<float>(static_cast<std::uint32_t>(u)));
        if ((u & 0xFFFFFFF) == 0) {
          const auto d = done.fetch_add(1) + 1;
          std::printf("  %3" PRIu64 "/%u chunks\n", d, 16u);
          std::fflush(stdout);
        }
      }
    });
  }
  for (auto& th : pool) th.join();
  std::printf("exhaustive float: 4294967296 values, %" PRIu64 " failures\n", g_fail.load());
  return g_fail.load() != 0;
}

int doubles(std::uint64_t n) {
  std::uint64_t count = 0;
  auto test = [&](double v) { check_one(v); ++count; };
  // 1. Structured hard cases: every exponent, at and around powers of two
  //    (the irregular-spacing case), and the smallest/largest significands.
  for (std::uint64_t e = 0; e < 2047; ++e) {
    for (std::uint64_t m : {0ULL, 1ULL, 2ULL, 3ULL, (1ULL << 52) - 1, (1ULL << 52) - 2, 1ULL << 51}) {
      for (std::uint64_t s : {0ULL, 1ULL}) test(std::bit_cast<double>((s << 63) | (e << 52) | m));
    }
  }
  // 2. All subnormals with small significands, and integers / powers of ten.
  for (std::uint64_t m = 1; m < 1000000; ++m) test(std::bit_cast<double>(m));
  for (std::uint64_t i = 0; i < 2000000; ++i) test(static_cast<double>(i));
  for (int e = -340; e <= 310; ++e) {
    char s[32];
    std::snprintf(s, sizeof s, "1e%d", e);
    test(std::strtod(s, nullptr));
    std::snprintf(s, sizeof s, "9.999999999999999e%d", e);
    test(std::strtod(s, nullptr));
  }
  // 3. Random bit patterns (uniform over all doubles) and random values in [0, 1).
  const unsigned nt = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  for (unsigned t = 0; t < nt; ++t) {
    pool.emplace_back([t, nt, n] {
      std::mt19937_64 rng(12345 + t);
      std::uniform_real_distribution<double> unit(0.0, 1.0);
      for (std::uint64_t i = t; i < n; i += nt) {
        check_one(std::bit_cast<double>(rng()));
        check_one(unit(rng));
      }
    });
  }
  for (auto& th : pool) th.join();
  count += 2 * n;
  std::printf("doubles: %" PRIu64 " values, %" PRIu64 " failures\n", count, g_fail.load());
  return g_fail.load() != 0;
}

int batch(std::uint64_t n) {
  std::mt19937_64 rng(99);
  std::vector<double> v(n);
  for (auto& x : v) x = std::bit_cast<double>(rng());
  v[0] = 0.0; v[1] = -0.0; v[2] = 1e300 * 1e300; v[5] = 5e-324;  // specials inside groups of four
  std::vector<char> a(n * sfio::kMaxChars + 64), b;
  char* e = sfio::to_chars_batch(v.data(), n, a.data(), ',');
  for (double x : v) {
    char t[sfio::kMaxChars];
    char* te = sfio::to_chars(t, x);
    b.insert(b.end(), t, te);
    b.push_back(',');
  }
  const bool ok = static_cast<std::size_t>(e - a.data()) == b.size() && std::memcmp(a.data(), b.data(), b.size()) == 0;
  std::printf("batch: %" PRIu64 " values, %s\n", n, ok ? "identical to scalar" : "MISMATCH");
  return !ok;
}

int digits() {
  for (std::uint64_t x = 0; x < 100000000; ++x) {
    const std::uint64_t w = sfio::detail::digits8(x);
    std::uint64_t y = 0;
    for (int i = 0; i < 8; ++i) y = y * 10 + ((w >> (8 * i)) & 0xFF);
    if (y != x) {
      std::printf("digits8 wrong for %" PRIu64 "\n", x);
      return 1;
    }
  }
  std::printf("digits8: correct for all 100000000 inputs\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "doubles";
  if (mode == "exhaustive-float") return exhaustive_float();
  if (mode == "digits") return digits();
  if (mode == "batch") return batch(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1000003);
  if (mode == "doubles") return doubles(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10000000);
  std::printf("usage: %s exhaustive-float | doubles [N] | digits\n", argv[0]);
  return 2;
}

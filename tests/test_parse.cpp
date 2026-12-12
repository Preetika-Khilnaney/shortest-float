// Correctness tests for the parser.
//
//   test_parse vectors FILE     hard cases with exact expected results
//                               (tools/gen_parse_vectors.py)
//   test_parse random [N]       N random doubles printed in several styles
//                               (shortest, %.17g, %.25e, %.40e, fixed) plus
//                               random digit strings, against strtod
//   test_parse syntax           edge cases of the accepted grammar
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>

#include "sfio/parse.hpp"
#include "sfio/print.hpp"

namespace {

std::uint64_t g_fail = 0, g_count = 0;

std::uint64_t bits_of(double d) { return std::bit_cast<std::uint64_t>(d); }

void check(const std::string& s, std::uint64_t expected) {
  ++g_count;
  double v = -12345.0;
  auto r = sfio::from_chars(s.data(), s.data() + s.size(), v);
  const bool ok = r.ec == std::errc{} && r.ptr == s.data() + s.size() && bits_of(v) == expected;
  if (!ok && g_fail++ < 10) {
    std::printf("FAIL %.80s%s  got %016" PRIx64 " want %016" PRIx64 " consumed %td/%zu\n", s.c_str(),
                s.size() > 80 ? "..." : "", bits_of(v), expected, r.ptr - s.data(), s.size());
  }
}

void check_vs_strtod(const std::string& s) { check(s, bits_of(std::strtod(s.c_str(), nullptr))); }

int vectors(const char* path) {
  std::ifstream in(path);
  if (!in) {
    std::printf("cannot open %s (run tools/gen_parse_vectors.py first)\n", path);
    return 2;
  }
  std::string s, h;
  while (in >> s >> h) check(s, std::stoull(h, nullptr, 16));
  std::printf("vectors: %" PRIu64 " cases, %" PRIu64 " failures\n", g_count, g_fail);
  return g_fail != 0;
}

int random_strings(std::uint64_t n) {
  std::mt19937_64 rng(7);
  char buf[512];
  for (std::uint64_t i = 0; i < n; ++i) {
    double d = std::bit_cast<double>(rng());
    if (!std::isfinite(d)) continue;
    char* e = sfio::to_chars(buf, d);
    check(std::string(buf, e), bits_of(d));  // shortest strings must round-trip exactly
    for (const char* fmt : {"%.17g", "%.25e", "%.40e", "%.30f"}) {
      std::snprintf(buf, sizeof buf, fmt, d);
      if (std::strlen(buf) < 400) check_vs_strtod(buf);
    }
    // random digit strings with a random point and exponent
    std::string t;
    if (rng() & 1) t += '-';
    const int nd = 1 + static_cast<int>(rng() % 30);
    const int point = static_cast<int>(rng() % (nd + 1));
    for (int j = 0; j < nd; ++j) {
      if (j == point) t += '.';
      t += static_cast<char>('0' + rng() % 10);
    }
    if (rng() & 1) t += "e" + std::to_string(static_cast<int>(rng() % 700) - 350);
    check_vs_strtod(t);
  }
  std::printf("random: %" PRIu64 " strings, %" PRIu64 " failures\n", g_count, g_fail);
  return g_fail != 0;
}

int syntax() {
  struct Case {
    const char* s;
    std::ptrdiff_t consumed;  // -1: invalid_argument
    double value;
  };
  const Case cases[] = {
      {"0", 1, 0.0},        {"-0", 2, -0.0},      {"1.5", 3, 1.5},     {".5", 2, 0.5},
      {"5.", 2, 5.0},       {"1e3", 3, 1000.0},   {"1E-3", 4, 0.001},  {"1e", 1, 1.0},
      {"1e+", 1, 1.0},      {"1.5x", 3, 1.5},     {"+1", -1, 0.0},     {"", -1, 0.0},
      {"-", -1, 0.0},       {".", -1, 0.0},       {"abc", -1, 0.0},    {"00012", 5, 12.0},
      {"0.000", 5, 0.0},    {"1e400", 5, HUGE_VAL}, {"1e-400", 6, 0.0}, {"inf", 3, HUGE_VAL},
      {"-infinity", 9, -HUGE_VAL}, {"12345678901234567890123", 23, 12345678901234567890123.0},
  };
  int bad = 0;
  for (const auto& c : cases) {
    double v = 42.0;
    const auto len = std::strlen(c.s);
    auto r = sfio::from_chars(c.s, c.s + len, v);
    bool ok;
    if (c.consumed < 0) ok = r.ec == std::errc::invalid_argument && r.ptr == c.s && v == 42.0;
    else ok = r.ec == std::errc{} && r.ptr - c.s == c.consumed && bits_of(v) == bits_of(c.value);
    if (!ok) {
      ++bad;
      std::printf("syntax FAIL '%s'\n", c.s);
    }
  }
  double v;
  const char* nan = "nan";
  auto r = sfio::from_chars(nan, nan + 3, v);
  bad += !(r.ec == std::errc{} && std::isnan(v) && r.ptr == nan + 3);
  std::printf("syntax: %zu cases, %d failures\n", std::size(cases) + 1, bad);
  return bad != 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "random";
  if (mode == "vectors") return vectors(argc > 2 ? argv[2] : "tests/data/parse_vectors.txt");
  if (mode == "random") return random_strings(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1000000);
  if (mode == "syntax") return syntax();
  std::printf("usage: %s vectors [FILE] | random [N] | syntax\n", argv[0]);
  return 2;
}

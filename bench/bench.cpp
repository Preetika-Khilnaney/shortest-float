// Benchmarks: printing and parsing doubles on real-world and synthetic datasets.
//
//   bench [--only NAME] [--dataset NAME] [--reps N]
//
// Datasets (data/): canada (111,126 GeoJSON coordinates), mesh (73,019 values
// from a 3D mesh); generated: unit (100,000 uniform in [0,1)), bits (100,000
// uniformly random finite bit patterns).
//
// Printing: sfio::to_chars, sfio::to_chars_batch, sfio core only (Schubfach
// without text), std::to_chars, snprintf("%.17g") (round-trips but not shortest).
// Parsing: sfio::from_chars, std::from_chars (when the library has it), strtod,
// on the shortest strings of each dataset.
//
// Reports the minimum over repetitions of ns per value (robust to background
// load on shared machines), and average output length. Use --only with a fixed --reps under valgrind --tool=cachegrind to
// count instructions per value.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "sfio/parse.hpp"
#include "sfio/print.hpp"

#if defined(_LIBCPP_VERSION)
#define LIB_NAME "libc++"
#define HAS_STD_FROM_CHARS_DOUBLE 0  // libc++ 18 does not implement floating-point from_chars
#else
#define LIB_NAME "libstdc++"
#define HAS_STD_FROM_CHARS_DOUBLE 1
#endif

namespace {

volatile std::uint64_t g_sink;

std::vector<double> load(const std::string& name) {
  std::vector<double> v;
  if (name == "unit" || name == "bits") {
    std::mt19937_64 rng(42);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    while (v.size() < 100000) {
      const double d = name == "unit" ? u(rng) : std::bit_cast<double>(rng());
      if (d - d == 0) v.push_back(d);  // finite
    }
    return v;
  }
  std::ifstream in("data/" + name + ".txt");
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty()) v.push_back(std::strtod(line.c_str(), nullptr));
  }
  return v;
}

template <class Fn>
double best_ns_per_value(Fn&& fn, std::size_t n, int reps) {
  std::vector<double> t;
  for (int r = 0; r < reps; ++r) {
    const auto a = std::chrono::steady_clock::now();
    fn();
    const auto b = std::chrono::steady_clock::now();
    t.push_back(std::chrono::duration<double, std::nano>(b - a).count() / static_cast<double>(n));
  }
  // Minimum over repetitions: the least disturbed run (this machine is a
  // shared virtual CPU, where the median moves with background load).
  return *std::min_element(t.begin(), t.end());
}

struct Row {
  std::string name;
  double ns;
  double avg_len;
};

}  // namespace

int main(int argc, char** argv) {
  std::string only, dataset_only;
  int reps = 15;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--only" && i + 1 < argc) only = argv[++i];
    else if (a == "--dataset" && i + 1 < argc) dataset_only = argv[++i];
    else if (a == "--reps" && i + 1 < argc) reps = std::atoi(argv[++i]);
  }
  std::printf("# library: %s\n", LIB_NAME);
  for (const std::string ds : {"canada", "mesh", "unit", "bits"}) {
    if (!dataset_only.empty() && ds != dataset_only) continue;
    const auto v = load(ds);
    const std::size_t n = v.size();
    std::vector<char> buf(n * sfio::kMaxChars + 64);
    std::vector<Row> rows;
    auto want = [&](const char* name) { return only.empty() || only == name; };

    // ---------------- printing ----------------
    auto print_with = [&](auto&& one) {
      char* p = buf.data();
      for (double d : v) {
        p = one(p, d);
        *p++ = '\n';
      }
      return static_cast<std::size_t>(p - buf.data());
    };
    auto add_print = [&](const char* name, auto&& one) {
      if (!want(name)) return;
      std::size_t bytes = 0;
      const double ns = best_ns_per_value([&] { bytes = print_with(one); g_sink = g_sink + bytes; }, n, reps);
      rows.push_back({name, ns, static_cast<double>(bytes) / static_cast<double>(n) - 1});
    };
    add_print("print/sfio::to_chars", [](char* p, double d) { return sfio::to_chars(p, d); });
    add_print("print/std::to_chars", [](char* p, double d) { return std::to_chars(p, p + 64, d).ptr; });
    add_print("print/snprintf %.17g", [](char* p, double d) { return p + std::snprintf(p, 64, "%.17g", d); });
    if (want("print/sfio batch")) {
      std::size_t bytes = 0;
      const double ns = best_ns_per_value(
          [&] {
            bytes = static_cast<std::size_t>(sfio::to_chars_batch(v.data(), n, buf.data(), '\n') - buf.data());
            g_sink = g_sink + bytes;
          },
          n, reps);
      rows.push_back({"print/sfio batch", ns, static_cast<double>(bytes) / static_cast<double>(n) - 1});
    }
    if (want("print/sfio core only")) {
      const double ns = best_ns_per_value(
          [&] {
            std::uint64_t acc = 0;
            for (double d : v) {
              if (d == 0) continue;
              const auto r = sfio::to_decimal(d);
              acc += r.f + static_cast<std::uint64_t>(r.k);
            }
            g_sink = g_sink + acc;
          },
          n, reps);
      rows.push_back({"print/sfio core only", ns, 0});
    }

    // ---------------- parsing (shortest strings of the dataset) ----------------
    std::vector<std::string> strs;
    strs.reserve(n);
    for (double d : v) {
      char t[sfio::kMaxChars];
      strs.emplace_back(t, sfio::to_chars(t, d));
    }
    auto add_parse = [&](const char* name, auto&& one) {
      if (!want(name)) return;
      const double ns = best_ns_per_value(
          [&] {
            double acc = 0;
            for (const auto& s : strs) acc += one(s);
            g_sink = g_sink + static_cast<std::uint64_t>(acc != acc);
          },
          n, reps);
      rows.push_back({name, ns, 0});
    };
#ifdef SFIO_STATS
    sfio::detail::fallback_count = 0;
#endif
    add_parse("parse/sfio::from_chars", [](const std::string& s) {
      double d;
      sfio::from_chars(s.data(), s.data() + s.size(), d);
      return d;
    });
#if HAS_STD_FROM_CHARS_DOUBLE
    add_parse("parse/std::from_chars", [](const std::string& s) {
      double d;
      std::from_chars(s.data(), s.data() + s.size(), d);
      return d;
    });
#endif
    add_parse("parse/strtod", [](const std::string& s) { return std::strtod(s.c_str(), nullptr); });

    std::printf("\n## %s (%zu values)\n", ds.c_str(), n);
    std::printf("%-26s %10s %12s\n", "function", "ns/value", "avg length");
    for (const auto& r : rows) {
      if (r.avg_len > 0) std::printf("%-26s %10.2f %12.2f\n", r.name.c_str(), r.ns, r.avg_len);
      else std::printf("%-26s %10.2f %12s\n", r.name.c_str(), r.ns, "");
    }
#ifdef SFIO_STATS
    std::printf("parser fallbacks: %llu of %zu calls\n",
                static_cast<unsigned long long>(sfio::detail::fallback_count), n * static_cast<std::size_t>(reps));
#endif
  }
  return 0;
}

# shortest-float

**Shortest round-trip float → text and correctly rounded text → float, in header-only C++20, written from scratch and verified exhaustively.**

Every language runtime converts floating-point numbers to text and back (JSON, CSV, logging, `printf`, `repr`). The modern requirement is strict: print the *shortest* string that parses back to exactly the same number, and parse any decimal to the *correctly rounded* binary value. This project implements both directions from first principles:

- **Printer:** the [Schubfach](https://github.com/c4f7fcce9cb06515/Schubfach) algorithm with 128-bit fixed-point arithmetic and round-to-odd products. Digits are produced eight at a time with SWAR (SIMD within a register), and trailing zeros are stripped with a single count-leading-zeros. A layout stage reproduces `std::to_chars` **byte for byte**, including the standard's subtle exact-integer rule.
- **Parser:** the Clinger fast path, then the Eisel–Lemire algorithm on a 128-bit power-of-five table, with SWAR eight-digit scanning and an exact `strtod` fallback for the rare leftovers.

The work is aimed at the open problems listed in a 2026 experimental review of the field (Champagne Gareau & Lemire, [arXiv:2603.06581](https://arxiv.org/abs/2603.06581)): guaranteed shortest *strings* (they found implementations producing up to 30% longer output), faster string generation, and batch conversion.

The maths and proofs are in [`docs/writeup.pdf`](docs/writeup.pdf).

## Correctness

| Test | Size | Checked against |
|---|---|---|
| **Every 32-bit float** | 4,294,967,296 | byte-identical to `std::to_chars`, and exact `strtof` round trip |
| Doubles, structured | 3.0 million | every exponent around powers of two, subnormals, integers, powers of ten |
| Doubles, random | 100 million | random bit patterns and `[0,1)`, vs libstdc++ (and 20 million vs libc++) |
| SWAR digit routine | 100 million | every input below 10^8 |
| Parser hard cases | 240,013 | exact halfway points between doubles and nudged neighbours (exact arithmetic in Python) |
| Parser random | 12 million | shortest, `%.17g`, `%.25e`, `%.40e` and random digit strings vs `strtod` |
| Sanitizers | all suites | AddressSanitizer + UndefinedBehaviorSanitizer, GCC and Clang |

Every test passes. The only difference from LLVM's library is the implementation-defined spelling of signalling NaNs (`nan(snan)`).

## Performance

Intel Xeon 2.1 GHz (shared cloud VM), GCC 13.3 + libstdc++ and Clang 18 + libc++, `-O3`. Datasets: `canada` and `mesh` (as in the 2026 review), `unit` (uniform in [0,1)), `bits` (uniform random bit patterns). Wall-clock times on this machine vary by about ±20% between runs, so the main comparison uses **instruction counts** (Valgrind), which are deterministic.

**Instructions per value, printing** (including the benchmark loop, same for all):

| | canada | mesh | unit | bits |
|---|---|---|---|---|
| this work (GCC) | **325** | **302** | **322** | **338** |
| libstdc++ `std::to_chars` | 624 | 441 | 609 | 470 |
| this work (Clang) | **282** | **260** | **289** | **297** |
| libc++ `std::to_chars` | 431 | 332 | 409 | 409 |

That is **28–48% fewer instructions than GCC's standard library and 22–35% fewer than LLVM's**.

Findings:
- **Against GCC's `std::to_chars`:** up to 28% faster in wall time (canada, unit), level on random bit patterns.
- **Against LLVM's `std::to_chars`:** slower in wall time *despite* fewer instructions. libc++'s table-driven digit stage keeps dependency chains short, while the SWAR multiplications form a longer chain. Instruction count is not latency.
- **Where the time goes:** the Schubfach core is 107–124 instructions per value and about half of the time; digits and layout are the other half. This agrees with the review's observation that string generation is now a large share of the cost.
- **A compiler-induced store-forwarding stall.** The first version ran at 58 ns per value with Clang against 33 ns with GCC, from identical source. Timing each stage isolated the layout function. Clang passed the digit words through the stack and reloaded them with one 16-byte load right after two 8-byte stores, a load the CPU cannot forward from its store buffer. Forcing the helpers inline keeps them in registers: Clang dropped to 32 ns.
- **Batch conversion:** interleaving four independent conversions gave no consistent gain. An out-of-order core already overlaps independent work, and true SIMD batching would need 64×128-bit vector multiplies that neither AVX2 nor NEON provides.
- **Parser:** 4.3–5.3× faster than `strtod`, and within about ±11% of libstdc++'s `std::from_chars` (which embeds fast_float). Clang 18's libc++ has **no** floating-point `std::from_chars` at all. The `strtod` fallback never ran on the real datasets, and ran for 0.05% of random bit patterns (subnormal results).
- **Shortest vs `%.17g`:** `printf("%.17g")` round-trips but prints 2–19% more characters and is about 5–9× slower.

### Apple Silicon (ARM)

MacBook Air (Apple Silicon), Apple Clang with libc++, `-O3 -march=native`, minimum of 31 runs ([`results/bench_apple_silicon.txt`](results/bench_apple_silicon.txt)):

| ns per value | canada | mesh | unit | bits |
|---|---|---|---|---|
| this work, `to_chars` | 16.2 | **12.8** | 21.2 | **21.3** |
| this work, batch | **14.9** | **12.2** | 19.7 | **20.4** |
| libc++ `std::to_chars` | 15.8 | 14.3 | **17.8** | 25.5 |
| `snprintf("%.17g")` | 220.0 | 123.1 | 222.9 | 484.2 |
| this work, `from_chars` | **11.8** | **5.9** | **10.1** | **20.6** |
| `strtod` | 16.9 | 11.0 | 19.1 | 27.7 |

- **The x86 result reverses on ARM.** On the Intel machine this printer lost to libc++ on every dataset. On Apple Silicon it is 10–16% faster on mesh and bits, level on canada, and 19% slower only on unit. This is consistent with the latency explanation above: Apple's very wide out-of-order cores hide the longer multiplication chain of the SWAR digit stage.
- **Batch conversion helps on ARM** (4–8% over scalar, and 6–20% faster than libc++ on three datasets), although it made no consistent difference on x86.
- **The core is a smaller share on ARM:** Schubfach takes 29–41% of the total time, so the digit and layout stages matter even more.
- **Apple's `strtod` is much faster than glibc's,** so the parser's lead shrinks from 4.3–5.3× (Linux) to 1.3–1.9×.

Raw outputs: [`results/`](results/).

## Usage

```cpp
#include "sfio/print.hpp"
#include "sfio/parse.hpp"

char buf[sfio::kMaxChars];
char* end = sfio::to_chars(buf, 0.1);          // "0.1" (same bytes as std::to_chars)

double d;
auto r = sfio::from_chars(buf, end, d);         // d == 0.1, r.ptr == end

auto dec = sfio::to_decimal(1e23);              // {f = 1, k = 23}: digits only, your own layout
```

Requires C++20, GCC or Clang (uses `unsigned __int128`), and a little-endian CPU (x86-64, ARM64).

## Build, test, benchmark

```bash
make test             # quick suite, about a minute
make test-exhaustive  # all 2^32 floats (about 3 minutes on 2 cores)
make sanitize         # ASan + UBSan
make data             # download the canada / mesh datasets
make bench            # GCC + libstdc++
make bench-clang      # Clang + libc++
make tables           # regenerate and re-verify the tables
```

## Layout

```
include/sfio/print.hpp    Schubfach, SWAR digits, layout, batch API
include/sfio/parse.hpp    Clinger, Eisel-Lemire, SWAR scanning, fallback
include/sfio/tables.hpp   generated: 126-bit powers of ten, 128-bit powers of five
tools/gen_tables.py       table generator; verifies the fixed-point logarithms exactly
tools/gen_parse_vectors.py  hard parsing cases with exact expected results
tests/                    test_print.cpp, test_parse.cpp
bench/bench.cpp           benchmarks
docs/writeup.pdf          derivations, proofs, analysis
```

## Limitations

- Two machines (a shared x86 VM and an Apple Silicon laptop); results on other CPUs (AMD, AWS Graviton) may differ.
- A lower-latency digit stage (two-digit lookup tables, as in Ryu and Dragonbox) should close the gap to libc++.
- The parser handles `double` only, and subnormal results go through the `strtod` fallback.

## References

R. Giulietti, *The Schubfach way to render doubles* (2021) · U. Adams, *Ryū* (PLDI 2018) · J. Jeon, *Dragonbox* (2020) · D. Lemire, *Number parsing at a gigabyte per second* (SPE 2021) · N. Mushtak & D. Lemire, *Fast number parsing without fallback* (SPE 2023) · W. Clinger, *How to read floating point numbers accurately* (PLDI 1990) · G. Steele & J. White, *How to print floating-point numbers accurately* (PLDI 1990) · J. Champagne Gareau & D. Lemire, *Converting binary floating-point numbers to shortest decimal strings: an experimental review* (2026).

#!/usr/bin/env python3
"""Hard test vectors for the parser, with expected results from Python's
float(), which is correctly rounded (it uses David Gay's algorithm).

Writes tests/data/parse_vectors.txt: one '<string> <expected bits in hex>' per line.
Cases: exact halfway points between adjacent doubles (round-to-even decides),
the same points nudged by one unit in a far digit, long digit strings, the
subnormal range and overflow boundaries.
"""
import random
import struct
from decimal import Decimal, getcontext
from fractions import Fraction
from pathlib import Path

getcontext().prec = 2000
ROOT = Path(__file__).resolve().parents[1]


def bits(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def exact_decimal(fr):
    """Exact decimal expansion of a dyadic rational."""
    d = Decimal(fr.numerator) / Decimal(fr.denominator)
    s = format(d, "f")
    return s


def main():
    rng = random.Random(2026)
    lines = []

    def add(s):
        lines.append(f"{s} {bits(float(s)):016x}")

    for _ in range(40000):
        # a random normal double and the exact midpoint to its successor
        e = rng.randint(-1021, 1023)
        m = rng.getrandbits(52) | (1 << 52)
        v = Fraction(m, 1) * (Fraction(2) ** (e - 52))
        ulp = Fraction(2) ** (e - 52)
        mid = v + ulp / 2
        s = exact_decimal(mid)
        if len(s) > 1200:
            continue
        add(s)
        # nudged just above / below the midpoint
        add(s + "1" if "." in s else s + ".1")
        sd = Decimal(s)
        below = sd - Decimal(10) ** (sd.adjusted() - 900)
        add(format(below, "f")[:1300])
    for _ in range(40000):
        # midpoints in scientific form with many digits, in the subnormal range too
        e = rng.randint(-1074, 1023)
        m = rng.getrandbits(52)
        v = Fraction(m, 1) * Fraction(2) ** (e - 52) if e > -1022 else Fraction(m, 1) * Fraction(2) ** -1074
        s = format(Decimal(v.numerator) / Decimal(v.denominator), ".40e")
        add(s)
    for _ in range(40000):
        digits = "".join(rng.choice("0123456789") for _ in range(rng.randint(1, 40)))
        add(f"{digits}e{rng.randint(-360, 330)}")
        add(f"0.{digits}e{rng.randint(-330, 330)}")
    for s in ["1.7976931348623157e308", "1.7976931348623158e308", "1.7976931348623159e308",
              "2.4703282292062327e-324", "2.4703282292062328e-324", "4.9406564584124654e-324",
              "2.2250738585072011e-308", "2.2250738585072012e-308", "9007199254740993",
              "9007199254740995", "123456789012345678901234567890", "1e23", "8.98846567431158e307"]:
        add(s)
    out = ROOT / "tests" / "data" / "parse_vectors.txt"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(lines) + "\n")
    print(f"wrote {len(lines)} vectors to {out.relative_to(ROOT)}")


if __name__ == "__main__":
    main()

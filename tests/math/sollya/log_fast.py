# constants for the std/math log_fast table: python3 log_fast.py
import struct

from mpmath import log, mp, mpf

mp.prec = 300


def double_bits(x):
    return struct.unpack("<Q", struct.pack("<d", float(x)))[0]


def from_bits(b):
    return struct.unpack("<d", struct.pack("<Q", b))[0]


# z in [0.6875, 1.375) in 128 steps; c the middle of each, 1/c rounded to a double, and
# -ln(1/c) as a multiple of 2^-32 and a double, so k ln2_high plus the first is exact
OFFSET = 0x3FE6000000000000
words = []
largest = mpf(0)
for i in range(128):
    low = mpf(from_bits(OFFSET + (i << 45)))
    high = mpf(from_bits(OFFSET + ((i + 1) << 45)))
    inverse = float(2 / (low + high))
    logc = -log(mpf(inverse))
    top = mpf(round(logc * 2**32)) / 2**32
    words += [double_bits(inverse), double_bits(top), double_bits(logc - top)]
    for z in (low, high):
        largest = max(largest, abs(z * mpf(inverse) - 1))
print("largest |z / c - 1|", float(largest))
for k in range(0, len(words), 4):
    print("  " + ", ".join("0x%016x" % w for w in words[k:k + 4]) + ",")

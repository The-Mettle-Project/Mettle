# constants for the std/math log_fast tables: python3 log_fast.py
import struct

from mpmath import log, mp, mpf

mp.prec = 300


def double_bits(x):
    return struct.unpack("<Q", struct.pack("<d", float(x)))[0]


def from_bits(b):
    return struct.unpack("<d", struct.pack("<Q", b))[0]


def show(name, words, per_line):
    print(name)
    for k in range(0, len(words), per_line):
        print("  " + ", ".join("0x%016x" % w for w in words[k:k + per_line]) + ",")


# z in [0.6875, 1.375) in 128 steps; c the middle of each and 1/c rounded to a double. LOG_STEPS
# holds 1/c and -ln(1/c) as a multiple of 2^-32 and a double, so k ln2_high plus the first is
# exact; LOG2_STEPS -log2(1/c) as a multiple of 2^-42 and a double, so k plus the first is exact;
# LOG10_STEPS -log10(1/c) as a multiple of 2^-43 and a double, so k log10(2)_high plus the first
# is exact
OFFSET = 0x3FE6000000000000
words, words2, words10 = [], [], []
largest = mpf(0)
for i in range(128):
    low = mpf(from_bits(OFFSET + (i << 45)))
    high = mpf(from_bits(OFFSET + ((i + 1) << 45)))
    inverse = float(2 / (low + high))
    for target, scale, places in ((words, log(mpf(inverse)), 32),
                                  (words2, log(mpf(inverse)) / log(2), 42),
                                  (words10, log(mpf(inverse)) / log(10), 43)):
        value = -scale
        top = mpf(round(value * 2**places)) / 2**places
        if target is words:
            target.append(double_bits(inverse))
        target += [double_bits(top), double_bits(value - top)]
    for z in (low, high):
        largest = max(largest, abs(z * mpf(inverse) - 1))
print("largest |z / c - 1|", float(largest))
inverse_ln2 = 1 / log(2)
inverse_ln10 = 1 / log(10)
log10_two = log(2) / log(10)
log10_two_high = mpf(round(log10_two * 2**43)) / 2**43
print("1/ln2", float(inverse_ln2), float(inverse_ln2 - float(inverse_ln2)))
print("1/ln10", float(inverse_ln10), float(inverse_ln10 - float(inverse_ln10)))
print("log10(2)", float(log10_two_high), float(log10_two - log10_two_high))
show("LOG_STEPS", words, 4)
show("LOG2_STEPS", words2, 4)
show("LOG10_STEPS", words10, 4)

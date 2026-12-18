# constants for the std/math sine_pair table: python3 trig_fast.py
import struct

from mpmath import mp, mpf, pi, sinpi

mp.prec = 300


def double_bits(x):
    return struct.unpack("<Q", struct.pack("<d", float(x)))[0]


# sin(j pi / 128) for j in 0..256 as a double and the double nearest the rest, so cos is j + 64
words = []
for j in range(256):
    value = sinpi(mpf(j) / 128)
    high = float(value)
    words += [double_bits(high), double_bits(value - high)]
first = float(pi / 128)
second = float(pi / 128 - first)
print("pi / 128", first.hex(), second.hex(), float(pi / 128 - first - second))
for k in range(0, len(words), 4):
    print("  " + ", ".join("0x%016x" % w for w in words[k:k + 4]) + ",")

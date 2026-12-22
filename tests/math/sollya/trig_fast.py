import struct

from mpmath import mp, mpf, pi, sinpi

mp.prec = 300


def double_bits(x):
    return struct.unpack("<Q", struct.pack("<d", float(x)))[0]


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

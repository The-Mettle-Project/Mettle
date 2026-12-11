import struct
from mpmath import mp, mpf, pi, floor

mp.prec = 600


def word(v):
    return '0x%016X' % struct.unpack('<Q', struct.pack('<d', float(v)))[0]


def cut(v, low):
    return floor(v * mpf(2) ** low) * mpf(2) ** -low


c = 128 / pi
for g in range(14):
    e0 = 8 * g - 3
    left = c - cut(c, e0 - 8)
    first = cut(left, e0 + 20)
    second = cut(left - first, e0 + 48)
    assert first < mpf(2) ** (8 - e0) and second < mpf(2) ** (-20 - e0)
    print('  ' + ', '.join(word(v) for v in (first, second, left - first - second)) + ',')

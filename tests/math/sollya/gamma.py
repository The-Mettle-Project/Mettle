# constants for the std/math lgamma and tgamma kernels in double_double: python3 gamma.py (mpmath)
import struct
from mpmath import mp, mpf, euler, log, pi, bernoulli, loggamma, floor

mp.prec = 600


def bits(v):
    return '0x%016X' % struct.unpack('<Q', struct.pack('<d', float(v)))[0]


def limbs(v):
    # a whole limb and five fraction limbs of 64 bits, short of v by under 2^-320
    whole = int(floor(v))
    rest = v - whole
    out = [whole]
    for _ in range(5):
        rest *= mpf(2) ** 64
        digit = int(floor(rest))
        out.append(digit)
        rest -= digit
    return ', '.join('0x%016X' % d for d in out)


# lgamma_stirling_fast: the series terms to 1 / a^15 and ln(2 pi) / 2 as a pair
stirling = [bernoulli(2 * k) / (2 * k * (2 * k - 1)) for k in range(1, 9)]
print('stirling', ', '.join(repr(float(c)) for c in stirling))
w = mpf(1) / 12
print('stirling truncation 2^%.1f' % float(log(abs(bernoulli(18) / (18 * 17) * w ** 17)
                                              / loggamma(12), 2)))
half = log(2 * pi) / 2
print('half log two pi', bits(half), bits(half - float(half)))

# the fixed-point paths: STIRLING_FIXED for y >= 128, then the other constants
for k in range(1, 31):
    print('STIRLING_FIXED', k, limbs(abs(bernoulli(2 * k)) / (2 * k * (2 * k - 1))
                                     / mpf(128) ** (2 * k - 1)))
omitted = abs(bernoulli(62)) / (62 * 61) / mpf(128) ** 61
print('stirling fixed first omitted term 2^%.1f' % float(log(omitted, 2)))
print('HALF_LOG_TWO_PI_FIXED', limbs(half))
print('LOG_PI_FIXED', limbs(log(pi)))
print('EULER_FIXED', limbs(+euler))
print('GAMMA_SLOPE_FIXED', limbs(euler ** 2 / 2 + pi ** 2 / 12))

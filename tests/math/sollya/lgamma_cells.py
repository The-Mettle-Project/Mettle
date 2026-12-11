# LGAMMA_CELLS for std/math gamma_stages: python3 lgamma_cells.py (mpmath)
# cell k covers [lo, lo + 2^e / 16) for lo = 2^e (1 + (k mod 16) / 16), e = k / 16 - 1, so the
# cells run from 0.5 to 12. each holds q0 .. q2 as pairs, q3 .. q10, the center and the root r of
# a polynomial in v = x - center within 2^-68 of ln gamma(x) / (x - r), with r = 1 below 1.5625
import struct
from mpmath import mp, mpf, loggamma, chebyfit, log, cos, pi, matrix, qr_solve

mp.prec = 200
DEGREE = 10


def word(v):
    return '0x%016X' % struct.unpack('<Q', struct.pack('<d', float(v)))[0]


def split(v):
    high = float(v)
    return [high, float(v - high)]


def quotient(center, root):
    def q(v):
        x = center + v
        if abs(x - root) < mpf(10) ** -50:
            h = mpf(10) ** -40
            return (q(v + h) + q(v - h)) / 2
        return loggamma(x).real / (x - root)
    return q


def fit(q, half):
    # q3 rounds to a double first, and a weighted least squares fit at chebyshev nodes refits the
    # rest around it
    q3 = mpf(float(chebyfit(q, [-half, half], DEGREE + 1)[::-1][3]))
    free = [j for j in range(DEGREE + 1) if j != 3]
    nodes = [cos(pi * (2 * i + 1) / 160) for i in range(80)]
    a = matrix(80, len(free))
    b = matrix(80, 1)
    for i, u in enumerate(nodes):
        weight = 1 / abs(q(half * u))
        for m, j in enumerate(free):
            a[i, m] = u ** j * weight
        b[i] = (q(half * u) - q3 * (half * u) ** 3) * weight
    solved = qr_solve(a, b)[0]
    return [solved[free.index(j)] / half ** j if j != 3 else q3 for j in range(DEGREE + 1)]


def main():
    words = []
    worst = 0
    ratios = [0] * (DEGREE + 1)
    for k in range(72):
        e = k // 16 - 1
        half = mpf(2) ** e / 32
        center = mpf(2) ** e * (1 + mpf(k % 16) / 16) + half
        root = 1 if k < 25 else 2
        q = quotient(center, mpf(root))
        poly = fit(q, half)
        stored = split(poly[0]) + split(poly[1]) + split(poly[2]) + [float(c) for c in poly[3:]]
        exact = [mpf(stored[0]) + stored[1], mpf(stored[2]) + stored[3]]
        exact += [mpf(stored[4]) + stored[5]] + [mpf(c) for c in stored[6:]]
        error = 0
        smallest = abs(q(0))
        for i in range(2001):
            v = -half + 2 * half * i / 2000
            value = q(v)
            smallest = min(smallest, abs(value))
            error = max(error, abs(sum(c * v ** j for j, c in enumerate(exact)) / value - 1))
        for j in range(1, DEGREE + 1):
            ratios[j] = max(ratios[j], abs(exact[j]) * half ** j / smallest)
        worst = max(worst, error)
        print('# cell %d [%s, %s) fit 2^%.2f' % (k, float(center - half), float(center + half),
                                                 float(log(error, 2))))
        words.extend(word(c) for c in stored + [center, root])
    print('# worst fit 2^%.2f' % float(log(worst, 2)))
    print('# q_j h^j / |q| ' + ' '.join('2^%.1f' % float(log(r, 2)) for r in ratios[1:]))
    print('const LGAMMA_CELLS: uint64[%d] = [' % len(words))
    for i in range(0, len(words), 4):
        last = i + 4 >= len(words)
        print('  ' + ', '.join(words[i:i + 4]) + ('' if last else ','))
    print('];')


if __name__ == '__main__':
    main()

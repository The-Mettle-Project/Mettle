# GAMMA_CELLS for std/math gamma_stages: python3 gamma_cells.py (mpmath and sollya)
# cell i covers [2 + i / 8, 2 + (i + 1) / 8) and holds c0 .. c8 of a polynomial in t = z - center
# fit by sollya's fpminimax to a degree 40 taylor series of gamma at the center, each cell within
# 2^-53.8 of gamma(z)
import struct
import subprocess
from mpmath import mp, mpf, gamma, taylor, nstr

mp.dps = 80
CELLS = 8
DEGREE = 8


def word(v):
    return '0x%016X' % struct.unpack('<Q', struct.pack('<d', v))[0]


lines = ['prec = 300;', 'display = hexadecimal;']
for i in range(CELLS):
    center = mpf(2) + (mpf(i) + mpf(1) / 2) / CELLS
    series = taylor(gamma, center, 40)
    terms = ' + '.join('(%s) * x^%d' % (nstr(a, 70), k) for k, a in enumerate(series))
    half = '1/%d' % (2 * CELLS)
    lines.append('f = %s;' % terms)
    lines.append('p = fpminimax(f, %d, [|D...|], [-%s; %s], relative);' % (DEGREE, half, half))
    lines.append('for k from 0 to %d do print(coeff(p, k));' % DEGREE)
out = subprocess.run(['sollya'], input='\n'.join(lines) + '\n', capture_output=True,
                     text=True).stdout
values = [float.fromhex(v) for v in out.split() if v.startswith(('0x', '-0x'))]
words = [word(v) for v in values]
for k in range(0, len(words), 4):
    print('  ' + ', '.join(words[k:k + 4]) + ',')

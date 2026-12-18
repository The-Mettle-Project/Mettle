# tan in std/math/trig: python3 tan_cell.py
# one gappa proof per cell of TANGENT_CELLS bounds the pair against the cell's polynomial at
# t + t_low, which tests/math/sollya/tan.sol bounds against tan; tangent_inverse.g bounds the
# reciprocal, and the largest bound on each path, with the rounding of low - bound and low + bound,
# must stay under the bound tan tests. each rounding is a relative error under 2^-52 in every mode
import os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, '../../../stdlib/std/math/trig_stages.mettle')
TRIG = os.path.join(HERE, '../../../stdlib/std/math/trig.mettle')
SMALL_PROOF = os.path.join(HERE, 'tangent_small.g')

# tan.sol: the cells within 2^-71.79 of tan
CELL_FIT = 2.0 ** -71.79
# tangent_small.g: cell 0 within 2.24e-20 of its polynomial, the low part under 1.3e-5
SMALL = 2.24e-20
SMALL_RATIO = 1.3e-5
# tangent_inverse.g: within 2^-100, the low part under 2^-50, for a low part under 2^-11
INVERSE = 2.0 ** -100
INVERSE_RATIO = 2.0 ** -50
INVERSE_INPUT = 2.0 ** -11
# the part of pi/256 the reduction leaves out, 2^-116.04 k, over |y| >= 2^-40 k in cell 0 and over
# tan's slope past pi/512 elsewhere, with the rounding of y_low
REDUCTION = 2.0 ** -75
ULP = 2.0 ** -52

CELL = '''@rnd = float<ieee_64, ne>;
{constants}
square = t * t * (1 + e1);
fourth = square * square * (1 + e2);
n0 = (c3 + t * c4) * (1 + e3);
n1 = (c5 + t * c6) * (1 + e4);
near = (n0 + square * n1) * (1 + e5);
m0 = (c7 + t * c8) * (1 + e6);
far = (m0 + square * c9) * (1 + e7);
rest = (near + fourth * far) * (1 + e8);
linear = c1h * t * (1 + e9);
base = (c0l + t * c1l) * (1 + e10);
tail1 = (c1h * t - linear + base) * (1 + e11);
bend = (c1h + t * (2 * c2)) * (1 + e12);
q = (tail1 + sl * bend) * (1 + e13);
cube = square * t * (1 + e14);
q3 = (q + cube * rest) * (1 + e15);
high = (c0h + linear) * (1 + e16);
r2 = (((c0h - high) + linear) * (1 + e17) + q3) * (1 + e18);
low = (r2 + c2 * square) * (1 + e19);

Near = c3 + t * c4 + t * t * (c5 + t * c6);
Far = c7 + t * c8 + t * t * c9;
R = Near + t * t * t * t * Far;
S = c1h + 2 * c2 * t;
Pf = c0h + c0l + t * (c1h + c1l) + c2 * t * t + t * t * t * R + sl * S;
u = t + sl;
Pi = c0h + c0l + u * (c1h + c1l + u * (c2 + u * (c3 + u * (c4 + u * (c5 + u * (c6 + u * (c7
  + u * (c8 + u * c9))))))));

{{ t in [-{wide}, {wide}] /\\ sl in [-{sl}, {sl}] /\\ {errors}
  -> (high + low - Pi) / Pi in ? /\\ low / high in ? }}

c1h * t - linear -> -(c1h * t) * e9;
(c0h - high) + linear -> -(c0h + linear) * e16;
high + low - Pf -> -(c0h + linear) * e16 * e17 + (r2 + c2 * square) * e19
  + (((c0h - high) + linear) * (1 + e17) + q3) * e18 + (q + cube * rest) * e15
  + (tail1 + sl * bend) * e13 + (c1h * t - linear + base) * e11 + (c0l + t * c1l) * e10
  + sl * (c1h + t * (2 * c2)) * e12 + c2 * t * t * e1
  + (square * t * e14 + t * t * t * e1) * rest + t * t * t * (rest - R);
rest - R -> (near + fourth * far) * e8 + (near - Near) + fourth * (far - Far)
  + (fourth - t * t * t * t) * Far;
near - Near -> (n0 + square * n1) * e5 + (c3 + t * c4) * e3 + square * (c5 + t * c6) * e4
  + t * t * e1 * (c5 + t * c6);
far - Far -> (m0 + square * c9) * e7 + (c7 + t * c8) * e6 + t * t * e1 * c9;
fourth - t * t * t * t -> square * square * e2 + t * t * e1 * (square + t * t);
Pi - Pf -> sl * (c1l + sl * c2 + {expansion});
(high + low - Pi) / Pi -> ((high + low - Pf) - (Pi - Pf)) / Pi;
'''

CELLS = 128
# |t| <= pi/512 (1 + 2^-20), from k rounded within 2^-24 of a / (pi/256) past a half, and
# |t_low| <= 2^-52 |t| + 2^-86, the 2^-86 where k pi/256 cancels most of a and reduced - y rounds
WIDE = '0x1.921fce663e25dp-8'
SL = '0x1.9221p-60'

NAMES = ['c0h', 'c0l', 'c1h', 'c1l'] + ['c%d' % j for j in range(2, 10)]
RESULT = r'in \[([^ ]+) \{([^,]+), [^}]+\}, ([^ ]+) \{([^,]+), [^}]+\}\]'


def cells():
    text = open(STAGES).read()
    body = re.search(r'const TANGENT_CELLS: uint64\[\d+\] = \[(.*?)\];', text, re.S).group(1)
    words = re.findall(r'0x[0-9a-f]{16}', body)
    values = [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]
    return [values[i:i + 12] for i in range(0, len(values), 12)]


def expansion():
    # c_j (u^j - t^j) / sl for j >= 3 as c_j times the sum of u^i t^(j - 1 - i)
    terms = []
    for j in range(3, 10):
        parts = [' * '.join(['u'] * i + ['t'] * (j - 1 - i)) for i in range(j)]
        terms.append('c%d * (%s)' % (j, ' + '.join(parts)))
    return '\n  + '.join(terms)


def run(text):
    with tempfile.NamedTemporaryFile('w', suffix='.g', delete=False) as f:
        f.write(text)
        path = f.name
    done = subprocess.run(['gappa', path], capture_output=True, text=True)
    os.unlink(path)
    found = re.findall(RESULT, done.stdout + done.stderr)
    if done.returncode != 0 or len(found) != 2:
        sys.exit('gappa failed: ' + (done.stdout + done.stderr)[-600:])
    return [max(abs(float(f[1])), abs(float(f[3]))) for f in found]


def cell_bound(k, coefficients):
    constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(NAMES, coefficients))
    errors = ' /\\ '.join('e%d in [-1b-52, 1b-52]' % i for i in range(1, 20))
    text = CELL.format(
        constants=constants,
        wide=WIDE,
        sl=SL,
        errors=errors,
        expansion=expansion(),
    )
    error, ratio = run(text)
    return error + CELL_FIT * (1 + error), ratio


def need(error, ratio):
    # the test is exact when low - bound and low + bound round within the bound's margin
    return (error * (1 + ratio) * (1 + error) + ULP * ratio) / (1 - ULP) ** 2


def tested():
    text = open(TRIG).read()
    found = re.search(r'export fn tan\(.*?high \* ([0-9.]+e-[0-9]+)', text, re.S)
    return float(found.group(1))


def main():
    worst = 0.0
    table = cells()
    assert len(table) == CELLS
    # tangent_small.g proves cell 0 with its coefficients written out
    proof = open(SMALL_PROOF).read()
    for j in (3, 5, 7, 9):
        assert re.search(r'c%d = %s;' % (j, re.escape(table[0][j + 2].hex())), proof)
    for k, coefficients in enumerate(table):
        if k == 0:
            error, ratio = SMALL + CELL_FIT * (1 + SMALL), SMALL_RATIO
        else:
            error, ratio = cell_bound(k, coefficients)
        assert ratio < INVERSE_INPUT
        pair = error + REDUCTION * (1 + error)
        inverse = (INVERSE + pair * (1 + INVERSE)) / (1 - pair)
        worst = max(worst, need(pair, ratio), need(inverse, INVERSE_RATIO))
        print('cell %d pair %.4g low/high %.4g inverse %.4g' % (k, pair, ratio, inverse),
              flush=True)
    bound = tested()
    ok = worst <= bound
    print('tan needs %.4g' % worst, 'tests %.4g' % bound, 'proved' if ok else 'NOT PROVED')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()

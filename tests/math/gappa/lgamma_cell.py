# lgamma_cell, lgamma_cell_shifted and lgamma_small in std/math/gamma_stages: python3 lgamma_cell.py
# one gappa proof per cell of LGAMMA_CELLS bounds the pair from double_double.cell_polynomial
# against the cell's polynomial; tests/math/sollya/lgamma_cells.py bounds that against
# ln gamma(x) / (x - r). the exact factor and the rounding of its product then give the error
# lgamma and lgamma_fast test. each rounding is a relative error under 2^-52 in every mode
import os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, '../../../stdlib/std/math/gamma_stages.mettle')
GAMMA = os.path.join(HERE, '../../../stdlib/std/math/gamma.mettle')

# lgamma_cells.py: each cell within 2^-68.19 of its quotient
FIT = 2.0 ** -68.19
ULP = 2.0 ** -52
# lgamma_fast tests the cells at these, before it adds a logarithm
FAST = 8.3e-20
# lgamma_small for 2^-5 <= x < 0.5: ln gamma(x) >= ln gamma(0.5) > 0.5723 and
# 2^-6 < |ln gamma(1 + x)| < 0.1216 there, and log_fast is within 1.5e-20 of ln x (log_fast.g)
# with a low part under 7.7e-6: r^2 / 2 for |r| < 0.0039, and e times the low part of ln 2
SMALL_LEAST = 0.5723
PART_MOST = 0.1216
LOG_FAST = 1.5e-20
LOG_LOW = 7.7e-6

CELL = '''@rnd = float<ieee_64, ne>;
{constants}
square = v * v * (1 + e1);
fourth = square * square * (1 + e2);
a0 = (q3 + v * q4) * (1 + e3);
a1 = (q5 + v * q6) * (1 + e4);
near = (a0 + square * a1) * (1 + e5);
b0 = (q7 + v * q8) * (1 + e6);
b1 = (q9 + v * q10) * (1 + e7);
far = (b0 + square * b1) * (1 + e8);
rest = (near + fourth * far) * (1 + e9);
linear = q1h * v * (1 + e10);
curve = q2h * square * (1 + e11);
start = (q0h + linear) * (1 + e12);
high = (start + curve) * (1 + e13);
# start is within a factor of 2 of q0h and high of start, so both differences are exact
s1 = ((q0h - start) + linear) * (1 + e14);
s2 = ((start - high) + curve) * (1 + e15);
sums = (s1 + s2) * (1 + e16);
l1 = (v * q1l + q0l) * (1 + e17);
linear_low = ((q1h * v - linear) + l1) * (1 + e18);
t1 = q2l * square * (1 + e19);
t2 = (q2h * (v * v - square) + t1) * (1 + e20);
curve_low = ((q2h * square - curve) + t2) * (1 + e21);
low_sum = (linear_low + curve_low) * (1 + e22);
base = (sums + low_sum) * (1 + e23);
cube = square * v * (1 + e24);
low = (cube * rest + base) * (1 + e25);

Near = q3 + v * q4 + v * v * (q5 + v * q6);
Far = q7 + v * q8 + v * v * (q9 + v * q10);
R = Near + v * v * v * v * Far;
Pf = q0h + q0l + v * (q1h + q1l) + v * v * (q2h + q2l) + v * v * v * R;

{{ v in [{low_v}, {high_v}] /\\ {errors}
  -> (high + low - Pf) / Pf in ? /\\ low / high in ? }}

q1h * v - linear -> -(q1h * v) * e10;
q2h * square - curve -> -(q2h * square) * e11;
v * v - square -> -(v * v) * e1;
(q0h - start) + linear -> -(q0h + linear) * e12;
(start - high) + curve -> -(start + curve) * e13;
high + low - Pf -> -((q0h + linear) * e12 * e14 + (start + curve) * e13 * e15) * (1 + e16)
  - ((q0h + linear) * e12 + (start + curve) * e13) * e16
  + (v * q1l + q0l) * e17 + ((q1h * v - linear) + l1) * e18
  + q2l * v * v * e1 + q2l * square * e19 + (q2h * (v * v - square) + t1) * e20
  + ((q2h * square - curve) + t2) * e21 + (linear_low + curve_low) * e22
  + (sums + low_sum) * e23 + (cube * rest + base) * e25
  + v * v * v * (e1 + e24 + e1 * e24) * rest + v * v * v * (rest - R);
rest - R -> (near + fourth * far) * e9 + (near - Near) + fourth * (far - Far)
  + (fourth - v * v * v * v) * Far;
near - Near -> (a0 + square * a1) * e5 + (q3 + v * q4) * e3 + square * (q5 + v * q6) * e4
  + v * v * e1 * (q5 + v * q6);
far - Far -> (b0 + square * b1) * e8 + (q7 + v * q8) * e6 + square * (q9 + v * q10) * e7
  + v * v * e1 * (q9 + v * q10);
fourth - v * v * v * v -> square * square * e2 + v * v * e1 * (square + v * v);
'''

NAMES = ['q0h', 'q0l', 'q1h', 'q1l', 'q2h', 'q2l'] + ['q%d' % j for j in range(3, 11)]
RESULT = r'in \[([^ ]+) \{([^,]+), [^}]+\}, ([^ ]+) \{([^,]+), [^}]+\}\]'


def cells():
    text = open(STAGES).read()
    body = re.search(r'const LGAMMA_CELLS: uint64\[\d+\] = \[(.*?)\];', text, re.S).group(1)
    words = re.findall(r'0x[0-9A-F]{16}', body)
    values = [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]
    return [values[i:i + 16] for i in range(0, len(values), 16)]


def errors(text):
    used = sorted(set(int(n) for n in re.findall(r'\be(\d+)\b', text)))
    return ' /\\ '.join('e%d in [-1b-52, 1b-52]' % i for i in used)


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


def cell_bound(k, cell):
    constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(NAMES, cell))
    # v = x - center is exact with |v| <= 2^e / 32; in lgamma_cell_shifted 1 + x sits up to
    # 2^-52 past the cell of its rounding
    reach = 2.0 ** (k // 16 - 1) / 32 + 2.0 ** -52
    text = CELL.format(constants=constants, low_v=(-reach).hex(), high_v=reach.hex(),
                       errors=errors(CELL))
    error, ratio = run(text)
    error = error + FIT * (1 + error)
    # the product with the exact factor is exact, then its low part rounds once
    product = error + ULP * (ratio + ULP) * (1 + error)
    return product, ratio + ULP


def need(error, ratio):
    # the test is exact when low - bound and low + bound round within the bound's margin
    return (error * (1 + ratio) * (1 + error) + ULP * ratio) / (1 - ULP) ** 2


def small(error, ratio):
    # the fast two sum is exact, its error a multiple of 2^-58 under 2^-51, and then part_low -
    # log_low and the low part round once each
    difference = ratio * PART_MOST + LOG_LOW
    low = difference + ULP * 4
    absolute = LOG_FAST + error * PART_MOST + ULP * difference + ULP * low
    return need(absolute / SMALL_LEAST, low / SMALL_LEAST)


def tested(name, pattern):
    text = open(GAMMA).read()
    found = re.search(r'%s\(.*?%s([0-9.]+e-[0-9]+)' % (name, pattern), text, re.S)
    return float(found.group(1))


def main():
    table = cells()
    assert len(table) == 72
    worst = 0.0
    worst_need = 0.0
    worst_small = 0.0
    for k, cell in enumerate(table):
        error, ratio = cell_bound(k, cell)
        worst = max(worst, error)
        worst_need = max(worst_need, need(error, ratio))
        if k <= 24:
            worst_small = max(worst_small, small(error, ratio))
        print('cell %d error %.4g low/high %.4g' % (k, error, ratio), flush=True)
    failed = 0
    for name, value, against in [
        ('lgamma above 0.5', worst_need, tested('lgamma_cell', r'__mtl_fma\(cell, ')),
        ('lgamma below 0.5', worst_small, tested('lgamma_small', r'small \* ')),
        ('lgamma_fast', worst, FAST),
    ]:
        ok = value <= against
        failed += not ok
        print(name, 'needs %.4g' % value, 'tests %.4g' % against, 'proved' if ok else 'NOT PROVED')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()

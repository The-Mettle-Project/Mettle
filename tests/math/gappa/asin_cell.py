# asin, acos, asinpi and acospi in std/math/arc: python3 asin_cell.py
# one gappa proof per cell of ASIN_CELLS bounds the pair against the cell's polynomial, two more
# bound acos_cell's pair for each sign against pi/2 less it, and two per
# cell of ROOT_CELLS bound (s + s_low) times the cell's pair against s + s_low times its
# polynomial, with s times the high part rounded as acos takes it and whole as the turns take it;
# tests/math/sollya/asin.sol bounds both against asin. more proofs carry each cell's
# bound through the turns from pi/2 and pi, and the largest bound on each path, with the rounding
# of low - bound and low + bound, must stay under the bound the function tests; asin_small.g and
# over_pi.g cover asin_small and over_pi. each rounding is a relative error under 2^-52 in every
# mode
import math, os, re, struct, subprocess, sys, tempfile
from fractions import Fraction

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, '../../../stdlib/std/math/arc_stages.mettle')
ARC = os.path.join(HERE, '../../../stdlib/std/math/arc.mettle')

# asin.sol: the cells within 2^-73.39 of asin, the root cells within 2^-75.41 of
# asin(sqrt(z)) / sqrt(z) and asin_small's polynomial within 2^-92.49
CELL_FIT = 2.0 ** -73.39
ROOT_FIT = 2.0 ** -75.41
SMALL_FIT = 2.0 ** -92.49
# asin_small.g: the pair within 1.59e-20 of its polynomial, the low part under 4.45e-16
SMALL = 1.59e-20
SMALL_RATIO = 4.45e-16
# over_pi.g: within 2^-100, the low part under 2^-51
OVER_PI = 2.0 ** -100
OVER_PI_RATIO = 2.0 ** -51
# s + s_low against sqrt(z) in asin_half_root, and the error of the pair asinpi and acospi
# renormalize
ROOT_LOW = 2.0 ** -100
RENORMAL = 2.0 ** -103
ULP = 2.0 ** -52
# each row of ACOS_BASES within 3/4 2^-105 of pi/2 - sign c0, checked against PI, and acos(x) is
# over 3/4 for |x| < 1/sqrt(2)
BASE = 2.0 ** -105
PI = Fraction('3.14159265358979323846264338327950288419716939937510')

# the cell's polynomial rest(t) in t, its ideal R and the hints that bound rest - R
POLY = '''square = t * t * (1 + e1);
fourth = square * square * (1 + e2);
n0 = (c3 + t * c4) * (1 + e3);
n1 = (c5 + t * c6) * (1 + e4);
near = (n0 + square * n1) * (1 + e5);
m0 = (c7 + t * c8) * (1 + e6);
m1 = (c9 + t * c10) * (1 + e7);
middle = (m0 + square * m1) * (1 + e8);
far = (c11 + t * c12) * (1 + e9);
upper = (middle + fourth * far) * (1 + e10);
rest = (near + fourth * upper) * (1 + e11);
'''
MODEL = '''Near = c3 + t * c4 + t * t * (c5 + t * c6);
Middle = c7 + t * c8 + t * t * (c9 + t * c10);
Far = c11 + t * c12;
Upper = Middle + t * t * t * t * Far;
R = Near + t * t * t * t * Upper;
'''
HINTS = '''rest - R -> (near + fourth * upper) * e11 + (near - Near) + fourth * (upper - Upper)
  + (fourth - t * t * t * t) * Upper;
near - Near -> (n0 + square * n1) * e5 + (c3 + t * c4) * e3 + square * (c5 + t * c6) * e4
  + t * t * e1 * (c5 + t * c6);
upper - Upper -> (middle + fourth * far) * e10 + (middle - Middle) + fourth * (c11 + t * c12) * e9
  + (fourth - t * t * t * t) * Far;
middle - Middle -> (m0 + square * m1) * e8 + (c7 + t * c8) * e6 + square * (c9 + t * c10) * e7
  + t * t * e1 * (c9 + t * c10);
fourth - t * t * t * t -> square * square * e2 + t * t * e1 * (square + t * t);
'''

CELL = '''@rnd = float<ieee_64, ne>;
{constants}
''' + POLY + '''linear = c1h * t * (1 + e12);
base = (c0l + t * c1l) * (1 + e13);
tail1 = (c1h * t - linear + base) * (1 + e14);
q2 = (tail1 + c2 * (t * t - square)) * (1 + e19);
cube = square * t * (1 + e20);
q3 = (q2 + cube * rest) * (1 + e21);
high = (c0h + linear) * (1 + e23);
r2 = (((c0h - high) + linear) * (1 + e24) + q3) * (1 + e22);
low = (r2 + c2 * square) * (1 + e25);

''' + MODEL + '''Pf = c0h + c0l + t * (c1h + c1l) + c2 * t * t + t * t * t * R;

{{ t in [{low_t}, {high_t}] /\\ {errors}
  -> (high + low - Pf) / Pf in ? /\\ low / high in ? }}

c1h * t - linear -> -(c1h * t) * e12;
(c0h - high) + linear -> -(c0h + linear) * e23;
t * t - square -> -(t * t) * e1;
high + low - Pf -> -(c0h + linear) * e23 * e24 + (r2 + c2 * square) * e25
  + (((c0h - high) + linear) * (1 + e24) + q3) * e22 + (q2 + cube * rest) * e21
  + (tail1 + c2 * (t * t - square)) * e19
  + (c1h * t - linear + base) * e14 + (c0l + t * c1l) * e13
  + (square * t * e20 + t * t * t * e1) * rest + t * t * t * (rest - R);
''' + HINTS

# acos_cell: the same cell with u = g t, g = -sign, in its odd terms, b0 + b1 for pi/2 - sign c0
# and d2 = -sign c2
ACOS_CELL = '''@rnd = float<ieee_64, ne>;
{constants}
u = g * t;
''' + POLY + '''linear = c1h * u * (1 + e12);
base = (b1 + u * c1l) * (1 + e13);
tail1 = (c1h * u - linear + base) * (1 + e14);
q2 = (tail1 + d2 * (t * t - square)) * (1 + e19);
cube = square * u * (1 + e20);
q3 = (q2 + cube * rest) * (1 + e21);
high = (b0 + linear) * (1 + e23);
r2 = (((b0 - high) + linear) * (1 + e24) + q3) * (1 + e22);
low = (r2 + d2 * square) * (1 + e25);

''' + MODEL + '''Pf = b0 + b1 + u * (c1h + c1l) + d2 * t * t + t * t * u * R;

{{ t in [{low_t}, {high_t}] /\\ {errors}
  -> (high + low - Pf) / Pf in ? /\\ low / high in ? }}

c1h * u - linear -> -(c1h * u) * e12;
(b0 - high) + linear -> -(b0 + linear) * e23;
t * t - square -> -(t * t) * e1;
high + low - Pf -> -(b0 + linear) * e23 * e24 + (r2 + d2 * square) * e25
  + (((b0 - high) + linear) * (1 + e24) + q3) * e22 + (q2 + cube * rest) * e21
  + (tail1 + d2 * (t * t - square)) * e19
  + (c1h * u - linear + base) * e14 + (b1 + u * c1l) * e13
  + (square * u * e20 + t * t * u * e1) * rest + t * t * u * (rest - R);
''' + HINTS

# a root cell: R(k / 128 + v) as high + base + s square rest, times s + s_low = s (1 + ds); every
# step scales with s, so s is 1 here
ROOT = '''@rnd = float<ieee_64, ne>;
{constants}
square = v * v * (1 + e1);
fourth = square * square * (1 + e2);
n0 = (r2 + v * r3) * (1 + e3);
n1 = (r4 + v * r5) * (1 + e4);
near = (n0 + square * n1) * (1 + e5);
f0 = (r6 + v * r7) * (1 + e6);
far = (f0 + square * r8) * (1 + e8);
rest = (near + fourth * far) * (1 + e10);
linear = r1h * v * (1 + e11);
base0 = (r0l + v * r1l) * (1 + e12);
tail0 = (r1h * v - linear + base0) * (1 + e13);
high = (r0h + linear) * (1 + e14);
hl = ((r0h - high) + linear) * (1 + e15);
base = (hl + tail0) * (1 + e16);
product = high * (1 + e17);
x1 = (ds * high + (high - product)) * (1 + e18);
x2 = (base + x1) * (1 + e19);
ssq = square * (1 + e20);
out = (ssq * rest + x2) * (1 + e21);

Near = r2 + v * r3 + v * v * (r4 + v * r5);
Far = r6 + v * r7 + v * v * r8;
Rest = Near + v * v * v * v * Far;
Pf = r0h + r0l + v * (r1h + r1l) + v * v * Rest;
Ideal = (1 + ds) * Pf;

{{ v in [{low_v}, {high_v}] /\\ ds in [-{sl}, {sl}] /\\ {errors}
  -> (product + out - Ideal) / Ideal in ? /\\ out / product in ? }}

r1h * v - linear -> -(r1h * v) * e11;
(r0h - high) + linear -> -(r0h + linear) * e14;
high - product -> -high * e17;
product + out - Ideal -> v * v * e1 * (1 + e20) * rest + v * v * e20 * rest + v * v * (rest - Rest)
  + ds * (high - Pf) + ds * high * e18 - high * e17 * e18
  + (hl + tail0) * e16 - (r0h + linear) * e14 * e15 + (base0 - r1h * v * e11) * e13
  + (r0l + v * r1l) * e12 + ssq * rest * e21 + (base + x1) * ((1 + e19) * (1 + e21) - 1);
high - Pf -> (r0h + linear) * e14 + r1h * v * e11 - r0l - v * r1l - v * v * Rest;
rest - Rest -> (near + fourth * far) * e10 + (near - Near) + fourth * (far - Far)
  + (fourth - v * v * v * v) * Far;
near - Near -> (n0 + square * n1) * e5 + (r2 + v * r3) * e3 + square * (r4 + v * r5) * e4
  + v * v * e1 * (r4 + v * r5);
far - Far -> (f0 + square * r8) * e8 + (r6 + v * r7) * e6 + v * v * e1 * r8;
fourth - v * v * v * v -> square * square * e2 + v * v * e1 * (square + v * v);
'''

# turned_from: ph + pl, within 1e-32 of pi/2 or pi, less g (h + hl), where h + hl is within ea of
# the angle
TURN = '''@rnd = float<ieee_64, ne>;
ph = {ph};
pl = {pl};
turned = (ph - g * h) * (1 + e1);
de = ((ph - turned) - g * h) * (1 + e2);
pr = (de + pl) * (1 + e3);
low = (pr - g * hl) * (1 + e4);
computed = turned + low;
Ideal = ph + pl + dp - g * (h + hl) * (1 + ea);

{{ h in [{h_low}, {h_high}] /\\ hl in [-{hl}, {hl}] /\\ g in [{g_low}, {g_high}]
  /\\ dp in [-1e-32, 1e-32] /\\ ea in [-{ea}, {ea}] /\\ e1 in [-1b-52, 1b-52]
  /\\ e2 in [-1b-52, 1b-52] /\\ e3 in [-1b-52, 1b-52] /\\ e4 in [-1b-52, 1b-52]
  -> (computed - Ideal) / Ideal in ? /\\ low / turned in ? }}

(ph - turned) - g * h -> -(ph - g * h) * e1;
computed - Ideal -> g * (h + hl) * ea - dp
  + (ph - g * h) * e1 * (1 - (1 + e2) * (1 + e3) * (1 + e4)) + pl * ((1 + e3) * (1 + e4) - 1)
  - g * hl * e4;
(computed - Ideal) / Ideal -> (computed - Ideal) / (ph + pl + dp - g * (h + hl) * (1 + ea));
'''

# cells 1 .. 91 hold a < 1/sqrt(2), and root cells 0 .. 19 the z = (1 - a) / 2 of a above it
CELLS = 91
ROOT_CELLS = 20
ROOT_TOP = (1 - float.fromhex('0x1.6a09e667f3bcdp-1')) / 2
HALF_PI = ('0x1.921fb54442d18p0', '0x1.1a62633145c07p-54')
PI_PAIR = ('0x1.921fb54442d18p1', '0x1.1a62633145c07p-53')

NAMES = ['c0h', 'c0l', 'c1h', 'c1l'] + ['c%d' % j for j in range(2, 13)]
ROOT_NAMES = ['r0h', 'r0l', 'r1h', 'r1l'] + ['r%d' % j for j in range(2, 9)]
RESULT = r'in \[([^ ]+) \{([^,]+), [^}]+\}, ([^ ]+) \{([^,]+), [^}]+\}\]'


def table_values(name):
    text = open(STAGES).read()
    body = re.search(r'const %s: uint64\[\d+\] = \[(.*?)\];' % name, text, re.S).group(1)
    words = re.findall(r'0x[0-9a-f]{16}', body)
    return [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]


def cells():
    values = table_values('ASIN_CELLS')
    return [values[i:i + 15] for i in range(16, len(values), 16)]


def root_cells():
    values = table_values('ROOT_CELLS')
    return [values[i:i + 11] for i in range(0, len(values), 16)]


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


def cell_bound(k, coefficients):
    constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(NAMES, coefficients))
    text = CELL.format(
        constants=constants,
        low_t='0' if k == 1 else '-1b-7',
        high_t='0' if k == CELLS else '1b-7',
        errors=errors(CELL),
    )
    error, ratio = run(text)
    return error + CELL_FIT * (1 + error), ratio


def acos_bases(table):
    values = table_values('ACOS_BASES')
    rows = {}
    for k, coefficients in enumerate(table, 1):
        for half, sign in enumerate((1, -1)):
            b0, b1, d2, g = values[k * 8 + half * 4:k * 8 + half * 4 + 4]
            exact = PI / 2 - sign * (Fraction(coefficients[0]) + Fraction(coefficients[1]))
            assert g == -sign and d2 == -sign * coefficients[4]
            assert abs(Fraction(b0) + Fraction(b1) - exact) <= Fraction(BASE) * Fraction(3, 4)
            rows[k, sign] = (b0, b1, d2, g)
    return rows


def acos_cell_bound(k, coefficients, row):
    used = [(n, v) for n, v in zip(NAMES, coefficients) if n not in ('c0h', 'c0l', 'c2')]
    used += list(zip(('b0', 'b1', 'd2', 'g'), row))
    text = ACOS_CELL.format(
        constants=''.join('%s = %s;\n' % (n, v.hex()) for n, v in used),
        low_t='0' if k == 1 else '-1b-7',
        high_t='0' if k == CELLS else '1b-7',
        errors=errors(ACOS_CELL),
    )
    error, ratio = run(text)
    # asin(|x|) <= acos(x) for |x| < 1/sqrt(2), so the fit to asin holds relative to acos
    return error + (CELL_FIT + BASE) * (1 + error), ratio


def root_span(k):
    # z >= 0 and z <= ROOT_TOP, with v = z - k / 128 and |v| < 1/128 in every mode
    return max(-1 / 128, -k / 128), min(1 / 128, ROOT_TOP - k / 128)


def root_bound(k, coefficients, whole):
    constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(ROOT_NAMES, coefficients))
    low_v, high_v = root_span(k)
    text = ROOT.format(
        constants=constants,
        low_v=low_v.hex(),
        high_v=high_v.hex(),
        # |s_low| < 2^-52 s before its three roundings, so under 2^-52 s + 2^-102 s
        sl='%db-102' % (2 ** 50 + 1),
        errors=errors(ROOT),
    )
    if whole:
        text = text.replace('e17 in [-1b-52, 1b-52]', 'e17 in [0, 0]')
    error, ratio = run(text)
    return error + (ROOT_FIT + ROOT_LOW) * (1 + error) * (1 + ROOT_FIT), ratio


def turn(h_low, h_high, ratio, error, g, base):
    text = TURN.format(
        ph=base[0],
        pl=base[1],
        h_low=repr(h_low),
        h_high=repr(h_high),
        hl=repr(ratio * h_high),
        g_low=g[0],
        g_high=g[1],
        ea=repr(error),
    )
    return run(text)


def need(error, ratio):
    # the test is exact when low - bound and low + bound round within the bound's margin
    return (error * (1 + ratio) * (1 + error) + ULP * ratio) / (1 - ULP) ** 2


def over_pi(error):
    return need(error + RENORMAL + OVER_PI * (1 + error + RENORMAL), OVER_PI_RATIO)


def tested(name):
    text = open(ARC).read()
    found = re.search(r'export fn %s\(.*?high \* ([0-9.]+e-[0-9]+)' % name, text, re.S)
    return float(found.group(1))


def main():
    needs = {'asin': 0.0, 'acos': 0.0, 'asinpi': 0.0, 'acospi': 0.0}
    rows = [(0, 2.0 ** -60, 1 / 128 + 2.0 ** -50, SMALL + SMALL_FIT, SMALL_RATIO)]
    table = cells()
    assert len(table) == CELLS
    bases = acos_bases(table)
    for k, coefficients in enumerate(table, 1):
        error, ratio = cell_bound(k, coefficients)
        low = max(1, k - 1) / 128
        high = min(CELLS, k + 1) / 128
        rows.append((k, low - 2.0 ** -50, high + 2.0 ** -50, error, ratio))
    for k, low, high, error, ratio in rows:
        h_low = math.asin(low) * (1 - 2 * ratio) * (1 - 1e-12)
        h_high = math.asin(high) * (1 + 2 * ratio) * (1 + 1e-12)
        one, one_ratio = turn(h_low, h_high, ratio, error, (-1, 1), HALF_PI)
        needs['asin'] = max(needs['asin'], need(error, ratio))
        needs['asinpi'] = max(needs['asinpi'], over_pi(error))
        needs['acospi'] = max(needs['acospi'], over_pi(one))
        if k == 0:
            needs['acos'] = max(needs['acos'], need(one, one_ratio))
            print('small pair %.4g low/high %.4g acos turn %.4g' % (error, ratio, one), flush=True)
            continue
        acos = [acos_cell_bound(k, table[k - 1], bases[k, sign]) for sign in (1, -1)]
        for acos_error, acos_ratio in acos:
            needs['acos'] = max(needs['acos'], need(acos_error, acos_ratio))
        print('cell %d pair %.4g low/high %.4g acos turn %.4g acos cells %.4g %.4g'
              % (k, error, ratio, one, acos[0][0], acos[1][0]), flush=True)
    roots = root_cells()
    assert len(roots) == ROOT_CELLS
    for k, coefficients in enumerate(roots):
        rooted, ratio = root_bound(k, coefficients, False)
        taken, taken_ratio = root_bound(k, coefficients, True)
        low_v, high_v = root_span(k)
        spread = 2 * max(ratio, taken_ratio)
        h_low = math.asin(math.sqrt(k / 128 + low_v)) * (1 - spread) * (1 - 1e-12)
        h_high = math.asin(math.sqrt(k / 128 + high_v)) * (1 + spread) * (1 + 1e-12)
        half, half_ratio = turn(h_low, h_high, taken_ratio, taken, (2, 2), HALF_PI)
        whole, whole_ratio = turn(h_low, h_high, taken_ratio, taken, (2, 2), PI_PAIR)
        needs['asin'] = max(needs['asin'], need(half, half_ratio))
        needs['asinpi'] = max(needs['asinpi'], over_pi(half))
        needs['acos'] = max(needs['acos'], need(rooted, ratio), need(whole, whole_ratio))
        needs['acospi'] = max(needs['acospi'], over_pi(rooted), over_pi(whole))
        print('root cell %d pair %.4g whole %.4g low/high %.4g asin turn %.4g acos from pi %.4g'
              % (k, rooted, taken, ratio, half, whole), flush=True)
    failed = 0
    for name, value in needs.items():
        bound = tested(name)
        ok = value <= bound
        failed += not ok
        print(name, 'needs %.4g' % value, 'tests %.4g' % bound, 'proved' if ok else 'NOT PROVED')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()

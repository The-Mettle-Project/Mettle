import math, os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, '../../../stdlib/std/math/arc_stages.mettle')
ARC = os.path.join(HERE, '../../../stdlib/std/math/arc.mettle')

CELL_FIT = 2.0 ** -73.39
SMALL_FIT = 2.0 ** -92.49
SMALL = 1.59e-20
SMALL_RATIO = 4.45e-16
OVER_PI = 2.0 ** -100
OVER_PI_RATIO = 2.0 ** -51
ROOT_LOW = 2.0 ** -100
RENORMAL = 2.0 ** -103
ULP = 2.0 ** -52

CELL = '''@rnd = float<ieee_64, ne>;
{constants}
square = t * t * (1 + e1);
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
linear = c1h * t * (1 + e12);
base = (c0l + t * c1l) * (1 + e13);
tail1 = (c1h * t - linear + base) * (1 + e14);
triple = 3 * c3 * (1 + e15);
inner = (2 * c2 + t * triple) * (1 + e16);
bend = (c1h + t * inner) * (1 + e17);
q = (tail1 + sl * bend) * (1 + e18);
q2 = (q + c2 * (t * t - square)) * (1 + e19);
cube = square * t * (1 + e20);
q3 = (q2 + cube * rest) * (1 + e21);
high = (c0h + linear) * (1 + e23);
r2 = (((c0h - high) + linear) * (1 + e24) + q3) * (1 + e22);
low = (r2 + c2 * square) * (1 + e25);

Near = c3 + t * c4 + t * t * (c5 + t * c6);
Middle = c7 + t * c8 + t * t * (c9 + t * c10);
Far = c11 + t * c12;
Upper = Middle + t * t * t * t * Far;
R = Near + t * t * t * t * Upper;
S = c1h + 2 * c2 * t + 3 * c3 * t * t;
Pf = c0h + c0l + t * (c1h + c1l) + c2 * t * t + t * t * t * R + sl * S;
u = t + sl;
Pi = c0h + c0l + u * (c1h + c1l + u * (c2 + u * (c3 + u * (c4 + u * (c5 + u * (c6 + u * (c7
  + u * (c8 + u * (c9 + u * (c10 + u * (c11 + u * c12)))))))))));

{{ t in [{low_t}, {high_t}] /\\ sl in [-{sl}, {sl}] /\\ {errors}
  -> (high + low - Pi) / Pi in ? /\\ low / high in ? }}

c1h * t - linear -> -(c1h * t) * e12;
(c0h - high) + linear -> -(c0h + linear) * e23;
t * t - square -> -(t * t) * e1;
high + low - Pf -> -(c0h + linear) * e23 * e24 + (r2 + c2 * square) * e25
  + (((c0h - high) + linear) * (1 + e24) + q3) * e22 + (q2 + cube * rest) * e21
  + (q + c2 * (t * t - square)) * e19
  + (tail1 + sl * bend) * e18 + (c1h * t - linear + base) * e14 + (c0l + t * c1l) * e13
  + sl * ((c1h + t * inner) * e17 + t * ((2 * c2 + t * triple) * e16 + t * 3 * c3 * e15))
  + (square * t * e20 + t * t * t * e1) * rest + t * t * t * (rest - R);
rest - R -> (near + fourth * upper) * e11 + (near - Near) + fourth * (upper - Upper)
  + (fourth - t * t * t * t) * Upper;
near - Near -> (n0 + square * n1) * e5 + (c3 + t * c4) * e3 + square * (c5 + t * c6) * e4
  + t * t * e1 * (c5 + t * c6);
upper - Upper -> (middle + fourth * far) * e10 + (middle - Middle) + fourth * (c11 + t * c12) * e9
  + (fourth - t * t * t * t) * Far;
middle - Middle -> (m0 + square * m1) * e8 + (c7 + t * c8) * e6 + square * (c9 + t * c10) * e7
  + t * t * e1 * (c9 + t * c10);
fourth - t * t * t * t -> square * square * e2 + t * t * e1 * (square + t * t);
Pi - Pf -> sl * (c1l + sl * (c2 + c3 * (3 * t + sl)) + {expansion});
(high + low - Pi) / Pi -> ((high + low - Pf) - (Pi - Pf)) / Pi;
'''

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

CELLS = 91
ROOTED_CELLS = 49
HALF_PI = ('0x1.921fb54442d18p0', '0x1.1a62633145c07p-54')
PI = ('0x1.921fb54442d18p1', '0x1.1a62633145c07p-53')

NAMES = ['c0h', 'c0l', 'c1h', 'c1l'] + ['c%d' % j for j in range(2, 13)]
RESULT = r'in \[([^ ]+) \{([^,]+), [^}]+\}, ([^ ]+) \{([^,]+), [^}]+\}\]'


def cells():
    text = open(STAGES).read()
    body = re.search(r'const ASIN_CELLS: uint64\[\d+\] = \[(.*?)\];', text, re.S).group(1)
    words = re.findall(r'0x[0-9a-f]{16}', body)
    values = [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]
    return [values[i:i + 15] for i in range(16, len(values), 16)]


def expansion():
    terms = []
    for j in range(4, 13):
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
    errors = ' /\\ '.join('e%d in [-1b-52, 1b-52]' % i for i in range(1, 26))
    sl = '%db-111' % ((k + 1) * (2 ** 52 + 1))
    text = CELL.format(
        constants=constants,
        low_t='0' if k == 1 else '-1b-7',
        high_t='0' if k == CELLS else '1b-7',
        sl=sl,
        errors=errors,
        expansion=expansion(),
    )
    error, ratio = run(text)
    return error + CELL_FIT * (1 + error), ratio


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
        needs['acos'] = max(needs['acos'], need(one, one_ratio))
        needs['acospi'] = max(needs['acospi'], over_pi(one))
        line = 'cell %d pair %.4g low/high %.4g acos turn %.4g' % (k, error, ratio, one)
        if k <= ROOTED_CELLS:
            rooted = error + ROOT_LOW
            half, half_ratio = turn(h_low, h_high, ratio, rooted, (2, 2), HALF_PI)
            whole, whole_ratio = turn(h_low, h_high, ratio, rooted, (2, 2), PI)
            needs['asin'] = max(needs['asin'], need(half, half_ratio))
            needs['asinpi'] = max(needs['asinpi'], over_pi(half))
            needs['acos'] = max(needs['acos'], need(rooted, ratio), need(whole, whole_ratio))
            needs['acospi'] = max(needs['acospi'], over_pi(rooted), over_pi(whole))
            line += ' asin turn %.4g acos from pi %.4g' % (half, whole)
        print(line, flush=True)
    failed = 0
    for name, value in needs.items():
        bound = tested(name)
        ok = value <= bound
        failed += not ok
        print(name, 'needs %.4g' % value, 'tests %.4g' % bound, 'proved' if ok else 'NOT PROVED')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()

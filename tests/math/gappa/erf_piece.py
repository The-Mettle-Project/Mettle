# piece_pair in std/math/erf_stages, one gappa proof per piece of ERF_PIECES or ERFC_PIECES:
# python3 erf_piece.py erf|erfc bound
# each rounding is a relative error under 2^-52, which covers every mode, and the products'
# error terms from fused multiply adds are exact; the proof bounds the pair against the
# piece's polynomial, which tests/math/sollya/erf.sol bounds against erf
import os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, '../../../stdlib/std/math/erf_stages.mettle')

TEMPLATE = '''@rnd = float<ieee_64, ne>;
{constants}
square = t * t * (1 + e1);
q0 = (c4 + t * c5) * (1 + e2);
q1 = (c6 + t * c7) * (1 + e3);
near = (q0 + square * q1) * (1 + e4);
q2 = (c8 + t * c9) * (1 + e5);
far = (q2 + square * c10) * (1 + e6);
fourth = square * square * (1 + e7);
sum4 = (near + fourth * far) * (1 + e8);
rest = (c3 + t * sum4) * (1 + e9);
cubic = t * rest * (1 + e10);
cubic_low = t * rest - cubic;
second = (c2 + cubic) * (1 + e11);
second_low = (((c2 - second) + cubic) * (1 + e12) + cubic_low) * (1 + e13);
middle = t * second * (1 + e14);
middle_low = (t * second_low + (t * second - middle)) * (1 + e15);
first = (c1h + middle) * (1 + e16);
first_low = (((c1h - first) + middle) * (1 + e17) + (c1l + middle_low) * (1 + e18)) * (1 + e19);
linear = t * first * (1 + e20);
linear_low = (t * first_low + (t * first - linear)) * (1 + e21);
high = (c0h + linear) * (1 + e22);
low = (((c0h - high) + linear) * (1 + e23) + (c0l + linear_low) * (1 + e24)) * (1 + e25);

Near = c4 + t * c5 + t * t * (c6 + t * c7);
Far = c8 + t * c9 + t * t * c10;
Sum4 = Near + t * t * t * t * Far;
R = c3 + t * Sum4;
P = c0h + c0l + t * (c1h + c1l) + t * t * c2 + t * t * t * R;

{{ t in [-{width}, {width}] /\\ {errors}
  -> (high + low - P) / P in [-{bound}, {bound}]
  /\\ cubic / c2 in [-0.4, 0.4] /\\ middle / c1h in [-0.4, 0.4] /\\ linear / c0h in [-0.4, 0.4]
  /\\ low / high in [-{ratio}, {ratio}] }}

square - t * t -> t * t * e1;
q0 - (c4 + t * c5) -> (c4 + t * c5) * e2;
q1 - (c6 + t * c7) -> (c6 + t * c7) * e3;
near - Near -> (q0 + square * q1) * e4 + (q0 - (c4 + t * c5)) + square * (q1 - (c6 + t * c7))
  + (square - t * t) * (c6 + t * c7);
q2 - (c8 + t * c9) -> (c8 + t * c9) * e5;
far - Far -> (q2 + square * c10) * e6 + (q2 - (c8 + t * c9)) + (square - t * t) * c10;
fourth - t * t * t * t -> square * square * e7 + (square - t * t) * (square + t * t);
sum4 - Sum4 -> (near + fourth * far) * e8 + (near - Near) + fourth * (far - Far)
  + (fourth - t * t * t * t) * Far;
rest - R -> (c3 + t * sum4) * e9 + t * (sum4 - Sum4);
t * rest - cubic -> -(t * rest) * e10;
(c2 - second) + cubic -> -(c2 + cubic) * e11;
t * second - middle -> -(t * second) * e14;
(c1h - first) + middle -> -(c1h + middle) * e16;
t * first - linear -> -(t * first) * e20;
(c0h - high) + linear -> -(c0h + linear) * e22;
(high + low - P) / P -> ((-(c0h + linear) * e22) * ((1 + e23) * (1 + e25) - 1)
  + (c0l + linear_low) * ((1 + e24) * (1 + e25) - 1)
  + (t * first_low - t * first * e20) * e21
  + t * ((-(c1h + middle) * e16) * ((1 + e17) * (1 + e19) - 1)
    + (c1l + middle_low) * ((1 + e18) * (1 + e19) - 1))
  + t * ((t * second_low - t * second * e14) * e15)
  + t * t * ((-(c2 + cubic) * e11) * ((1 + e12) * (1 + e13) - 1) + cubic_low * e13)
  + t * t * t * (rest - R)) / P;

$ t in 8;
'''

NAMES = ['c0h', 'c0l', 'c1h', 'c1l'] + ['c%d' % j for j in range(2, 11)]


def pieces(table, count):
    text = open(SOURCE).read()
    pattern = r'const %s: uint64\[%d\] = \[(.*?)\];' % (table, count * 13)
    body = re.search(pattern, text, re.S).group(1)
    words = re.findall(r'0x[0-9a-f]{16}', body)
    values = [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]
    return [values[i:i + 13] for i in range(0, len(values), 13)]


def model(coefficients, width, bound, ratio='1b-51'):
    constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(NAMES, coefficients))
    errors = ' /\\ '.join('e%d in [-1b-52, 1b-52]' % i for i in range(1, 26))
    return TEMPLATE.format(
        constants=constants,
        width=width,
        errors=errors,
        bound=bound,
        ratio=ratio,
    )


def prove(coefficients, width, bound, ratio):
    with tempfile.NamedTemporaryFile('w', suffix='.g', delete=False) as f:
        f.write(model(coefficients, width, bound, ratio))
        path = f.name
    run = subprocess.run(['gappa', path], capture_output=True, text=True)
    os.unlink(path)
    out = run.stdout + run.stderr
    if run.returncode == 0:
        return 'proved'
    best = re.search(r'BND\(\(high \+ low - P\) / P\), best: \[([^,]+), ([^\]]+)\]', out)
    return 'best %s' % best.group(2) if best else 'error ' + out[-300:].replace('\n', ' ')


def main():
    kind, bound = sys.argv[1], sys.argv[2]
    # erfc_far.g takes the erfc pieces' low parts under 2^-51 of their high parts
    if kind == 'erf':
        rows = [(c, '1b-5') for c in pieces('ERF_PIECES', 94)]
        ratio = '4.9e-16'
    else:
        rows = [(c, '1b%d' % (i // 16 - 6)) for i, c in enumerate(pieces('ERFC_PIECES', 92))]
        ratio = '1b-51'
    failed = 0
    for i, (coefficients, width) in enumerate(rows):
        result = prove(coefficients, width, bound, ratio)
        failed += result != 'proved'
        print(kind, i, result, flush=True)
    print(kind, 'pieces', len(rows), 'not proved', failed, flush=True)


if __name__ == '__main__':
    main()

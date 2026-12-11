# asinh_cell in std/math/hyper_stages: python3 asinh_cell.py
# one gappa proof per cell of ASINH_CELLS bounds the pair from cell_polynomial against the cell's
# polynomial, with lgamma_cell.py's template; tests/math/sollya/asinh_cells.py bounds that against
# asinh. the largest bound, with the rounding of low - bound and low + bound, must stay under the
# bound asinh tests. each rounding is a relative error under 2^-52 in every mode
import os, re, struct, sys

from lgamma_cell import CELL, NAMES, errors, need, run

HERE = os.path.dirname(os.path.abspath(__file__))
STAGES = os.path.join(HERE, '../../../stdlib/std/math/hyper_stages.mettle')
HYPER = os.path.join(HERE, '../../../stdlib/std/math/hyper.mettle')

# asinh_cells.py: each cell within 2^-71.18 of asinh
FIT = 2.0 ** -71.18


def cells():
    text = open(STAGES).read()
    body = re.search(r'const ASINH_CELLS: uint64\[\d+\] = \[(.*?)\];', text, re.S).group(1)
    words = re.findall(r'0x[0-9A-F]{16}', body)
    values = [struct.unpack('>d', bytes.fromhex(w[2:]))[0] for w in words]
    return [values[i:i + 16] for i in range(0, len(values), 16)]


def tested():
    text = open(HYPER).read()
    found = re.search(r'asinh_cell\(.*?high \* ([0-9.]+e-[0-9]+)', text, re.S)
    return float(found.group(1))


def main():
    table = cells()
    assert len(table) == 144
    worst = 0.0
    worst_need = 0.0
    for k, cell in enumerate(table):
        constants = ''.join('%s = %s;\n' % (n, v.hex()) for n, v in zip(NAMES, cell))
        # v = a - center is exact with |v| <= 2^e / 32
        reach = 2.0 ** (k // 16 - 5) / 32
        text = CELL.format(constants=constants, low_v=(-reach).hex(), high_v=reach.hex(),
                           errors=errors(CELL))
        error, ratio = run(text)
        error = error + FIT * (1 + error)
        worst = max(worst, error)
        worst_need = max(worst_need, need(error, ratio))
        print('cell %d error %.4g low/high %.4g' % (k, error, ratio), flush=True)
    against = tested()
    ok = worst_need <= against
    print('asinh cells within %.4g, needs %.4g' % (worst, worst_need), 'tests %.4g' % against,
          'proved' if ok else 'NOT PROVED')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()

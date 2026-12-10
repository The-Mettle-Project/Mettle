# log_near_one in std/math/double_double for -2^-7 <= f <= -2^-54: the error splits into a part
# under 5.4e-16 f^3 and a part under 2^-102 f; the series with its double coefficients adds
# 2^-55.48 f^3 by tests/math/sollya/log.sol, so 2^-50 |f|^3 + 2^-100 |f| bounds the result.
# exact_product is taken as within 2^-104 of the product, two_sum's error term as within 2^-52 of
# the exact error, and the last two additions as x (1 + d) + e with |d| <= 2^-52 and
# |e| <= 2^-1074, which covers the directed modes; check.sh runs it in each rounding mode
@rnd = float<ieee_64, ne>;

c3 = 0x1.5555555555555p-2;
c5 = 0x1.999999999999ap-3;
c6 = -0x1.5555555555555p-3;
c7 = 0x1.2492492492492p-3;
c9 = 0x1.c71c71c71c71cp-4;
c10 = -0x1.999999999999ap-4;

f = rnd(f_);
square = rnd(f * f);
square_error = f * f - square + f * f * square_deviation;
difference = f - 0.5 * square;
high = rnd(difference);
high_error = (difference - high) * (1 + high_deviation);
fourth = rnd(square * square);
cube_terms rnd= f * square * (((c3 + f * -0.25) + square * (c5 + f * c6)) +
                              fourth * ((c7 + f * -0.125) + square * (c9 + f * c10)));
tails = -0.5 * square_error + cube_terms;
inner = tails * (1 + inner_relative) + inner_absolute;
lows = high_error + inner;
low = lows * (1 + low_relative) + low_absolute;
value = high + low;

Square = f * f;
Cube_terms = f * Square * (((c3 + f * -0.25) + Square * (c5 + f * c6)) +
                           (Square * Square) * ((c7 + f * -0.125) + Square * (c9 + f * c10)));
Cube = f * Square;
Ideal = f - 0.5 * Square + Cube_terms;

both = inner_relative + low_relative + inner_relative * low_relative;
Linear = (high + high_error - difference) + low_relative * high_error +
         both * (-0.5 * square_error) + inner_absolute * (1 + low_relative) + low_absolute -
         0.5 * Square * square_deviation;

{ f_ in [-1b-7, -1b-54] /\ square_deviation in [-1b-104, 1b-104] /\
  high_deviation in [-1b-52, 1b-52] /\ inner_relative in [-1b-52, 1b-52] /\
  low_relative in [-1b-52, 1b-52] /\ inner_absolute in [-1b-1074, 1b-1074] /\
  low_absolute in [-1b-1074, 1b-1074]
  -> (value - Ideal - Linear) / Cube in [-5.4e-16, 5.4e-16] /\ Linear / f in [-1b-102, 1b-102] }

(value - Ideal - Linear) / Cube -> both * ((1 + (cube_terms - Cube_terms) / Cube_terms) *
                                           (Cube_terms / Cube)) +
                                   ((cube_terms - Cube_terms) / Cube_terms) * (Cube_terms / Cube);
Linear / f -> -((high - difference) / difference) * high_deviation * (difference / f) +
              low_relative * (high_error / f) + both * (-0.5 * (square_error / f)) +
              (inner_absolute * (1 + low_relative) + low_absolute) / f -
              0.5 * square_deviation * f;
high_error / f -> -((high - difference) / difference) * (1 + high_deviation) * (difference / f);
difference / f -> 1 - 0.5 * (square / Square) * f;
square_error / f -> (square_deviation - (square - Square) / Square) * f;

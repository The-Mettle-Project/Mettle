# asin_quick for 2^-10 <= s <= 1/2: the error splits into a part under 5.25e-17 s^3 and a part
# under 2^-102 s from the rounding of the small terms; with q's 2^-58.08 s^3 from
# tests/math/sollya/asin.sol and asin_half's 2^-59.46 s^3, 5.75e-17 s^3 + 2^-74 s bounds the result
# the model follows asin_quick in std/math/double_double line by line; the slack terms take
# exact_product as within 2^-104 of the product and two_sum's error term as within 2^-52 of the
# exact error, which covers the directed modes; check.sh runs it in each rounding mode
@rnd = float<ieee_64, ne>;

q0 = 0x1.3333333333334p-4;
q1 = 0x1.6db6db6db6550p-5;
q2 = 0x1.f1c71c72b04e2p-6;
q3 = 0x1.6e8ba29975418p-6;
q4 = 0x1.1c4ed2e1ce78ep-6;
q5 = 0x1.c996af5df0ab5p-7;
q6 = 0x1.7ab94c9cf025ep-7;
q7 = 0x1.3da8b1d40a638p-7;
q8 = 0x1.23f4c1bfca14cp-7;
q9 = 0x1.2dd7740f532b0p-8;
q10 = 0x1.01bf61bc06fe3p-6;
q11 = -0x1.c4556ced5ca64p-7;
q12 = 0x1.ad3c65e60180ep-6;
c6 = 0x1.5555555555555p-3;
c6l = 0x1.5555555555555p-57;

s = rnd(s_);
square = rnd(s * s);
square_low = s * s - square + s * s * square_deviation;
fourth rnd= square * square;
eighth rnd= fourth * fourth;
head rnd= (q0 + square * q1) + fourth * (q2 + square * q3);
middle rnd= (q4 + square * q5) + fourth * (q6 + square * q7);
rest rnd= ((q8 + square * q9) + fourth * (q10 + square * q11)) + eighth * q12;
q rnd= (head + eighth * middle) + (eighth * eighth) * rest;
cube = rnd(s * square);
cube_low0 = s * square - cube + s * square * cube_deviation;
square_part = rnd(s * square_low);
cube_low = rnd(cube_low0 + square_part);
sixth = rnd(cube * c6);
sixth_low0 = cube * c6 - sixth + cube * c6 * sixth_deviation;
sixth_part = rnd(cube * c6l);
cube_part = rnd(cube_low * c6);
parts = rnd(sixth_part + cube_part);
sixth_low = rnd(sixth_low0 + parts);
product = rnd(cube * square);
tail = rnd(product * q);
sum = rnd(s + sixth);
sum_error = (s + sixth - sum) * (1 + sum_deviation);
inner = rnd(sixth_low + tail);
low = rnd(sum_error + inner);
result = rnd(sum + low);
value = result + (sum + low - result) * (1 + result_deviation);

Square = s * s;
Fourth = Square * Square;
Eighth = Fourth * Fourth;
Head = (q0 + Square * q1) + Fourth * (q2 + Square * q3);
Middle = (q4 + Square * q5) + Fourth * (q6 + Square * q7);
Rest = ((q8 + Square * q9) + Fourth * (q10 + Square * q11)) + Eighth * q12;
Q = (Head + Eighth * Middle) + (Eighth * Eighth) * Rest;
Cube = s * Square;
Tail = Cube * Square * Q;
Ideal = s + Cube / 6 + Tail;

r = (low - (sum_error + inner)) / (sum_error + inner);
Small = (value - (sum + low)) + (sum + sum_error - (s + sixth)) + r * sum_error;

{ s_ in [1b-10, 0.5] /\ square_deviation in [-1b-104, 1b-104] /\
  cube_deviation in [-1b-104, 1b-104] /\ sixth_deviation in [-1b-104, 1b-104] /\
  sum_deviation in [-1b-52, 1b-52] /\ result_deviation in [-1b-52, 1b-52]
  -> (value - Ideal - Small) / Cube in [-5.25e-17, 5.25e-17] /\ Small / s in [-1b-102, 1b-102] }

(value - Ideal - Small) / Cube -> r * (inner / Cube) + (inner - (sixth_low + tail)) / Cube +
                                  (sixth + sixth_low - Cube * (c6 + c6l)) / Cube +
                                  ((tail - Tail) / Tail) * (Square * Q) + (c6 + c6l - 1 / 6);
Small / s -> -((result - (sum + low)) / (sum + low)) * result_deviation * ((sum + low) / s) -
             ((sum - (s + sixth)) / (s + sixth)) * sum_deviation * (1 + sixth / s) +
             r * (sum_error / s);
(sum + low) / s -> (1 + (sum - (s + sixth)) / (s + sixth)) * (1 + sixth / s) + low / s;
low / s -> (1 + r) * (sum_error / s + inner / s);
sum_error / s -> -((sum - (s + sixth)) / (s + sixth)) * (1 + sum_deviation) * (1 + sixth / s);
sixth / s -> (sixth / Cube) * Square;
inner / s -> (inner / Cube) * Square;
sixth / Cube -> c6 * (1 + (sixth - cube * c6) / (cube * c6)) * (1 + (cube - Cube) / Cube);
inner / Cube -> (1 + (inner - (sixth_low + tail)) / (sixth_low + tail)) *
                (sixth_low / Cube + tail / Cube);
tail / Cube -> (1 + (tail - Tail) / Tail) * (Square * Q);
(inner - (sixth_low + tail)) / Cube -> ((inner - (sixth_low + tail)) / (sixth_low + tail)) *
                                       (sixth_low / Cube + tail / Cube);
(sixth + sixth_low - Cube * (c6 + c6l)) / Cube ->
  (sixth_low - (sixth_low0 + parts)) / Cube + (parts - (sixth_part + cube_part)) / Cube +
  (sixth_part - cube * c6l) / Cube + (cube_part - cube_low * c6) / Cube +
  (cube / Cube) * c6 * sixth_deviation + c6 * ((cube + cube_low - Cube) / Cube) +
  c6l * ((cube - Cube) / Cube);
(cube + cube_low - Cube) / Cube -> (cube_low - (cube_low0 + square_part)) / Cube +
                                   (square_part - s * square_low) / Cube +
                                   (square / Square) * cube_deviation + square_deviation;
sixth_low / Cube -> (sixth_low - (sixth_low0 + parts)) / Cube + (sixth_low0 + parts) / Cube;

# asin_quick for 2^-28 <= s <= 2^-10: the error is under 7e-24, or 2^-76.9, of s, and q's
# 2^-58.08 s^3 adds 2^-78 s, so the result's 2^-74 s bounds it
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

{ s_ in [1b-28, 1b-10] /\ square_deviation in [-1b-104, 1b-104] /\
  cube_deviation in [-1b-104, 1b-104] /\ sixth_deviation in [-1b-104, 1b-104] /\
  sum_deviation in [-1b-52, 1b-52] /\ result_deviation in [-1b-52, 1b-52]
  -> (value - Ideal) / s in [-7e-24, 7e-24] }

(value - Ideal) / s -> (value - (sum + low)) / s + (sum + sum_error - (s + sixth)) / s +
                       (low - (sum_error + inner)) / s + (inner - (sixth_low + tail)) / s +
                       (sixth + sixth_low - Cube * (c6 + c6l)) / s + (tail - Tail) / s +
                       Square * (c6 + c6l - 1 / 6);
(sixth + sixth_low - Cube * (c6 + c6l)) / s ->
  (sixth_low - (sixth_low0 + parts)) / s + (parts - (sixth_part + cube_part)) / s +
  (sixth_part - cube * c6l) / s + (cube_part - cube_low * c6) / s +
  (cube / s) * c6 * sixth_deviation + c6 * ((cube + cube_low - Cube) / s) +
  c6l * ((cube - Cube) / s);
(cube + cube_low - Cube) / s -> (cube_low - (cube_low0 + square_part)) / s +
                                (square_part - s * square_low) / s + square * cube_deviation +
                                Square * square_deviation;
(value - (sum + low)) / s -> -((result - (sum + low)) / s) * result_deviation;
(sum + sum_error - (s + sixth)) / s -> -((sum - (s + sixth)) / s) * sum_deviation;
(tail - Tail) / s -> ((tail - Tail) / Tail) * (Square * Square * Q);

# turned_pair in std/math/trig_stages for a table entry s = sin(j pi/128) >= sin(pi/128), with
# c = cos(j pi/128) and |y| <= 0.01228: high + low is within 2.76e-19 of
# s (1 + q(y) - y y_low) + c (y + y_low + p(y)), where p and q are the taylor sums the code
# evaluates. Their fit adds 2^-70.4, the dropped y_low terms 1.1e-20, and the reduction
# x - k pi/128 = y + y_low within 2^-111.7 |k| + 2^-103 |y| adds under 2.5e-32 |x|. A negative s
# negates every step, which swaps the directed modes, so s >= 0 in all four covers it. The sum's
# first subtraction is exact since |c y| <= 0.01228 < s / 2
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

s3 = -0x1.5555555555555p-3;
s5 = 0x1.1111111111111p-7;
s7 = -0x1.a01a01a01a01ap-13;
c4 = 0x1.5555555555555p-5;
c6 = -0x1.6c16c16c16c17p-10;
c8 = 0x1.a01a01a01a01ap-16;

y = rnd(y_);
y_low = rnd(y_low_);
s_high = near(s_);
s_low = near(s_ - s_high);
c_high = near(c_);
c_low = near(c_ - c_high);

square = rnd(y * y);
cube = rnd(y * square);
sa = rnd(square * s7 + s5);
sq = rnd(square * sa + s3);
sine_part = rnd(cube * sq);
ca = rnd(square * c8 + c6);
cb = rnd(square * ca + c4);
cq = rnd(square * cb + -0.5);
cosine_part = rnd(square * cq);
product = rnd(c_high * y);
product_error = rnd(c_high * y - product);
high = rnd(s_high + product);
sum_error = rnd(s_high + product - high);
t1 = rnd(c_low * y + s_low);
t2 = rnd(cosine_part - y * y_low);
t3 = rnd(s_high * t2 + t1);
t4 = rnd(sine_part + y_low);
tail = rnd(c_high * t4 + t3);
inner = rnd(product_error + tail);
low = rnd(sum_error + inner);
computed = high + low;

Square = y * y;
Sa = s5 + Square * s7;
Sq = s3 + Square * Sa;
Ca = c6 + Square * c8;
Cb = c4 + Square * Ca;
Cq = -0.5 + Square * Cb;
Sine_tail = y * Square * Sq;
Cosine_tail = Square * Cq;
Ideal = s_ * (1 + Cosine_tail - y * y_low) + c_ * (y + y_low + Sine_tail);
TailExact = c_high * (sine_part + y_low) + s_high * (cosine_part - y * y_low) + c_low * y + s_low;

{ y_ in [-0.01228, 0.01228] /\ y_low_ in [-1.74e-18, 1.74e-18] /\ s_ in [0.0245, 1]
  /\ c_ in [-1, 1]
  -> (computed - Ideal) / Ideal in [-2.76e-19, 2.76e-19] }

computed - Ideal -> (low - (sum_error + inner)) + (sum_error - (s_high + product - high))
    + (inner - (product_error + tail)) + (product_error - (c_high * y - product))
    + (tail - TailExact) - (s_ - s_high - s_low) - (s_ - s_high) * (Cosine_tail - y * y_low)
    + s_high * (cosine_part - Cosine_tail) - (c_ - c_high - c_low) * y
    - (c_ - c_high) * (y_low + Sine_tail) + c_high * (sine_part - Sine_tail);
tail - TailExact -> (tail - (c_high * t4 + t3)) + c_high * (t4 - (sine_part + y_low))
    + (t3 - (s_high * t2 + t1)) + s_high * (t2 - (cosine_part - y * y_low))
    + (t1 - (c_low * y + s_low));
sine_part - Sine_tail -> (sine_part - cube * sq) + (cube - y * square) * sq
    + y * (square - Square) * sq + y * Square * (sq - Sq);
sq - Sq -> (sq - (square * sa + s3)) + (square - Square) * sa + Square * (sa - Sa);
sa - Sa -> (sa - (square * s7 + s5)) + (square - Square) * s7;
cosine_part - Cosine_tail -> (cosine_part - square * cq) + (square - Square) * cq
    + Square * (cq - Cq);
cq - Cq -> (cq - (square * cb + -0.5)) + (square - Square) * cb + Square * (cb - Cb);
cb - Cb -> (cb - (square * ca + c4)) + (square - Square) * ca + Square * (ca - Ca);
ca - Ca -> (ca - (square * c8 + c6)) + (square - Square) * c8;
(computed - Ideal) / Ideal $ s_ in (0.026, 0.028, 0.03, 0.033, 0.036, 0.04, 0.045, 0.05, 0.06, 0.07,
    0.085, 0.1, 0.12, 0.15, 0.2, 0.25, 0.3, 0.4, 0.5, 0.6, 0.7, 0.8, 0.9);

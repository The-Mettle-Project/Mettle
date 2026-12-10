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
a_high = near(a_);
a_part_low = near(a_ - a_high);
b_high = near(b_);
b_part_low = near(b_ - b_high);

square = rnd(y * y);
sine_tail rnd= y * square * ((s3 + square * s5) + square * square * s7);
cosine_tail rnd= square * ((-0.5 + square * c4) + square * square * (c6 + square * c8));
product = rnd(b_high * y);
product_error = b_high * y - product + b_high * y * product_deviation;
sum = rnd(a_high + product);
sum_error = (a_high + product - sum) * (1 + sum_deviation);
low rnd= ((sum_error + product_error) + (a_part_low + b_part_low * y)) +
         ((b_high * y_low + b_high * sine_tail) + a_high * cosine_tail);
L = ((sum_error + product_error) + (a_part_low + b_part_low * y)) +
    ((b_high * y_low + b_high * sine_tail) + a_high * cosine_tail);
result = rnd(sum + low);
value = result + (sum + low - result) * (1 + result_deviation);

Square = y * y;
Sine_tail = y * Square * ((s3 + Square * s5) + Square * Square * s7);
Cosine_tail = Square * ((-0.5 + Square * c4) + Square * Square * (c6 + Square * c8));
Ideal = a_ * (1 + Cosine_tail - y_low * y) + b_ * (y + y_low + Sine_tail);

{ y_ in [-0.01228, 0.01228] /\ y_low_ in [-1b-59, 1b-59] /\ a_ in [0.0245, 1] /\
  b_ in [-1, 1] /\ product_deviation in [-1b-104, 1b-104] /\ sum_deviation in [-1b-52, 1b-52] /\
  result_deviation in [-1b-52, 1b-52]
  -> (value - Ideal) / Ideal in [-2.4e-19, 2.4e-19] }

(value - Ideal) / Ideal -> ((value - (sum + low)) + (low - L) + (sum + L - Ideal)) / Ideal;
value - (sum + low) -> (sum + low - result) * result_deviation;
sum + L - Ideal -> -(a_ - a_high - a_part_low) - (b_ - b_high - b_part_low) * y +
                   (b_high - b_) * (y_low + Sine_tail) + b_high * (sine_tail - Sine_tail) +
                   a_high * (cosine_tail - Cosine_tail) + (a_high - a_) * Cosine_tail +
                   a_ * y_low * y + (a_high + product - sum) * sum_deviation +
                   b_high * y * product_deviation;
(value - Ideal) / Ideal $ a_ in (0.03, 0.04, 0.05, 0.07, 0.1, 0.15, 0.2, 0.3, 0.5, 0.7);

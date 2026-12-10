# turned_sine in std/math/double_double for j = 0 in a sine quadrant, where a = 0 and b = 1 make
# sum y and sum_error 0: the pair is within 3.1e-20, or 2^-64.8, of y + y_low + sin y - y, and
# the taylor tail past y^7 adds 2^-69 of y; -y is the same with the directed modes swapped. The
# last addition is taken as x (1 + d) + e with |d| <= 2^-52 and |e| <= 2^-1074
@rnd = float<ieee_64, ne>;

s3 = -0x1.5555555555555p-3;
s5 = 0x1.1111111111111p-7;
s7 = -0x1.a01a01a01a01ap-13;

y = rnd(y_);
y_low = y * y_low_;
square = rnd(y * y);
sine_tail rnd= y * square * ((s3 + square * s5) + square * square * s7);
low = (y_low + sine_tail) * (1 + low_relative) + low_absolute;
result = rnd(y + low);
value = result + (y + low - result) * (1 + result_deviation);

Square = y * y;
Sine_tail = y * Square * ((s3 + Square * s5) + Square * Square * s7);
Ideal = y + y_low + Sine_tail;

{ y_ in [1b-30, 0.01228] /\ y_low_ in [-1b-52, 1b-52] /\ low_relative in [-1b-52, 1b-52] /\
  low_absolute in [-1b-1074, 1b-1074] /\ result_deviation in [-1b-52, 1b-52]
  -> (value - Ideal) / y in [-3.1e-20, 3.1e-20] }

(value - Ideal) / y -> (y + low - result) / y * result_deviation +
                       low_relative * (y_low / y + sine_tail / y) + low_absolute / y +
                       ((sine_tail - Sine_tail) / Sine_tail) * (Sine_tail / y);
y_low / y -> y_low_;
sine_tail / y -> (1 + (sine_tail - Sine_tail) / Sine_tail) * (Sine_tail / y);
(y + low - result) / y -> -((result - (y + low)) / (y + low)) * (1 + low / y);
Sine_tail / y -> Square * ((s3 + Square * s5) + Square * Square * s7);
low / y -> (y_low / y + sine_tail / y) * (1 + low_relative) + low_absolute / y;

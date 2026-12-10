# turned_pair in std/math/trig_stages for s = sin(j pi/128) = 0, where c = +-1 makes high = c y
# and low = c (p(y) + y_low) rounded twice: Error is high + low less y + y_low + p(y), over y.
# Each rounding is a relative error under 2^-52 in every mode, and y_low is under 2^-52 y apart
# from 2^-52 of the reduction's k term, which the round test's 2.5e-32 |x| covers
@rnd = float<ieee_64, ne>;

s3 = -0x1.5555555555555p-3;
s5 = 0x1.1111111111111p-7;
s7 = -0x1.a01a01a01a01ap-13;

Square = y * y;
square = Square * (1 + e1);
sa = (square * s7 + s5) * (1 + e3);
sq = (square * sa + s3) * (1 + e4);
Sa = s5 + Square * s7;
Sq = s3 + Square * Sa;
Error = Square * ((1 + e1) * (1 + e2) * (1 + e5) * (1 + e6) * sq - Sq) + y_low_ * e6 + a6 / y;

{ y in [1b-80, 0.01228] /\ y_low_ in [-1b-52, 1b-52] /\ e1 in [-1b-52, 1b-52]
  /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52] /\ e4 in [-1b-52, 1b-52]
  /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52] /\ a6 in [-1b-1074, 1b-1074]
  -> Error in [-2.81e-20, 2.81e-20] }

Error -> Square * (((1 + e1) * (1 + e2) * (1 + e5) * (1 + e6) - 1) * sq + (sq - Sq))
    + y_low_ * e6 + a6 / y;
sq - Sq -> (square * sa + s3) * e4 + Square * e1 * sa + Square * (sa - Sa);
sa - Sa -> (square * s7 + s5) * e3 + Square * e1 * s7;

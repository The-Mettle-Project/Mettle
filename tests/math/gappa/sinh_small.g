# sinh_small in std/math/hyper_stages: each rounding is a relative error e under 2^-52 in every
# mode, fused multiply add error terms are exact, and Ideal is a + a^3 / 6 + a^5 r(a^2) with r's
# coefficients as the code has them; r's fit adds 2^-73.9 of a. A negative a negates every step
@rnd = float<ieee_64, ne>;

th = 0x1.5555555555555p-3;
tl = 9.25185853854297e-18;
c0 = 0x1.1111111111111p-7;
c1 = 0x1.a01a01a01a389p-13;
c2 = 0x1.71de3a5283c5ep-19;
c3 = 0x1.ae6471aaad2bfp-26;
c4 = 0x1.60ece78105990p-33;

Z = a * a;
square = Z * (1 + e1);
cube = a * square * (1 + e2);
cube_low = (-a * Z * e1 - a * square * e2) * (1 + e3);
third = cube * th * (1 + e4);
t5 = (cube * tl - cube * th * e4) * (1 + e5);
third_rest = (cube_low * th + t5) * (1 + e6);
i3 = (square * c4 + c3) * (1 + e7);
i2 = (square * i3 + c2) * (1 + e8);
i1 = (square * i2 + c1) * (1 + e9);
inner = (square * i1 + c0) * (1 + e10);
R = c0 + Z * (c1 + Z * (c2 + Z * (c3 + Z * c4)));
quart = square * square * (1 + e11);
aq = a * quart * (1 + e12);
rest = aq * inner * (1 + e13);
high = (a + third) * (1 + e14);
sum_error = -(a + third) * e14 * (1 + e15);
inner_low = (third_rest + rest) * (1 + e16);
low = (sum_error + inner_low) * (1 + e17);
computed = high + low;
Ideal = a + a * Z * (th + tl) + a * Z * Z * R;

{ a in [1b-28, 0.25] /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  /\ e13 in [-1b-52, 1b-52] /\ e14 in [-1b-52, 1b-52] /\ e15 in [-1b-52, 1b-52]
  /\ e16 in [-1b-52, 1b-52] /\ e17 in [-1b-52, 1b-52]
  -> (computed - Ideal) / a in [-5.83e-20, 5.83e-20] /\ low / a in [-2.4e-16, 3.27e-5] }

(computed - Ideal) / a -> (third + third_rest - a * Z * (th + tl)) / a
    + (rest - a * Z * Z * R) / a + ((third_rest + rest) / a) * e16
    - (1 + third / a) * e14 * e15 + ((sum_error + inner_low) / a) * e17;
(third + third_rest - a * Z * (th + tl)) / a -> Z * (th * (-(e1 + e2 + e1 * e2)
    * (e3 + e6 + e3 * e6) - e4 * (1 + e1) * (1 + e2) * (e5 + e6 + e5 * e6))
    + tl * ((1 + e1) * (1 + e2) * (1 + e5) * (1 + e6) - 1));
(rest - a * Z * Z * R) / a -> Z * Z * (((1 + e1) * (1 + e1) * (1 + e11) * (1 + e12) * (1 + e13)
    - 1) * inner + (inner - R));
third / a -> Z * (1 + e1) * (1 + e2) * th * (1 + e4);
third_rest / a -> ((-Z * e1 - Z * (1 + e1) * e2) * (1 + e3) * th
    + Z * (1 + e1) * (1 + e2) * (tl - th * e4) * (1 + e5)) * (1 + e6);
rest / a -> Z * Z * (1 + e1) * (1 + e1) * (1 + e11) * (1 + e12) * inner * (1 + e13);
(third_rest + rest) / a -> third_rest / a + rest / a;
(sum_error + inner_low) / a -> -(1 + third / a) * e14 * (1 + e15) + ((third_rest
    + rest) / a) * (1 + e16);
low / a -> ((sum_error + inner_low) / a) * (1 + e17);
i3 - (c3 + Z * c4) -> (square * c4 + c3) * e7 + Z * e1 * c4;
i2 - (c2 + Z * (c3 + Z * c4)) -> (square * i3 + c2) * e8 + Z * ((i3 - (c3 + Z * c4)) + e1 * i3);
i1 - (c1 + Z * (c2 + Z * (c3 + Z * c4))) -> (square * i2 + c1) * e9 + Z * ((i2 - (c2 + Z * (c3
    + Z * c4))) + e1 * i2);
inner - R -> (square * i1 + c0) * e10 + Z * ((i1 - (c1 + Z * (c2 + Z * (c3 + Z * c4)))) + e1 * i1);

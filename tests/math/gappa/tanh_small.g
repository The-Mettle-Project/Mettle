# tanh_small in std/math/hyper_stages: each rounding is a relative error e under 2^-52 in every
# mode, fused multiply add error terms are exact, and Ideal is a - a^3 / 3 + a^5 u(a^2) with u's
# coefficients as the code has them; u's fit adds 2^-69.7 of a. A negative a negates every step
@rnd = float<ieee_64, ne>;

th = -0x1.5555555555555p-2;
tl = -1.850371707708594e-17;
c0 = 0x1.1111111111111p-3;
c1 = -0x1.ba1ba1ba1b115p-5;
c2 = 0x1.664f487f26c49p-6;
c3 = -0x1.226e2d63be671p-7;
c4 = 0x1.d6c41734504cdp-9;
c5 = -0x1.7688c0daa449ep-10;

Z = a * a;
square = Z * (1 + e1);
cube = a * square * (1 + e2);
cube_low = (-a * Z * e1 - a * square * e2) * (1 + e3);
third = cube * th * (1 + e4);
t5 = (cube * tl - cube * th * e4) * (1 + e5);
third_rest = (cube_low * th + t5) * (1 + e6);
i4 = (square * c5 + c4) * (1 + e7);
i3 = (square * i4 + c3) * (1 + e8);
i2 = (square * i3 + c2) * (1 + e9);
i1 = (square * i2 + c1) * (1 + e18);
inner = (square * i1 + c0) * (1 + e10);
R = c0 + Z * (c1 + Z * (c2 + Z * (c3 + Z * (c4 + Z * c5))));
quart = square * square * (1 + e11);
aq = a * quart * (1 + e12);
rest = aq * inner * (1 + e13);
high = (a + third) * (1 + e14);
sum_error = -(a + third) * e14 * (1 + e15);
inner_low = (third_rest + rest) * (1 + e16);
low = (sum_error + inner_low) * (1 + e17);
computed = high + low;
Ideal = a + a * Z * (th + tl) + a * Z * Z * R;

{ a in [1b-28, 0.125] /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  /\ e13 in [-1b-52, 1b-52] /\ e14 in [-1b-52, 1b-52] /\ e15 in [-1b-52, 1b-52]
  /\ e16 in [-1b-52, 1b-52] /\ e17 in [-1b-52, 1b-52] /\ e18 in [-1b-52, 1b-52]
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
i4 - (c4 + Z * c5) -> (square * c5 + c4) * e7 + Z * e1 * c5;
i3 - (c3 + Z * (c4 + Z * c5)) -> (square * i4 + c3) * e8 + Z * ((i4 - (c4 + Z * c5)) + e1 * i4);
i2 - (c2 + Z * (c3 + Z * (c4 + Z * c5))) -> (square * i3 + c2) * e9 + Z * ((i3 - (c3 + Z * (c4
    + Z * c5))) + e1 * i3);
i1 - (c1 + Z * (c2 + Z * (c3 + Z * (c4 + Z * c5)))) -> (square * i2 + c1) * e18
    + Z * ((i2 - (c2 + Z * (c3 + Z * (c4 + Z * c5)))) + e1 * i2);
inner - R -> (square * i1 + c0) * e10 + Z * ((i1 - (c1 + Z * (c2 + Z * (c3 + Z * (c4
    + Z * c5))))) + e1 * i1);

# erf_small in std/math/erf_stages for 2^-969 <= x <= 1/16: the pair is within 1.1e-21 of
# x (c1 + z (c3 + z p(z))), z = x^2, which tests/math/sollya/erf.sol puts within 2^-69.2 of erf.
# each rounding is a relative error under 2^-52 plus, for products that can underflow, an
# absolute one under 2^-1074, so every mode and the subnormal range are covered; negative x
# mirrors positive x
@rnd = float<ieee_64, ne>;

c1h = 0x1.20dd750429b6dp+0;
c1l = 0x1.1aeb9d3ed16e8p-56;
c3 = -0x1.812746b0379e7p-2;
c5 = 0x1.ce2f21a0430e8p-4;
c7 = -0x1.b82ce3143737dp-6;
c9 = 0x1.565bc8025a3a0p-8;
c11 = -0x1.bfb12b90a0ecfp-11;

z = x * x * (1 + e1) + d1;
z_low = (x * x - z) * (1 + e2) + d2;
inner = (c11 * z + c9) * (1 + e3) + d3;
mid = (z * inner + c7) * (1 + e4) + d4;
rest = (z * mid + c5) * (1 + e5) + d5;
product = z * rest * (1 + e6) + d6;
third = (c3 + product) * (1 + e7);
third_low = ((c3 - third) + product) * (1 + e8);
scaled = z * third * (1 + e9) + d9;
w1 = (z * third - scaled) * (1 + e10) + d10;
w2 = (z_low * third + w1) * (1 + e11) + d11;
scaled_low = (z * third_low + w2) * (1 + e12) + d12;
first = (c1h + scaled) * (1 + e13);
first_low = (((c1h - first) + scaled) * (1 + e14) + (c1l + scaled_low) * (1 + e15)) * (1 + e16);
high = x * first * (1 + e17) + d17;
w3 = (x * first - high) * (1 + e18) + d18;
low = (x * first_low + w3) * (1 + e19) + d19;

Z = x * x;
Inner = c11 * Z + c9;
Mid = Z * Inner + c7;
Rest = Z * Mid + c5;
Ideal = x * (c1h + c1l + Z * (c3 + Z * Rest));

Da = high + low - x * (first + first_low);
Db = first + first_low - (c1h + c1l + scaled + scaled_low);
Dc = scaled + scaled_low - Z * (third + third_low);
Dd = third + third_low - (c3 + product);
De = product - Z * Rest;

{ x in [1b-969, 1b-4]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  /\ e13 in [-1b-52, 1b-52] /\ e14 in [-1b-52, 1b-52] /\ e15 in [-1b-52, 1b-52]
  /\ e16 in [-1b-52, 1b-52] /\ e17 in [-1b-52, 1b-52] /\ e18 in [-1b-52, 1b-52]
  /\ e19 in [-1b-52, 1b-52]
  /\ d1 in [-1b-1074, 1b-1074] /\ d2 in [-1b-1074, 1b-1074] /\ d3 in [-1b-1074, 1b-1074]
  /\ d4 in [-1b-1074, 1b-1074] /\ d5 in [-1b-1074, 1b-1074] /\ d6 in [-1b-1074, 1b-1074]
  /\ d9 in [-1b-1074, 1b-1074] /\ d10 in [-1b-1074, 1b-1074] /\ d11 in [-1b-1074, 1b-1074]
  /\ d12 in [-1b-1074, 1b-1074] /\ d17 in [-1b-1074, 1b-1074] /\ d18 in [-1b-1074, 1b-1074]
  /\ d19 in [-1b-1074, 1b-1074]
  -> (high + low - Ideal) / Ideal in [-1.1e-21, 1.1e-21]
  /\ product / c3 in [-0.4, 0.4] /\ scaled / c1h in [-0.4, 0.4] }

z - Z -> Z * e1 + d1;
x * x - z -> -(Z * e1 + d1);
inner - Inner -> (c11 * z + c9) * e3 + d3 + c11 * (z - Z);
mid - Mid -> (z * inner + c7) * e4 + d4 + (z - Z) * inner + Z * (inner - Inner);
rest - Rest -> (z * mid + c5) * e5 + d5 + (z - Z) * mid + Z * (mid - Mid);
z * third - scaled -> -(z * third * e9 + d9);
(c3 - third) + product -> -(c3 + product) * e7;
(c1h - first) + scaled -> -(c1h + scaled) * e13;
x * first - high -> -(x * first * e17 + d17);
Da / x -> -(first * e17 + d17 / x) * e18 + d18 / x
  + (first_low - (first * e17 + d17 / x) * (1 + e18) + d18 / x) * e19 + d19 / x;
Db -> -(c1h + scaled) * e13 * ((1 + e14) * (1 + e16) - 1)
  + (c1l + scaled_low) * ((1 + e15) * (1 + e16) - 1);
Dc -> (-(Z * e1 + d1) * e2 + d2) * third + (Z * e1 + d1) * third_low
  + (z * third - scaled) * e10 + d10 + (z_low * third + w1) * e11 + d11
  + (z * third_low + w2) * e12 + d12;
Dd -> -(c3 + product) * e7 * e8;
De -> z * rest * e6 + d6 + (z - Z) * rest + Z * (rest - Rest);
(high + low - Ideal) / Ideal -> (Da / x + Db + Dc + Z * Dd + Z * De) / (Ideal / x);

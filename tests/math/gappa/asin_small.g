# asin_small in std/math/arc_stages and the s_low added after it in asin_cells, for
# 2^-60 <= a <= 1/128 and s_low = a d with |d| <= 2^-52 (1 + 2^-52): the pair is within
# 1.59e-20 of u + u^3 q(u^2) at u = a + s_low, which tests/math/sollya/asin.sol puts within
# 2^-92.4 of asin(u), and its low part under 4.45e-16 of its high part; each rounding is a relative
# error under 2^-52, which covers every mode
@rnd = float<ieee_64, ne>;

p0h = 0x1.5555555555555p-3;
p0l = 0x1.5555669c72387p-57;
p1 = 0x1.3333333333333p-4;
p2 = 0x1.6db6db6dbdbdep-5;
p3 = 0x1.f1c717617a93bp-6;
p4 = 0x1.6f2998b556bfap-6;

A = a * a;
square = A * (1 + e1);
w = (p3 + square * p4) * (1 + e2);
v = (p2 + square * w) * (1 + e3);
poly = (p1 + square * v) * (1 + e4);
cube = a * square * (1 + e5);
f = (p0h + square * poly) * (1 + e6);
rest = cube * f * (1 + e7);
high = (a + rest) * (1 + e8);
cl = cube * p0l * (1 + e9);
low = (((a - high) + rest) * (1 + e10) + cl) * (1 + e11);
out = (low + a * d) * (1 + e12);

P3 = p3 + A * p4;
P2 = p2 + A * P3;
P1 = p1 + A * P2;
F1 = p0h + A * P1;
U = A * (1 + d) * (1 + d);
Q = p0h + p0l + U * (p1 + U * (p2 + U * (p3 + U * p4)));
D = p1 + p2 * (U + A) + p3 * (U * U + U * A + A * A)
  + p4 * (U * U * U + U * U * A + U * A * A + A * A * A);
u = a * (1 + d);
Si = u + u * u * u * Q;
Pf = a + a * d + a * a * a * (p0h + p0l + A * P1);

{ a in [1b-60, 1b-7] /\ d in [-4503599627370497b-104, 4503599627370497b-104]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  -> (high + out - Si) / Si in [-1.59e-20, 1.59e-20] /\ out / high in [-4.45e-16, 4.45e-16] }

(a - high) + rest -> -(a + rest) * e8;
rest / a -> square * (1 + e5) * f * (1 + e7);
cl / a -> square * (1 + e5) * p0l * (1 + e9);
low / a -> (-(1 + rest / a) * e8 * (1 + e10) + cl / a) * (1 + e11);
w - P3 -> (p3 + square * p4) * e2 + A * e1 * p4;
v - P2 -> (p2 + square * w) * e3 + square * (w - P3) + A * e1 * P3;
poly - P1 -> (p1 + square * v) * e4 + square * (v - P2) + A * e1 * P2;
f - F1 -> (p0h + square * poly) * e6 + square * (poly - P1) + A * e1 * P1;
(high + out - Pf) / a -> -(1 + rest / a) * e8 * ((1 + e10) * (1 + e11) - 1) + cl / a * e11
  + (low / a + d) * e12 + (square * e5 + A * e1) * (f + p0l)
  + square * (1 + e5) * (f * e7 + p0l * e9) + A * (f - F1);
(Si - Pf) / a -> A * d * ((3 + 3 * d + d * d) * Q + A * (2 + d) * D);
Si / a -> (1 + d) + A * (1 + d) * (1 + d) * (1 + d) * Q;
(high + out - Si) / Si -> ((high + out - Pf) / a - (Si - Pf) / a) / (Si / a);
out / high -> (low / a + d) * (1 + e12) / ((1 + rest / a) * (1 + e8));

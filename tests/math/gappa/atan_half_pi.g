# atan_from_half_pi in std/math/arc_stages for a table entry h + hl = pi/2 - atan(c), c = k / 128,
# 0 <= k <= 128: with T and t + t_low as in atan_turned.g, the pair taking t and the rest off h is
# within 2.85e-22 (h - T) of h + hl - (T + T^3 P(T^2)), its low part within 2.14e-7 (h - T)
@rnd = float<ieee_64, ne>;

c3 = -0x1.5555555555555p-2;
c5 = 0x1.9999999984ce1p-3;
c7 = -0x1.24923efd5b3b4p-3;
c9 = 0x1.c44225d154f5fp-4;

t = T * (1 + eq - lr);
l = T * lr;
square = t * t * (1 + e1);
p1 = (square * c9 + c7) * (1 + e2);
p2 = (square * p1 + c5) * (1 + e3);
p = (square * p2 + c3) * (1 + e4);
cube = t * square * (1 + e5);
inner = (l - square * l) * (1 + e6);
rest = (cube * p + inner) * (1 + e7);
sum = (h - t) * (1 + e8);
se = -(h - t) * e8 * (1 + e9);
hl = h * eh;
hr = (hl - rest) * (1 + e10);
low = (se + hr) * (1 + e11);
computed = sum + low;
Z = T * T;
G = (1 + eq - lr) * (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e5) - 1;
S = (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e6);
P = c3 + Z * (c5 + Z * (c7 + Z * c9));
Ideal = h + hl - (T + T * Z * P);

{ T in [-0.00792, 0.00792] /\ h in [0.785, 1.571] /\ eh in [-1b-53, 1b-53]
  /\ eq in [-7e-31, 7e-31] /\ lr in [-6.7e-16, 6.7e-16]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52]
  -> (computed - Ideal) / (h - T) in [-2.85e-22, 2.85e-22]
  /\ low / (h - T) in [-2.14e-7, 2.14e-7] }

(computed - Ideal) / (h - T) -> (-(T * eq + T * Z * (p - P) + T * Z * (G * p - S * lr) + l * e6
    + (cube * p + inner) * e7) + (h - t) * e8 * (1 - (1 + e9) * (1 + e11))
    + hl * ((1 + e10) * (1 + e11) - 1) - rest * ((1 + e10) * (1 + e11) - 1)) / (h - T);
low / (h - T) -> (-(h - t) * e8 * (1 + e9) + (hl - rest) * (1 + e10)) * (1 + e11) / (h - T);
G * p - S * lr -> (G - 3 * (eq - lr)) * p + 3 * eq * p
    - lr * (3 * (p - c3) + (3 * c3 + 1) + (S - 1));
G - 3 * (eq - lr) -> 3 * (eq - lr) * (eq - lr) + (eq - lr) * (eq - lr) * (eq - lr)
    + (1 + eq - lr) * (1 + eq - lr) * (1 + eq - lr) * (e1 + e5 + e1 * e5);
p - c3 -> square * p2 * (1 + e4) + c3 * e4;
p - P -> (square * p2 + c3) * e4 + (square - Z) * p2 + Z * (p2 - (c5 + Z * (c7 + Z * c9)));
p2 - (c5 + Z * (c7 + Z * c9)) -> (square * p1 + c5) * e3 + (square - Z) * p1
    + Z * (p1 - (c7 + Z * c9));
p1 - (c7 + Z * c9) -> (square * c9 + c7) * e2 + (square - Z) * c9;
square - Z -> Z * ((1 + eq - lr) * (1 + eq - lr) * (1 + e1) - 1);

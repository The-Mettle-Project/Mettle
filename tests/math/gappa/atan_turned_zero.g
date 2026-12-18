# atan_turned in std/math/arc_stages for k = 0: the table entry is 0, so high = t and low = rest
# exactly, and the pair with dr T added is within 2.33e-20 T of T + T^3 P(T^2) + dr T, its low
# part within 2.1e-5 T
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
low2 = (rest + T * dr) * (1 + e12);
computed = t + low2;
Z = T * T;
G = (1 + eq - lr) * (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e5) - 1;
S = (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e6);
P = c3 + Z * (c5 + Z * (c7 + Z * c9));
Ideal = T + T * Z * P + T * dr * (1 + ed);

{ T in [1b-60, 0.00792] /\ eq in [-7e-31, 7e-31] /\ lr in [-6.7e-16, 6.7e-16]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  /\ dr in [-2.9e-16, 2.9e-16] /\ ed in [-1b-48, 1b-48]
  -> (computed - Ideal) / T in [-2.33e-20, 2.33e-20] /\ low2 / T in [-2.1e-5, 2.1e-5] }

(computed - Ideal) / T -> eq + Z * (p - P) + Z * (G * p - S * lr) + lr * e6
    + (cube * p + inner) / T * e7 + rest / T * e12 + dr * (e12 - ed);
low2 / T -> (rest / T + dr) * (1 + e12);
rest / T -> (cube * p + inner) / T * (1 + e7);
(cube * p + inner) / T -> Z * (1 + eq - lr) * (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e5)
    * p + lr * (1 - square) * (1 + e6);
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

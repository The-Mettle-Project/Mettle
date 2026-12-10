# turned_from in std/math/arc_stages after atan_turned as in atan_turned.g, with h = 0 for k = 0:
# ph + pl, pi/2 or pi, less sign (angle + angle_low) with |sign| = 1, which acos applies first,
# is within 3.32e-22 of ph + pl - sign (h + hl + T + T^3 P(T^2) + dr (h + T)), at least
# pi/4 - 0.00792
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
sum = (h + t) * (1 + e8);
se = -(h + t) * e8 * (1 + e9);
hl = h * eh;
hr = (hl + rest) * (1 + e10);
low = (se + hr) * (1 + e11);
computed = sum + low;
Z = T * T;
G = (1 + eq - lr) * (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e5) - 1;
S = (1 + eq - lr) * (1 + eq - lr) * (1 + e1) * (1 + e6);
P = c3 + Z * (c5 + Z * (c7 + Z * c9));
Ideal = h + hl + T + T * Z * P;

angle_low = (low + (h + T) * dr) * (1 + e12);
signed = sg * sum;
turned = (ph - signed) * (1 + e13);
de = -(ph - signed) * e13 * (1 + e14);
pr = (de + pl) * (1 + e15);
low3 = (pr - sg * angle_low) * (1 + e16);
computed2 = turned + low3;
Ideal2 = ph + pl - sg * (Ideal + (h + T) * dr * (1 + ed));

{ T in [-0.00792, 0.00792] /\ h in [0, 0.7776] /\ sg in [-1, 1]
  /\ ph in [0x1.921fb54442d18p0, 0x1.921fb54442d18p1]
  /\ pl in [0x1.1a62633145c07p-54, 0x1.1a62633145c07p-53] /\ eh in [-1b-53, 1b-53]
  /\ eq in [-7e-31, 7e-31] /\ lr in [-6.7e-16, 6.7e-16]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52]
  /\ e10 in [-1b-52, 1b-52] /\ e11 in [-1b-52, 1b-52] /\ e12 in [-1b-52, 1b-52]
  /\ e13 in [-1b-52, 1b-52] /\ e14 in [-1b-52, 1b-52] /\ e15 in [-1b-52, 1b-52]
  /\ e16 in [-1b-52, 1b-52] /\ dr in [-2.9e-16, 2.9e-16] /\ ed in [-1b-48, 1b-48]
  -> computed2 - Ideal2 in [-3.32e-22, 3.32e-22] }

computed2 - Ideal2 -> -sg * (computed - Ideal)
    + (ph - signed) * e13 * (1 - (1 + e14) * (1 + e15) * (1 + e16))
    + pl * ((1 + e15) * (1 + e16) - 1) - sg * angle_low * e16 - sg * (low + (h + T) * dr) * e12
    + sg * (h + T) * dr * ed;
computed - Ideal -> T * eq + T * Z * (p - P) + T * Z * (G * p - S * lr) + l * e6
    + (cube * p + inner) * e7 + (h + t) * e8 * (1 - (1 + e9) * (1 + e11))
    + hl * ((1 + e10) * (1 + e11) - 1) + rest * ((1 + e10) * (1 + e11) - 1);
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

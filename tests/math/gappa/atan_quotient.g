# the division in atan_quick in std/math/arc_stages: for an exact numerator and D = den + den_low
# with den = D (1 + e0) rounded, t + t_low is within 2^-100.2 of T = numerator / D and t_low
# within 2^-50.4 of it. Each rounding is a relative error under 2^-52 in every mode, and every
# ratio below is the value over T or over the numerator, so neither enters the proof
@rnd = float<ieee_64, ne>;

A = (1 + e1) * (1 + e2);
B = 1 + e0;
t_rel = A / B;
W0 = (1 - A) * (1 + e3) + t_rel * e0;
F = (1 + e4) * (1 + e1) * (1 + e5);
low_rel = W0 * F / B;

{ e0 in [-1b-52, 1b-52] /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52]
  /\ e3 in [-1b-52, 1b-52] /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52]
  -> t_rel + low_rel - 1 in [-7e-31, 7e-31] /\ low_rel in [-6.7e-16, 6.7e-16] }

t_rel + low_rel - 1 -> (-(e1 + e2 + e1 * e2) * e3 + e0 * (A - B) / B + W0 * (F - 1)) / B;
A - B -> e1 + e2 + e1 * e2 - e0;
W0 -> -(e1 + e2 + e1 * e2) * (1 + e3) + t_rel * e0;
F - 1 -> e1 + e4 + e5 + e1 * e4 + e1 * e5 + e4 * e5 + e1 * e4 * e5;

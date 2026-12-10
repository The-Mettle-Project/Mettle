# tanh_ratio in std/math/hyper_stages: g = e^2a's high part, with low part g c and
# |c| <= 2.97e-5 from exp_pair, and each rounding a relative error e under 2^-52 in every mode;
# T / B is the normalized quotient's value. exp_pair's 4.79e-20 moves (E - 1) / (E + 1) by at
# most 2.36e-20 and the quotient adds 2^-98, so the pair is within 3.7e-20 of tanh a
@rnd = float<ieee_64, ne>;

above = (g - 1) * (1 + e1);
above_low = (-(g - 1) * e1 * (1 + e2) + g * c) * (1 + e3);
top = (above + above_low) * (1 + e4);
top_low = -(above + above_low) * e4 * (1 + e5);
below = (g + 1) * (1 + e6);
below_low = (-(g + 1) * e6 * (1 + e7) + g * c) * (1 + e8);
bottom = (below + below_low) * (1 + e9);
bottom_low = -(below + below_low) * e9 * (1 + e10);
T = top + top_low;
B = bottom + bottom_low;
G = g + g * c;
Ideal = (G - 1) / (G + 1);
beta = (B - (G + 1)) / (G + 1);
w = 1 / (g + 1);

{ g in [1.284, 1.4e19] /\ c in [-2.97e-5, 2.97e-5] /\ e1 in [-1b-52, 1b-52]
  /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52] /\ e4 in [-1b-52, 1b-52]
  /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52] /\ e7 in [-1b-52, 1b-52]
  /\ e8 in [-1b-52, 1b-52] /\ e9 in [-1b-52, 1b-52] /\ e10 in [-1b-52, 1b-52]
  -> T / B - Ideal in [-1.32e-20, 1.32e-20] }

T / B - Ideal -> ((T - (G - 1)) / (G + 1) - Ideal * beta) / (1 + beta);
(T - (G - 1)) / (G + 1) -> ((1 - 2 * w) * (-e1 * (e2 + e3 + e2 * e3))
    + (1 - w) * c * e3 - ((above + above_low) / (g + 1)) * e4 * e5) / (1 + c * (1 - w));
(above + above_low) / (g + 1) -> (1 - 2 * w) * (1 + e1)
    + (-(1 - 2 * w) * e1 * (1 + e2) + (1 - w) * c) * (1 + e3);
beta -> (-e6 * (e7 + e8 + e7 * e8) + (1 - w) * c * e8
    - ((below + below_low) / (g + 1)) * e9 * e10) / (1 + c * (1 - w));
(below + below_low) / (g + 1) -> (1 + e6) + (-e6 * (1 + e7) + (1 - w) * c) * (1 + e8);
Ideal -> 1 - 2 * w / (1 + c * (1 - w));

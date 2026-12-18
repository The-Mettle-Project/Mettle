# tangent_pair past the first eighth turn: 1 / (h + l) as inverse + inverse_low, h - whole exact
# by sterbenz since |l| is under 2^-11 |h|
@rnd = float<ieee_64, ne>;
W = h + l;
whole = W * (1 + e1);
inverse = 1 / whole * (1 + e2);
whole_low = (h - whole + l) * (1 + e3);
residual = (1 - inverse * whole) * (1 + e4);
corrected = (residual - inverse * whole_low) * (1 + e5);
inverse_low = inverse * corrected * (1 + e6);

{ h in [1, 2] /\ l in [-1b-11, 1b-11] /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52]
  /\ e3 in [-1b-52, 1b-52] /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52]
  /\ e6 in [-1b-52, 1b-52]
  -> (inverse + inverse_low) * W - 1 in [-1b-100, 1b-100]
  /\ inverse_low / inverse in [-1b-50, 1b-50] }

(inverse + inverse_low) * W - 1 -> (e1 * (e2 - e1) + e1 * e3 - e2 * e4 + e1 * e2 * (e3 - e4)
  + (e2 + e5 + e6 + e2 * e5 + e2 * e6 + e5 * e6 + e2 * e5 * e6)
  * ((e1 - e2) + e1 * e3 - e2 * e4 + e1 * e2 * e3 - e1 * e2 * e4)) / ((1 + e1) * (1 + e1));
inverse_low / inverse -> (1 + e5) * (1 + e6)
  * ((1 + e2) * e1 * (1 + e3) - e2 * (1 + e4) * (1 + e1)) / (1 + e1);

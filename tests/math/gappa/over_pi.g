# over_pi in std/math/arc, double_double.multiply by bh + bl within 2^-108 of 1/pi, for a pair
# h + l with |l| <= 2^-52 (1 + 2^-50) h: within the bound of (h + l) / pi, and its low part
# under 2^-52 of its high part; each rounding is a relative error under 2^-52
@rnd = float<ieee_64, ne>;

bh = 0x1.45f306dc9c883p-2;
bl = -0x1.6b01ec5417056p-56;

l = h * r;
p = h * bh * (1 + e1);
cross = (h * bl * (1 + e2) + l * bh * (1 + e3)) * (1 + e4);
error = (h * bh - p + cross) * (1 + e5);
sum = (p + error) * (1 + e6);
low = (error - (sum - p)) * (1 + e7);
Ideal = (h + l) * (bh + bl + db);

{ h in [1b-60, 4] /\ r in [-1125899906842625b-102, 1125899906842625b-102]
  /\ db in [-1b-108, 1b-108]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e3 in [-1b-52, 1b-52]
  /\ e4 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52] /\ e6 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52]
  -> (sum + low - Ideal) / Ideal in [-1b-100, 1b-100] /\ low / sum in [-1b-51, 1b-51] }

h * bh - p -> -h * bh * e1;
error - (sum - p) -> -(p + error) * e6;
(p + error) / h -> bh * (1 + e1)
  + (-bh * e1 + (bl * (1 + e2) + r * bh * (1 + e3)) * (1 + e4)) * (1 + e5);
(sum + low - Ideal) / h -> -r * bl - (1 + r) * db + bl * e2 + r * bh * e3
  + (bl * (1 + e2) + r * bh * (1 + e3)) * e4
  + (-bh * e1 + (bl * (1 + e2) + r * bh * (1 + e3)) * (1 + e4)) * e5 - (p + error) / h * e6 * e7;
(sum + low - Ideal) / Ideal -> ((sum + low - Ideal) / h) / ((1 + r) * (bh + bl + db));
low / sum -> -((p + error) / h) * e6 * (1 + e7) / ((p + error) / h * (1 + e6));

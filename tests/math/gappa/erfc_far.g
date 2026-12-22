@rnd = float<ieee_64, ne>;

fall_low = fall * lf;
scaled_low = scaled * ls;
high = fall * scaled * (1 + e1);
w0 = fall * scaled - high;
w1 = (fall * scaled_low + w0) * (1 + e2);
low = (fall_low * scaled + w1) * (1 + e3);
P = (fall + fall_low) * (scaled + scaled_low);

{ fall in [0.99, 2] /\ scaled in [0.02, 0.62] /\ lf in [-1.6e-5, 1.6e-5]
  /\ ls in [-1b-51, 1b-51] /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52]
  /\ e3 in [-1b-52, 1b-52]
  -> (high + low - P) / P in [-1.1e-20, 1.1e-20] }

(high + low - P) / P -> (-lf * ls + (ls - e1) * e2 + (lf + (ls - e1) * (1 + e2)) * e3)
  / ((1 + lf) * (1 + ls));

@rnd = float<ieee_64, ne>;

plus = rnd(p_);
minus = rnd(m_);
sum = rnd(plus + minus);
sum_error = rnd(plus + minus - sum);
lows = rnd(plus * cp + minus * cm);
low = rnd(sum_error + lows);
Error = (sum + low - (plus * (1 + cp) + minus * (1 + cm))) / (plus + minus);
fall = rnd(f_);
difference = rnd(plus - fall);
difference_error = rnd(plus - fall - difference);
lows_apart = rnd(plus * cp - fall * cm);
low_apart = rnd(difference_error + lows_apart);
Apart = (difference + low_apart - (plus * (1 + cp) - fall * (1 + cm))) / (plus + fall);

{ p_ in [0.99, 2.02] /\ m_ in [0, 2.02] /\ f_ in [0, 2.02] /\ cp in [-2.97e-5, 2.97e-5]
  /\ cm in [-2.97e-5, 2.97e-5]
  -> Error in [-2.74e-20, 2.74e-20] /\ Apart in [-2.74e-20, 2.74e-20] }

Error -> ((low - (sum_error + lows)) + (sum_error - (plus + minus - sum))
    + (lows - (plus * cp + minus * cm))) / (plus + minus);
Apart -> ((low_apart - (difference_error + lows_apart))
    + (difference_error - (plus - fall - difference))
    + (lows_apart - (plus * cp - fall * cm))) / (plus + fall);
Error $ m_ in (0.1, 0.25, 0.5, 0.75, 1, 1.5);
Apart $ f_ in (0.1, 0.25, 0.5, 0.75, 1, 1.5);

# exp_quick in std/math/double_double: sum + low against t (1 + head + tail + p(r)), p as the code
# evaluates it on r = head + tail rounded; check.sh runs it in each rounding mode
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;
@short = float<26, -1074, zr>;

c3 = near(0.16666666666666666);
c4 = near(0.041666666666666664);
c5 = near(0.008333333333333333);
c6 = near(0.001388888888888889);

head = rnd(head_);
tail = rnd(tail_);
r = rnd(head + tail);
th = near(t_);
tl = near(t_ - th);
st = short(th);
sh = short(head);
rest rnd= (th - st) + tl;
product = st * sh;
sum = rnd(st + product);
error = rnd(product - (sum - st));
square = rnd(r * r);
poly rnd= square * (((0.5 + r * c3) + square * (c4 + r * c5)) + (square * square) * c6);
low rnd= error + (st * (((head - sh) + tail) + poly) + rest * ((1 + r) + poly));

R = head + tail;
Poly = (r * r) * (((0.5 + r * c3) + (r * r) * (c4 + r * c5)) + ((r * r) * (r * r)) * c6);
Error = product - (sum - st);
Low = Error + (st * (((head - sh) + tail) + Poly) + (t_ - st) * ((1 + r) + Poly));
ideal = t_ * (1 + R + Poly);
computed = sum + low;

# 1e-20, or 2^-66.4, against an ideal above 0.997; p on r adds 2^-69.5, the taylor terms 2^-72 by
# tests/math/sollya/exp.sol, and the round test's sums 2^-70, all under 2^-66 of the result
{ head_ in [-0.002708, 0.002708] /\ tail_ in [-1.32e-8, 1.32e-8] /\ t_ in [1, 2]
  -> computed - ideal in [-1e-20, 1e-20] }

computed - ideal -> (low - Low) + (t_ - st) * (r - R);
rest - (t_ - st) -> (rest - ((th - st) + tl)) + (tl - (t_ - th));
Error -> -(sum - (st + product));

# exp_fast_reduced in std/math/double_double: th + low against t (1 + r + rl + r^2 p(r)), with p
# as the code evaluates it and t = 2^(j/128) in [1, 2]; check.sh runs it in each rounding mode
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

c3 = near(0.16666666666666666);
c4 = near(0.041666666666666664);
c5 = near(0.008333333333333333);
c6 = near(0.001388888888888889);

r = rnd(r_);
rl = rnd(rl_);
th = near(t_);
tl = near(t_ - th);

square = rnd(r * r);
poly rnd= square * (((0.5 + r * c3) + square * (c4 + r * c5)) + (square * square) * c6);
low rnd= th * r + (th * (rl + poly) + tl * (1 + r));
Inner = 0.5 + r * (c3 + r * (c4 + r * (c5 + r * c6)));
Poly = (r * r) * (((0.5 + r * c3) + (r * r) * (c4 + r * c5)) + ((r * r) * (r * r)) * c6);
Low = th * r + (th * (rl + Poly) + tl * (1 + r));
ideal = t_ * (1 + r + rl + r * r * Inner);
computed = th + low;

# 1.9e-18, or 2^-58.86, against an ideal above 0.997 is a relative error under 2^-58.8; the
# taylor terms add 2^-72 by tests/math/sollya/exp.sol and rl r adds 2^-69.5
{ r_ in [-0.002708, 0.002708] /\ rl_ in [-4.4e-19, 4.4e-19] /\ t_ in [1, 2]
  -> computed - ideal in [-1.9e-18, 1.9e-18] /\ ideal in [0.997, 2.006] }

computed - ideal -> (low - Low) + ((th + tl - t_) * (1 + r) + (th - t_) * (rl + r * r * Inner));
th + tl - t_ -> tl - (t_ - th);

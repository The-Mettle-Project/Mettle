# log_fast in std/math/double_double: sum + low against e ln2 + t + z + z^2 p(z) with p as the
# code evaluates it on r; z = m inv - 1 is exact as r + rl, t = -ln(inv), and two_sum's error
# terms are one rounding of the exact error, which also bounds them in the directed modes
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

l2h = 0x1.62e42fee00000p-1;
l2l = 0x1.a39ef35793c76p-33;
c3 = 0x1.5555555555555p-2;
c5 = 0x1.999999999999ap-3;
c6 = -0x1.5555555555555p-3;
c7 = 0x1.2492492492492p-3;

e = int<ne>(e_);
th = near(t_);
tl = near(t_ - th);
r = rnd(z_);
rl = rnd(z_ - r);
shifted = e * l2h + th;
shift = rnd(shifted);
shiftl = rnd(shifted - shift);
summed = shift + r;
sum = rnd(summed);
suml = rnd(summed - sum);
square = rnd(r * r);
poly rnd= square * (((-0.5 + r * c3) + square * (-0.25 + r * c5)) +
                    (square * square) * ((c6 + r * c7) + square * -0.125));
Poly = (r * r) * (((-0.5 + r * c3) + (r * r) * (-0.25 + r * c5)) +
                  ((r * r) * (r * r)) * ((c6 + r * c7) + (r * r) * -0.125));
low rnd= suml + (shiftl + ((tl + e * l2l) + (rl + poly)));
computed = sum + low;

Low = (summed - sum) + ((shifted - shift) + ((tl + e * l2l) + ((z_ - r) + poly)));
ideal = e * l2h + e * l2l + t_ + z_ + Poly;

# 1.28e-20 is 2^-66.09; p on r for z adds 2^-69, the taylor terms 2^-74.9 by
# tests/math/sollya/log.sol, and ln2 as l2h + l2l 2^-76, so the result is within 1.5e-20
{ z_ in [-0.00390, 0.00390] /\ e_ in [-1074, 1024] /\ t_ in [0.0038, 0.6913]
  -> computed - ideal in [-1.28e-20, 1.28e-20] }

computed - ideal -> (low - Low) + (poly - Poly) + (th + tl - t_);
th + tl - t_ -> tl - (t_ - th);

# log_fast in std/math/log_stages: high + low against e ln2 + t + r + r^2 p(r) + rl (1 - r + r^2),
# where z / c - 1 = r + rl exactly from a fused multiply add and t = -ln(1/c); the fast two sum's
# error is one rounding of the exact error, since |e l2h + th| >= |r| on the entries it uses
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;
@step = fixed<-32, ne>;

l2h = 0x1.62e42fee00000p-1;
l2l = 0x1.a39ef35793c76p-33;
c3 = 0x1.5555555555555p-2;
c5 = 0x1.999999999999ap-3;
c6 = -0x1.5555555555555p-3;
c7 = 0x1.2492492492492p-3;

e = int<ne>(e_);
th = step(t_);
tl = near(t_ - th);
r = rnd(r_);
rl = rnd(rl_);
square = rnd(r * r);
a = rnd(r * c3 + -0.5);
b = rnd(r * c5 + -0.25);
inner = rnd(square * b + a);
c = rnd(r * c7 + c6);
outer = rnd(square * -0.125 + c);
four = rnd(square * square);
pp = rnd(four * outer + inner);
poly = rnd(square * pp);
shift = rnd(e * l2h + th);
high = rnd(shift + r);
fs = rnd(shift + r - high);
tail = rnd(e * l2l + tl);
corr = rnd(rl * rnd(square - r) + rl);
s1 = rnd(corr + tail);
s2 = rnd(poly + s1);
low = rnd(fs + s2);
computed = high + low;

P = ((r * c3 + -0.5) + (r * r) * (r * c5 + -0.25))
    + ((r * r) * (r * r)) * ((r * r) * -0.125 + (r * c7 + c6));
Poly = (r * r) * P;
Corr = rl * (1 - r + r * r);
Rest = Poly + (Corr + (e * l2l + (t_ - th)));
ideal = e * l2h + th + r + Rest;

# 1.02e-20; the taylor terms add 2^-75.1 (tests/math/sollya/log.sol), rl r^3 1.3e-23 and ln2 as
# l2h + l2l 1.3e-23, so the result is within 1.5e-20
{ r_ in [-0.00389106, 0.00389106] /\ rl_ in [-2.23e-16, 2.23e-16] /\ e_ in [-1075, 1024]
  /\ t_ in [-0.3726, 0.3148]
  -> shift - (e * l2h + th) in [0, 0] /\ computed - ideal in [-1.05e-20, 1.05e-20] }

computed - ideal -> (low - (fs + s2)) + (fs - (shift + r - high)) + (s2 - Rest)
    + (shift - (e * l2h + th));
s2 - Rest -> (s2 - (poly + s1)) + (poly - Poly) + (s1 - (corr + tail)) + (corr - Corr)
    + (tail - (e * l2l + tl)) + (tl - (t_ - th));
corr - Corr -> (corr - (rl * rnd(square - r) + rl))
    + rl * ((rnd(square - r) - (square - r)) + (square - r * r));
poly - Poly -> (poly - square * pp) + (square - r * r) * pp + (r * r) * (pp - P);
pp - P -> (pp - (four * outer + inner)) + (four - (r * r) * (r * r)) * outer
    + ((r * r) * (r * r)) * (outer - ((r * r) * -0.125 + (r * c7 + c6)))
    + (inner - ((r * c3 + -0.5) + (r * r) * (r * c5 + -0.25)));
inner - ((r * c3 + -0.5) + (r * r) * (r * c5 + -0.25)) -> (inner - (square * b + a))
    + (square - r * r) * b + (r * r) * (b - (r * c5 + -0.25)) + (a - (r * c3 + -0.5));
outer - ((r * r) * -0.125 + (r * c7 + c6)) -> (outer - (square * -0.125 + c))
    + (square - r * r) * -0.125 + (c - (r * c7 + c6));

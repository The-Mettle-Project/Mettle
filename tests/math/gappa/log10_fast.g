# log_scaled_fast in std/math/log_stages for log10: high + low against
# e (sh + sl) + t + (r + r^2 p(r) + rl (1 - r + r^2)) (kh + kl), where z / c - 1 = r + rl exactly
# from a fused multiply add and t = log10(c); the fast two sum's error is one rounding of the
# exact error, since |e sh + th| >= |r kh| on the entries it uses
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;
@step = fixed<-43, ne>;

sh = 0x1.34413509f7800p-2;
sl = 0x1.fef311f12b358p-46;
kh = 0x1.bcb7b1526e50ep-2;
kl = 0x1.95355baaafad3p-57;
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
shift = rnd(e * sh + th);
scaled = rnd(r * kh);
scaled_low = r * kh - scaled;
high = rnd(shift + scaled);
fs = rnd(shift + scaled - high);
corr = rnd(rl * rnd(square - r) + rl);
rl_k = rnd(r * kl);
side = rnd(corr * kh + rl_k);
tail = rnd(e * sl + tl);
s1 = rnd(side + tail);
s2 = rnd(scaled_low + s1);
sum = rnd(fs + s2);
low = rnd(poly * kh + sum);
computed = high + low;

P = ((r * c3 + -0.5) + (r * r) * (r * c5 + -0.25))
    + ((r * r) * (r * r)) * ((r * r) * -0.125 + (r * c7 + c6));
Poly = (r * r) * P;
Corr = rl * (1 - r + r * r);
ideal = e * (sh + sl) + t_ + (r + Poly + Corr) * (kh + kl);

# 5.08e-21 rounding toward zero, under 2.6e-21 to nearest; the taylor terms add 2^-75.1
# (tests/math/sollya/log.sol) and rl r^3 1.3e-23, each times kh, and e sl 4e-27, so the result
# is within 5.2e-21
{ r_ in [-0.00389106, 0.00389106] /\ rl_ in [-2.23e-16, 2.23e-16] /\ e_ in [-1075, 1024]
  /\ t_ in [-0.161496, 0.137068]
  -> shift - (e * sh + th) in [0, 0] /\ computed - ideal in [-5.1e-21, 5.1e-21] }

computed - ideal -> (low - (poly * kh + sum)) + (sum - (fs + s2))
    + (fs - (shift + scaled - high)) + (shift - (e * sh + th))
    + (s2 - (scaled_low + s1)) + (s1 - (side + tail)) + (tail - (e * sl + tl)) + (tl - (t_ - th))
    + (side - (corr * kh + rl_k)) + (rl_k - r * kl)
    + (poly - Poly) * kh + (corr - Corr) * kh - (Poly + Corr) * kl;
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

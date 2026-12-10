@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

c3 = near(0.16666666666666285);
c4 = near(0.041666666666666824);
c5 = near(0.008333335277878091);
c6 = near(0.0013888890349462054);

r = rnd(r_);
rl = rnd(rl_);
th = near(t_);
tl = near(t_ - th);

square = rnd(r * r);
poly rnd= square * (((0.5 + r * c3) + square * (c4 + r * c5)) + (square * square) * c6);
product = rnd(th * r);
RestR = (th * r - product) + th * (rl + rl * r) + tl * (1 + (r + poly));
rest = rnd(RestR);
firsts = (th - 1) + product;
first = rnd(firsts);
tp = rnd(th * poly);
seconds = first + tp;
second = rnd(seconds);
low rnd= (rnd(firsts - first) + rnd(seconds - second)) + rest;
result = rnd(second + low);
lowout = rnd(low - (result - second));
computed = 1 + result + lowout;

Poly = (r * r) * (((0.5 + r * c3) + (r * r) * (c4 + r * c5)) + ((r * r) * (r * r)) * c6);
Rest = (th * r - product) + th * (rl + rl * r) + tl * (1 + (r + Poly));
ideal = t_ * (1 + r + rl + rl * r + Poly);

{ r_ in [-0.002708, 0.002708] /\ rl_ in [-4.4e-19, 4.4e-19] /\ t_ in [1, 2]
  -> computed - ideal in [-7.43e-21, 7.43e-21] }

computed - ideal -> (lowout - (low - (result - second))) +
                    (low - ((firsts - first) + (seconds - second) + rest)) + (tp - th * poly) +
                    th * (poly - Poly) + (rest - Rest) - tl * rl * (1 + r) +
                    (th + tl - t_) * (1 + r + rl + rl * r + Poly);
th + tl - t_ -> tl - (t_ - th);
rest - Rest -> (rest - RestR) + tl * (poly - Poly);
result - second -> (result - (second + low)) + low;

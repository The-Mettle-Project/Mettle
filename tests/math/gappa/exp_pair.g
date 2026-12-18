# exp_pair in std/math/exp_stages: high + low against t (1 + R + q(R)) with R = head - tail, each
# fused multiply add one rounding; check.sh runs it in each rounding mode
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

q1 = near(0.16666666666661333895405050498084165155887603759765625);
q2 = near(4.166666666666889173864518625123309902846813201904296875e-2);
q3 = near(8.33334060695093727100246638883618288673460483551025390625e-3);
q4 = near(1.388889434298085263919109166863563586957752704620361328125e-3);

th = near(t_);
tl = near(t_ - th);
tail = rnd(tail_);
r = rnd(head - tail);
r2 = rnd(r * r);
a = rnd(r * q1 + 0.5);
b = rnd(r * q3 + q2);
s = rnd(r2 * b + a);
r4 = rnd(r2 * r2);
s2 = rnd(r4 * q4 + s);
q = rnd(r2 * s2);
h = rnd(th * head + th);
d = rnd(th - h);
e = rnd(th * head + d);
m = rnd(tl * r + tl);
u = rnd(q - tail);
v = rnd(th * u + m);
low = rnd(e + v);

R = head - tail_;
S2r = (r * q1 + 0.5) + (r * r) * (r * q3 + q2) + ((r * r) * (r * r)) * q4;
Qr = (r * r) * S2r;
S2R = (R * q1 + 0.5) + (R * R) * (R * q3 + q2) + ((R * R) * (R * R)) * q4;
QR = (R * R) * S2R;
ideal = t_ * (1 + R + QR);
computed = h + low;
Dpoly = q1 + q2 * (r + R) + q3 * (r * r + r * R + R * R) + q4 * ((r + R) * (r * r + R * R));

# 4.76e-20; the fit adds 2^-69 relative by tests/math/sollya/exp.sol and k c3 2^-78, so exp's
# round test at 7e-20 leaves room for the roundings of low - 7e-20 and low + 7e-20. erfc_far
# takes the bound on low
{ head in [-0.0054155, 0.0054155] /\ @FIX(head, -1074) /\ tail_ in [-4.5e-8, 4.5e-8]
  /\ t_ in [1, 2]
  -> computed - ideal in [-4.76e-20, 4.76e-20] /\ low / h in [-1.6e-5, 1.6e-5] }

q - Qr -> (q - r2 * s2) + (r2 - r * r) * s2 + (r * r) * (s2 - S2r);
s2 - S2r -> (s2 - (r4 * q4 + s)) + (r4 - (r * r) * (r * r)) * q4 + (s - (r2 * b + a))
            + (r2 - r * r) * b + (r * r) * (b - (r * q3 + q2)) + (a - (r * q1 + 0.5));
Qr - QR -> (r - R) * ((r + R) * S2r + (R * R) * Dpoly);
th * head + d -> (d - (th - h)) - (h - (th * head + th));
computed - ideal -> (low - (e + v)) + (e - (th * head + d)) + (d - (th - h))
                    + (v - (th * u + m)) + th * (u - (q - tail)) + (m - (tl * r + tl))
                    + th * (q - Qr) + th * (Qr - QR) + th * (tail_ - tail)
                    + (tl - (t_ - th)) * (1 + R) + tl * (r - R) - (t_ - th) * QR;

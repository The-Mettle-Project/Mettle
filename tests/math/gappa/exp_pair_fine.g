# exp_pair_fine in std/math/exp_stages: high + low against t (1 + R + q(R)) with R = head - tail
# and the polynomial taken at head, each fused multiply add one rounding
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

q1 = near(0.16666666666661333895405050498084165155887603759765625);
q2 = near(4.166666666666889173864518625123309902846813201904296875e-2);
q3 = near(8.33334060695093727100246638883618288673460483551025390625e-3);
q4 = near(1.388889434298085263919109166863563586957752704620361328125e-3);

th = near(t_);
tl = near(t_ - th);
tail = rnd(tail_);
r2 = rnd(head * head);
a = rnd(head * q1 + 0.5);
b = rnd(head * q3 + q2);
s = rnd(r2 * b + a);
r4 = rnd(r2 * r2);
s2 = rnd(r4 * q4 + s);
q = rnd(r2 * s2);
h = rnd(th * head + th);
d = rnd(th - h);
e = rnd(th * head + d);
m = rnd(tl * head + tl);
u = rnd(q - tail);
v = rnd(th * u + m);
low = rnd(e + v);

R = head - tail_;
S2r = (head * q1 + 0.5) + (head * head) * (head * q3 + q2) + ((head * head) * (head * head)) * q4;
Qr = (head * head) * S2r;
S2R = (R * q1 + 0.5) + (R * R) * (R * q3 + q2) + ((R * R) * (R * R)) * q4;
QR = (R * R) * S2R;
ideal = t_ * (1 + R + QR);
computed = h + low;
Dpoly = q1 + q2 * (head + R) + q3 * (head * head + head * R + R * R)
    + q4 * ((head + R) * (head * head + R * R));

# 5.01e-20 rounding toward zero; the fit adds 2^-69 relative by tests/math/sollya/exp.sol, so
# exp2's round test at 7e-20 leaves room for the roundings of low - 7e-20 and low + 7e-20
{ head in [-0.0054155, 0.0054155] /\ @FIX(head, -1074) /\ tail_ in [-1.1e-18, 1.1e-18]
  /\ t_ in [1, 2]
  -> computed - ideal in [-5.1e-20, 5.1e-20] }

q - Qr -> (q - r2 * s2) + (r2 - head * head) * s2 + (head * head) * (s2 - S2r);
s2 - S2r -> (s2 - (r4 * q4 + s)) + (r4 - (head * head) * (head * head)) * q4 + (s - (r2 * b + a))
            + (r2 - head * head) * b + (head * head) * (b - (head * q3 + q2))
            + (a - (head * q1 + 0.5));
Qr - QR -> (head - R) * ((head + R) * S2r + (R * R) * Dpoly);
th * head + d -> (d - (th - h)) - (h - (th * head + th));
computed - ideal -> (low - (e + v)) + (e - (th * head + d)) + (d - (th - h))
                    + (v - (th * u + m)) + th * (u - (q - tail)) + (m - (tl * head + tl))
                    + th * (q - Qr) + th * (Qr - QR) + th * (tail_ - tail)
                    + (tl - (t_ - th)) * (1 + R) + tl * (head - R) - (t_ - th) * QR;
head - R -> tail_;

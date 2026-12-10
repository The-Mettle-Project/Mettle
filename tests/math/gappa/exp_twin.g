# exp_twin in std/math/exp_stages: rise + rise_low against t (1 + R + p(R)) and fall + fall_low
# against f (1 - R + p(-R)) with R = head - tail and p(R) = even(R) + odd(R) shared, each fused
# multiply add one rounding
@near = float<ieee_64, ne>;
@rnd = float<ieee_64, ne>;

q1 = near(0.16666666666661333895405050498084165155887603759765625);
q2 = near(4.166666666666889173864518625123309902846813201904296875e-2);
q3 = near(8.33334060695093727100246638883618288673460483551025390625e-3);
q4 = near(1.388889434298085263919109166863563586957752704620361328125e-3);

th = near(t_);
tl = near(t_ - th);
fh = near(f_);
fl = near(f_ - fh);
tail = rnd(tail_);
r = rnd(head - tail);
square = rnd(r * r);
e4 = rnd(square * q4 + q2);
e2 = rnd(square * e4 + 0.5);
even = rnd(square * e2);
cube = rnd(square * r);
o2 = rnd(square * q3 + q1);
odd = rnd(cube * o2);
rest = rnd(odd - tail);
h = rnd(th * head + th);
d = rnd(th - h);
e = rnd(th * head + d);
m = rnd(tl * r + tl);
u = rnd(even + rest);
v = rnd(th * u + m);
low = rnd(e + v);
hf = rnd(fh * (-head) + fh);
df = rnd(fh - hf);
ef = rnd(fh * (-head) + df);
mf = rnd(fl * (-r) + fl);
uf = rnd(even - rest);
vf = rnd(fh * uf + mf);
lowf = rnd(ef + vf);

R = head - tail_;
Er = (r * r) * (0.5 + (r * r) * (q2 + (r * r) * q4));
Or = (r * r * r) * (q1 + (r * r) * q3);
S2r = (r * q1 + 0.5) + (r * r) * (r * q3 + q2) + ((r * r) * (r * r)) * q4;
Qr = (r * r) * S2r;
S2R = (R * q1 + 0.5) + (R * R) * (R * q3 + q2) + ((R * R) * (R * R)) * q4;
QR = (R * R) * S2R;
Smr = (-r * q1 + 0.5) + (r * r) * (-r * q3 + q2) + ((r * r) * (r * r)) * q4;
SmR = (-R * q1 + 0.5) + (R * R) * (-R * q3 + q2) + ((R * R) * (R * R)) * q4;
QmR = (R * R) * SmR;
Qmr = (r * r) * Smr;
Dpoly = q1 + q2 * (r + R) + q3 * (r * r + r * R + R * R) + q4 * ((r + R) * (r * r + R * R));
Dm = -q1 + q2 * (r + R) - q3 * (r * r + r * R + R * R) + q4 * ((r + R) * (r * r + R * R));
ideal = t_ * (1 + R + QR);
computed = h + low;
ideal_fall = f_ * (1 - R + QmR);
computed_fall = hf + lowf;

# 3.46e-20 rounding down or toward zero, 1.82e-20 to nearest; the fit adds 2^-69 relative by
# tests/math/sollya/exp.sol, so each part stays inside the 4.79e-20 that exp_spread.g takes, and
# its low part inside 3e-5 of its high part
{ head in [-0.0054155, 0.0054155] /\ @FIX(head, -1074) /\ tail_ in [-4.5e-8, 4.5e-8]
  /\ t_ in [1, 2] /\ f_ in [1, 2]
  -> computed - ideal in [-3.5e-20, 3.5e-20] /\ computed_fall - ideal_fall in [-3.5e-20, 3.5e-20]
  /\ low / h in [-3e-5, 3e-5] /\ lowf / hf in [-3e-5, 3e-5] }

even - Er -> (even - square * e2) + (square - r * r) * e2
    + (r * r) * (e2 - (0.5 + (r * r) * (q2 + (r * r) * q4)));
e2 - (0.5 + (r * r) * (q2 + (r * r) * q4)) -> (e2 - (square * e4 + 0.5)) + (square - r * r) * e4
    + (r * r) * (e4 - (q2 + (r * r) * q4));
e4 - (q2 + (r * r) * q4) -> (e4 - (square * q4 + q2)) + (square - r * r) * q4;
odd - Or -> (odd - cube * o2) + (cube - r * r * r) * o2 + (r * r * r) * (o2 - (q1 + (r * r) * q3));
cube - r * r * r -> (cube - square * r) + (square - r * r) * r;
o2 - (q1 + (r * r) * q3) -> (o2 - (square * q3 + q1)) + (square - r * r) * q3;
Qr - QR -> (r - R) * ((r + R) * S2r + (R * R) * Dpoly);
Qmr - QmR -> (r - R) * ((r + R) * Smr + (R * R) * Dm);
th * head + d -> (d - (th - h)) - (h - (th * head + th));
fh * (-head) + df -> (df - (fh - hf)) - (hf - (fh * (-head) + fh));
computed - ideal -> (low - (e + v)) + (e - (th * head + d)) + (d - (th - h))
    + (v - (th * u + m)) + th * (u - (even + rest)) + (m - (tl * r + tl))
    + th * (rest - (odd - tail)) + th * (even - Er) + th * (odd - Or) + th * (Qr - QR)
    + th * (tail_ - tail) + (tl - (t_ - th)) * (1 + R) + tl * (r - R) - (t_ - th) * QR;
computed_fall - ideal_fall -> (lowf - (ef + vf)) + (ef - (fh * (-head) + df)) + (df - (fh - hf))
    + (vf - (fh * uf + mf)) + fh * (uf - (even - rest)) + (mf - (fl * (-r) + fl))
    - fh * (rest - (odd - tail)) + fh * (even - Er) - fh * (odd - Or) + fh * (Qmr - QmR)
    - fh * (tail_ - tail) + (fl - (f_ - fh)) * (1 - R) - fl * (r - R) - (f_ - fh) * QmR;

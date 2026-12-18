# cell 0 of TANGENT_CELLS in std/math/trig_stages, odd with c1 = 1, for 2^-41 <= t <= pi/512
# (1 + 2^-20) and t_low = t d with |d| <= 2^-52 (1 + 2^-52): the high part is t exactly, the pair
# is within 2.24e-20 of u + u^3 q(u^2) at u = t + t_low and the low part under 1.3e-5 of t; each
# rounding is a relative error under 2^-52, which covers every mode, and the cell is odd, which
# covers negative t
@rnd = float<ieee_64, ne>;

c3 = 0x1.5555555555555p-2;
c5 = 0x1.1111111133a6ep-3;
c7 = 0x1.ba1b31964844bp-5;
c9 = 0x1.9a420b484cabfp-6;

A = t * t;
square = A * (1 + e1);
fourth = square * square * (1 + e2);
near = (c3 + square * c5) * (1 + e5);
far = (c7 + square * c9) * (1 + e7);
rest = (near + fourth * far) * (1 + e8);
cube = square * t * (1 + e14);
low = (t * d + cube * rest) * (1 + e15);

Near = c3 + A * c5;
Far = c7 + A * c9;
R = Near + A * A * Far;
U = A * (1 + d) * (1 + d);
Q = c3 + U * (c5 + U * (c7 + U * c9));
D = c5 + c7 * (U + A) + c9 * (U * U + U * A + A * A);
u = t * (1 + d);
Si = u + u * u * u * Q;
Pf = t + t * d + t * t * t * R;

{ t in [1b-41, 0x1.921fce663e25dp-8] /\ d in [-4503599627370497b-104, 4503599627370497b-104]
  /\ e1 in [-1b-52, 1b-52] /\ e2 in [-1b-52, 1b-52] /\ e5 in [-1b-52, 1b-52]
  /\ e7 in [-1b-52, 1b-52] /\ e8 in [-1b-52, 1b-52] /\ e14 in [-1b-52, 1b-52]
  /\ e15 in [-1b-52, 1b-52]
  -> (t + low - Si) / Si in [-2.24e-20, 2.24e-20] /\ low / t in [-1.3e-5, 1.3e-5] }

rest - R -> (near + fourth * far) * e8 + (near - Near) + fourth * (far - Far)
  + (fourth - A * A) * Far;
near - Near -> (c3 + square * c5) * e5 + c5 * A * e1;
far - Far -> (c7 + square * c9) * e7 + c9 * A * e1;
fourth - A * A -> square * square * e2 + A * e1 * (square + A);
(t + low - Pf) / t -> d * e15 + A * ((1 + e1) * (1 + e14) * (1 + e15) - 1) * rest
  + A * (rest - R);
(Si - Pf) / t -> A * d * ((3 + 3 * d + d * d) * Q + A * (2 + d) * D);
Si / t -> (1 + d) + A * (1 + d) * (1 + d) * (1 + d) * Q;
(t + low - Si) / Si -> ((t + low - Pf) / t - (Si - Pf) / t) / (Si / t);
low / t -> (d + A * (1 + e1) * (1 + e14) * rest) * (1 + e15);

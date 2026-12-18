// constants for the std/math atan kernel: sollya atan.sol
prec = 400;
display = decimal;
// atan(t) = t + t^3 p(t^2) on |t| <= 1/128 plus slack for the rounded reduction, p the taylor
// terms rounded to doubles; the error is even, so the half interval away from 0 covers it
interval = [1b-30; 0.0079];
p = round(-1/3, D, RN) + round(1/5, D, RN) * x^2 + round(-1/7, D, RN) * x^4 +
    round(1/9, D, RN) * x^6;
print("p error 2^", log2(dirtyinfnorm((x + x^3 * p) / atan(x) - 1, interval)));
for i from 0 to 6 by 2 do print("p", i, coeff(p, i));
// atan(k / 128) for k in 0..128 as a pair of doubles, bit patterns
for k from 0 to 128 do {
  high = round(atan(k / 128), D, RN);
  printdouble(high);
  printdouble(round(atan(k / 128) - high, D, RN));
};
// pi/2 - atan(k / 128) for k in 0..128 as a pair of doubles, bit patterns
for k from 0 to 128 do {
  high = round(pi / 2 - atan(k / 128), D, RN);
  printdouble(high);
  printdouble(round(pi / 2 - atan(k / 128) - high, D, RN));
};
print("half pi", round(pi / 2, D, RN), round(pi / 2 - round(pi / 2, D, RN), D, RN));
// atan_quick's p on |t| <= 0.00792 by minimax at 300 bits, its error relative to t
prec = 300;
w = 0.00792;
g = (atan(sqrt(x)) - sqrt(x)) / sqrt(x)^3;
q = fpminimax(g, 3, [|D...|], [2^-80; w^2], floating, absolute);
print("quick p error 2^", round(log2(dirtyinfnorm((q - g) * x, [2^-80; w^2])), 12, RN));
for i from 0 to 3 do print("quick p", i, coeff(q, i));

// the polynomial of std/math asin_quick: sollya asin.sol
prec = 400;
// asin(s) = s + s^3 / 6 + s^5 q(s^2) for s <= 1/2; q's relative error times s^2 q(s^2) <= 0.0221
// bounds the error of the s^5 term against s^3
f = (asin(sqrt(x)) - sqrt(x) - x * sqrt(x) / 6) / (x^2 * sqrt(x));
interval = [1b-24; 0.25];
q = fpminimax(f, 12, [|D...|], interval, floating, relative);
e = dirtyinfnorm(q / f - 1, interval);
print("q relative error 2^", round(log2(e), 12, RN));
print("against s^3 2^", round(log2(e * 0.25 * f(0.25)), 12, RN));
for i from 0 to 12 do printdouble(coeff(q, i));

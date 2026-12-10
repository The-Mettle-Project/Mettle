prec = 400;
f = (asin(sqrt(x)) - sqrt(x) - x * sqrt(x) / 6) / (x^2 * sqrt(x));
interval = [1b-24; 0.25];
q = fpminimax(f, 12, [|D...|], interval, floating, relative);
e = dirtyinfnorm(q / f - 1, interval);
print("q relative error 2^", round(log2(e), 12, RN));
print("against s^3 2^", round(log2(e * 0.25 * f(0.25)), 12, RN));
for i from 0 to 12 do printdouble(coeff(q, i));

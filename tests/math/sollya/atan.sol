prec = 400;
display = decimal;
interval = [1b-30; 0.0079];
p = round(-1/3, D, RN) + round(1/5, D, RN) * x^2 + round(-1/7, D, RN) * x^4 +
    round(1/9, D, RN) * x^6;
print("p error 2^", log2(dirtyinfnorm((x + x^3 * p) / atan(x) - 1, interval)));
for i from 0 to 6 by 2 do print("p", i, coeff(p, i));
for k from 0 to 64 do {
  high = round(atan(k / 64), D, RN);
  printdouble(high);
  printdouble(round(atan(k / 64) - high, D, RN));
};
print("half pi", round(pi / 2, D, RN), round(pi / 2 - round(pi / 2, D, RN), D, RN));

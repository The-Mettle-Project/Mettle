prec = 200;
display = decimal;
zmax = 0.02945;
remainder = zmax^11 / 29 / (1 - zmax) * 7;
perror = round(log2(remainder), 12, RN);
serror = round(log2(remainder * zmax^3 / 7), 12, RN);
print("p error 2^", perror, "so the series error is under 2^", serror);
for j from 0 to 10 do print("p", j, round(1 / (2 * j + 7), D, RN));
print("two fifths", round(2 / 5, D, RN), round(2 / 5 - round(2 / 5, D, RN), D, RN));
print("two thirds", round(2 / 3, D, RN), round(2 / 3 - round(2 / 3, D, RN), D, RN));
fasterror = round(log2(0.004^9 / 9), 12, RN);
print("fast taylor error 2^", fasterror);
for j from 0 to 127 do {
  inv = round(1 / (1 + (j + 1/2) / 128), 20, RN);
  l = -log(inv);
  printdouble(inv);
  printdouble(round(l, D, RN));
  printdouble(round(l - round(l, D, RN), D, RN));
};

near = x - x^2 / 2 + x^3 * (D(1/3) - x / 4 + x^2 * D(1/5) + x^3 * D(-1/6) + x^4 * D(1/7) -
       x^5 / 8 + x^6 * D(1/9) + x^7 * D(-1/10));
nearerror = max(dirtyinfnorm((near - log(1 + x)) / x^3, [1b-60; 1b-7]),
                dirtyinfnorm((near - log(1 + x)) / x^3, [-1b-7; -1b-60]));
print("near one series error against f^3 2^", round(log2(nearerror), 12, RN));

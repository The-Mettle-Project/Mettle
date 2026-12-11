// constants for the std/math double-double log kernel: sollya log.sol
prec = 200;
display = decimal;
// ln m = 2 atanh(t) with t = (m - 1) / (m + 1) and m in sqrt(1/2)..sqrt(2), so |t| <= 0.1716 and
// z = t^2 <= 0.02944. The terms past t^5 are 2 t^7 p(z) with p(z) the taylor sum of z^j / (2j + 7)
// for j to 10, whose tail is under z^11 / 29 / (1 - z) against p >= 1/7; that relative error
// counts z^3 / 7 toward the whole series
zmax = 0.02945;
remainder = zmax^11 / 29 / (1 - zmax) * 7;
perror = round(log2(remainder), 12, RN);
serror = round(log2(remainder * zmax^3 / 7), 12, RN);
print("p error 2^", perror, "so the series error is under 2^", serror);
for j from 0 to 10 do print("p", j, round(1 / (2 * j + 7), D, RN));
print("two fifths", round(2 / 5, D, RN), round(2 / 5 - round(2 / 5, D, RN), D, RN));
print("two thirds", round(2 / 3, D, RN), round(2 / 3 - round(2 / 3, D, RN), D, RN));
// log_fast: m in 1..2 splits by its top 7 fraction bits into j, with inv_j = 1 / (1 + (j + 1/2) /
// 128) rounded to 20 bits so m inv_j is exact in two parts, and -ln(inv_j) as a pair; ln(1 + r) for
// |r| <= 0.0040 by taylor terms to r^8 leaves under 2^-75
fasterror = round(log2(0.004^9 / 9), 12, RN);
print("fast taylor error 2^", fasterror);
for j from 0 to 127 do {
  inv = round(1 / (1 + (j + 1/2) / 128), 20, RN);
  l = -log(inv);
  printdouble(inv);
  printdouble(round(l, D, RN));
  printdouble(round(l - round(l, D, RN), D, RN));
};

// log_near_one: f - f^2 / 2 + f^3 p(f) with the taylor terms to f^10 rounded to doubles
near = x - x^2 / 2 + x^3 * (D(1/3) - x / 4 + x^2 * D(1/5) + x^3 * D(-1/6) + x^4 * D(1/7) -
       x^5 / 8 + x^6 * D(1/9) + x^7 * D(-1/10));
nearerror = max(dirtyinfnorm((near - log(1 + x)) / x^3, [1b-60; 1b-7]),
                dirtyinfnorm((near - log(1 + x)) / x^3, [-1b-7; -1b-60]));
print("near one series error against f^3 2^", round(log2(nearerror), 12, RN));

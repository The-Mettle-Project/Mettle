// constants for the std/math erf and erfc kernels: sollya erf.sol
prec = 300;
display = decimal;
f = erfc(x) * exp(x^2);
// near pieces: erfc(x) e^(x^2) on x in [m - 1/8, m + 1/8] for m = 5/8, 7/8 .. 31/8, in t = x - m
for i from 0 to 13 do {
  m = 5/8 + i / 4;
  g = f(m + x);
  p = fpminimax(g, 15, [|DD, D...|], [-1/8; 1/8], floating, relative);
  print("near", i, "error 2^", log2(dirtyinfnorm(p / g - 1, [-1/8; 1/8])));
  c = coeff(p, 0);
  printdouble(round(c, D, RN));
  printdouble(round(c - round(c, D, RN), D, RN));
  for j from 1 to 15 do printdouble(coeff(p, j));
};
// far pieces: x erfc(x) e^(x^2) in u = 1 / x^2 on x in [4, 6], [6, 10] and [10, 27.3]
bounds = [|4, 6, 10, 27.3|];
for i from 0 to 2 do {
  lo = 1 / bounds[i + 1]^2;
  hi = 1 / bounds[i]^2;
  g = (1 / sqrt(x)) * erfc(1 / sqrt(x)) * exp(1 / x);
  p = fpminimax(g, 13, [|DD, D...|], [lo; hi], floating, relative);
  print("far", i, "error 2^", log2(dirtyinfnorm(p / g - 1, [lo; hi])));
  c = coeff(p, 0);
  printdouble(round(c, D, RN));
  printdouble(round(c - round(c, D, RN), D, RN));
  for j from 1 to 13 do printdouble(coeff(p, j));
};
// erfc(x) under 2^-1075 past this x, and under 2^-54 past the second
print("underflow", round(27.2263, D, RN), log2(erfc(27.2263)), log2(erfc(27.227)));
print("one", log2(erfc(5.9215)), log2(erfc(5.93)));
print("two over sqrt pi", round(2 / sqrt(pi), D, RN),
      round(2 / sqrt(pi) - round(2 / sqrt(pi), D, RN), D, RN));

// constants for the std/math erf and erfc kernels: sollya erf.sol
prec = 300;
display = decimal;
// ERF_PIECES: erf(m + t) for m = 3/32, 5/32 .. 189/32 and |t| <= 1/32, c0 and c1 as pairs
worst = 0;
for i from 1 to 94 do {
  m = (2 * i + 1) / 32;
  g = erf(m + x);
  p = fpminimax(g, 10, [|DD, DD, D...|], [-1/32; 1/32], floating, relative);
  e = sup(supnorm(p, g, [-1/32; 1/32], relative, 2^-20));
  if e > worst then worst = e;
  for j from 0 to 1 do {
    h = round(coeff(p, j), D, RN);
    printdouble(h);
    printdouble(coeff(p, j) - h);
  };
  for j from 2 to 10 do printdouble(coeff(p, j));
};
print("erf pieces error 2^", log2(worst));
// erf_small: erf(x) = x p(x^2) for |x| <= 1/16, c1 as a pair, then c3 .. c11
g = erf(sqrt(x)) / sqrt(x);
p = fpminimax(g, 5, [|DD, D...|], [2^-200; 1/256], floating, relative);
e = supnorm(x * p(x^2), erf(x), [2^-100; 1/16], relative, 2^-20);
print("erf small error 2^", log2(sup(e)));
h = round(coeff(p, 0), D, RN);
printdouble(h);
printdouble(coeff(p, 0) - h);
for j from 1 to 5 do printdouble(coeff(p, j));
// ERFC_PIECES: erfc(x) e^(x^2) about the middle m of each sixteenth of a binade from 1/2 to
// 27.5, in t = x - m
f = erfc(x) * exp(x^2);
worst = 0;
for b from -1 to 4 do {
  for k from 0 to 15 do {
    if 2^b * (1 + k / 16) < 27.2263 then {
      m = 2^b * (1 + (2 * k + 1) / 32);
      w = 2^b / 32;
      g = f(m + x);
      p = fpminimax(g, 10, [|DD, DD, D...|], [-w; w], floating, relative);
      e = sup(supnorm(p, g, [-w; w], relative, 2^-15));
      if e > worst then worst = e;
      for j from 0 to 1 do {
        h = round(coeff(p, j), D, RN);
        printdouble(h);
        printdouble(coeff(p, j) - h);
      };
      for j from 2 to 10 do printdouble(coeff(p, j));
    };
  };
};
print("erfc pieces error 2^", log2(worst));
// erfc(x) under 2^-1075 past the first x, and under 2^-54 from the second
print("underflow", round(27.2263, D, RN), log2(erfc(27.2263)), log2(erfc(27.227)));
print("one", log2(erfc(0x1.7afb48dc96626p+2)), log2(erfc(0x1.7afb48dc96627p+2)));
print("two over sqrt pi", round(2 / sqrt(pi), D, RN),
      round(2 / sqrt(pi) - round(2 / sqrt(pi), D, RN), D, RN));

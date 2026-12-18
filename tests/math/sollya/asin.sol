// constants for the std/math asin kernels: sollya asin.sol
prec = 300;
display = decimal;
// ASIN_CELLS: asin(k / 128 + t) for k = 1 .. 91 and |t| <= 1/128 inside 1/128 .. 1/sqrt(2), the
// rounding of k in any mode keeping t there, c0 and c1 as pairs, then c2 .. c12; the error is
// bounded 2^-50 past each end
worst = 0;
bases = [||];
for k from 1 to 91 do {
  m = k / 128;
  g = asin(m + x);
  lo = -1/128;
  hi = 1/128;
  if k == 1 then lo = 0;
  if k == 91 then hi = 0;
  p = fpminimax(g, 12, [|DD, DD, D...|], [lo; hi], floating, relative);
  e = sup(supnorm(p, g, [lo - 2^-50; hi + 2^-50], relative, 2^-20));
  if e > worst then worst = e;
  h = round(coeff(p, 0), D, RN);
  bases = bases :. (h + round(coeff(p, 0) - h, D, RN)) :. coeff(p, 2);
  for j from 0 to 1 do {
    h = round(coeff(p, j), D, RN);
    printdouble(h);
    printdouble(coeff(p, j) - h);
  };
  for j from 2 to 12 do printdouble(coeff(p, j));
};
print("asin cells error 2^", evaluate(log2(worst), 1));
// ACOS_BASES: for each cell above, pi/2 - c0 and pi/2 + c0 as pairs from c0 as stored, each
// followed by -sign c2 and -sign; cell 0 is zeros
for k from 1 to 91 do {
  for sign in [|1, -1|] do {
    b = pi / 2 - sign * bases[2 * k - 2];
    h = round(b, D, RN);
    printdouble(h);
    printdouble(b - h);
    printdouble(-sign * bases[2 * k - 1]);
    printdouble(-sign);
  };
};
// asin_small: asin(x) = x + x^3 p(x^2) for |x| <= 1/128, p(0) = 1/6 as a pair
g = (asin(sqrt(x)) - sqrt(x)) / sqrt(x)^3;
p = fpminimax(g, 4, [|DD, D...|], [2^-200; 2^-14], floating, relative);
e = supnorm(x + x^3 * p(x^2), asin(x), [2^-100; 1/128 + 2^-50], relative, 2^-20);
print("asin small error 2^", evaluate(log2(sup(e)), 1));
h = round(coeff(p, 0), D, RN);
printdouble(h);
printdouble(coeff(p, 0) - h);
for j from 1 to 4 do printdouble(coeff(p, j));
// ROOT_CELLS: asin(sqrt(z)) / sqrt(z) for z = k / 128 + v, k = 0 .. 19 and |v| <= 1/128 inside
// the z of a >= 1/sqrt(2), the rounding of k in any mode keeping v there, r0 and r1 as pairs,
// then r2 .. r8; cells 0 and 1 are bounded through asin(y) = y R(y^2) to keep clear of z = 0
zmax = (1 - 0x1.6a09e667f3bcdp-1) / 2;
worst = 0;
for k from 0 to 19 do {
  m = k / 128;
  lo = -1/128;
  hi = 1/128;
  if k == 0 then lo = 2^-200;
  if k == 1 then lo = 2^-200 - m;
  if m + hi > zmax then hi = zmax - m + 2^-50;
  g = asin(sqrt(m + x)) / sqrt(m + x);
  p = fpminimax(g, 8, [|DD, DD, D...|], [lo; hi], floating, relative);
  if k <= 1 then
    e = sup(supnorm(x * p(x^2 - m), asin(x), [2^-100; sqrt(m + hi)], relative, 2^-20))
  else
    e = sup(supnorm(p, g, [lo; hi], relative, 2^-20));
  if e > worst then worst = e;
  for j from 0 to 1 do {
    h = round(coeff(p, j), D, RN);
    printdouble(h);
    printdouble(coeff(p, j) - h);
  };
  for j from 2 to 8 do printdouble(coeff(p, j));
};
print("root cells error 2^", evaluate(log2(worst), 1));

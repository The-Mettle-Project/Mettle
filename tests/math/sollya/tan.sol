// constants for the std/math tan cells: sollya tan.sol
prec = 300;
display = decimal;
// TANGENT_CELLS: tan(k pi / 256 + t) for k = 0 .. 64 and |t| <= pi / 512, widened 2^-20 for the
// reduction's rounding of k; c0 and c1 as pairs, then c2 .. c9; cell 0 is odd with c1 = 1. cells
// 65 .. 127 are cells 63 .. 1 taken at -t, their odd coefficients negated
r = pi / 512 * (1 + 2^-20);
g = tan(x) - x;
p = fpminimax(g, [|3, 5, 7, 9|], [|D...|], [2^-100; r], floating, relative);
e = sup(supnorm(x + p, tan(x), [2^-100; r], relative, 2^-20));
worst = e;
printdouble(0);
printdouble(0);
printdouble(1);
printdouble(0);
for j from 2 to 9 do printdouble(coeff(p, j));
cells = [||];
for k from 1 to 64 do {
  g = tan(k * pi / 256 + x);
  p = fpminimax(g, 9, [|DD, DD, D...|], [-r; r], floating, relative);
  cells = cells :. p;
  e = sup(supnorm(p, g, [-r; r], relative, 2^-20));
  if e > worst then worst = e;
  for j from 0 to 1 do {
    h = round(coeff(p, j), D, RN);
    printdouble(h);
    printdouble(coeff(p, j) - h);
  };
  for j from 2 to 9 do printdouble(coeff(p, j));
};
for k from 63 to 1 by -1 do {
  p = cells[k - 1];
  for j from 0 to 1 do {
    h = round((-1)^j * coeff(p, j), D, RN);
    printdouble(h);
    printdouble((-1)^j * coeff(p, j) - h);
  };
  for j from 2 to 9 do printdouble((-1)^j * coeff(p, j));
};
print("tan cells error 2^", evaluate(log2(worst), 1));
quit;

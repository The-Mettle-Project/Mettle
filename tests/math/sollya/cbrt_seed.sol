// the seed of std/math f32_cbrt: cube root of m in [1, 2] to degree 5, within 2^-19.6
prec = 200;
p = fpminimax(x^(1/3), 5, [|D...|], [1; 2], relative);
print(log2(dirtyinfnorm(p / x^(1/3) - 1, [1; 2])));
print(p);

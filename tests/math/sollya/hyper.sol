// constants for the std/math hyperbolic kernels: sollya hyper.sol
prec = 300;
display = decimal;

// sinh_small: sinh a = a + a^3 / 6 + a^5 r(a^2) for |a| < 0.25
g = (sinh(sqrt(x)) - sqrt(x) - sqrt(x)^3 / 6) / sqrt(x)^5;
r = fpminimax(g, 4, [|D...|], [2^-60; 2^-4], floating, absolute);
for i from 0 to 4 do print("r", i, coeff(r, i));
print("sinh fit 2^", round(log2(dirtyinfnorm((r - g) * x^2, [2^-60; 2^-4])), 12, RN), "of a");

// tanh_small: tanh a = a - a^3 / 3 + a^5 u(a^2) for |a| < 0.125
f = (tanh(sqrt(x)) - sqrt(x) + sqrt(x)^3 / 3) / sqrt(x)^5;
u = fpminimax(f, 5, [|D...|], [2^-60; 2^-6], floating, absolute);
for i from 0 to 5 do print("u", i, coeff(u, i));
print("tanh fit 2^", round(log2(dirtyinfnorm((u - f) * x^2, [2^-60; 2^-6])), 12, RN), "of a");

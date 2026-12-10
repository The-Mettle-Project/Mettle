// constants for the std/math exp kernel: sollya exp.sol
prec = 400;
display = decimal;
interval = [-0.0028; 0.0028];

// e^r = 1 + r + r^2 q(r) on |r| <= ln2/256 plus the reduction's rounding slack
q = fpminimax((exp(x) - 1 - x) / x^2, 4, [|D...|], interval, floating, relative);
print("q error 2^", log2(dirtyinfnorm((1 + x + x^2 * q) / exp(x) - 1, interval)));
for i from 0 to 4 do print("q", i, coeff(q, i));

// ln2 / 128 in parts of 35, 35 and 53 bits, so k times each of the first two is exact
step = log(2) / 128;
step_high = round(step, 35, RN);
step_middle = round(step - step_high, 35, RN);
step_low = round(step - step_high - step_middle, D, RN);
print("step", step_high, step_middle, step_low);
print("128/ln2", round(128 / log(2), D, RN));
ln2_high = round(log(2), D, RN);
print("ln2", ln2_high, round(log(2) - ln2_high, D, RN));

// 2^(j/128) as a pair of doubles, bit patterns
for j from 0 to 127 do {
  high = round(2^(j / 128), D, RN);
  low = round(2^(j / 128) - high, D, RN);
  printdouble(high);
  printdouble(low);
};

// exp_fast_reduced: 1 + r + r^2 p(r) with the taylor terms rounded to doubles, against e^r
fast = 1 + x + x^2 * (1/2 + x * (D(1/6) + x * (D(1/24) + x * (D(1/120) + x * D(1/720)))));
fasterror = dirtyinfnorm((fast - exp(x)) / exp(x), [-0.002708; 0.002708]);
print("fast method error 2^", round(log2(fasterror), 12, RN));

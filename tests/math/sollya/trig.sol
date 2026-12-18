// constants for the std/math sin, cos and tan kernels: sollya trig.sol
prec = 400;
display = decimal;
// |y| <= pi/256 plus slack for the rounded reduction; the errors are even or odd, so the half
// interval away from 0 covers them
interval = [1b-30; 0.0124];
s = x + round(-1/6, D, RN) * x^3 + round(1/120, D, RN) * x^5 + round(-1/5040, D, RN) * x^7;
print("sin error 2^", log2(dirtyinfnorm(s / sin(x) - 1, interval)));
c = 1 - x^2 / 2 + round(1/24, D, RN) * x^4 + round(-1/720, D, RN) * x^6 +
    round(1/40320, D, RN) * x^8;
print("cos error 2^", log2(dirtyinfnorm(c / cos(x) - 1, interval)));
print("terms", round(-1/6, D, RN), round(1/120, D, RN), round(-1/5040, D, RN));
print("terms", round(1/24, D, RN), round(-1/720, D, RN), round(1/40320, D, RN));
// pi / 128 in parts of 46, 46 and 53 bits, so j times each of the first two is exact for |j| <= 64
step = pi / 128;
step_high = round(step, 46, RN);
step_middle = round(step - step_high, 46, RN);
print("step", step_high, step_middle, round(step - step_high - step_middle, D, RN));
print("128/pi", round(128 / pi, D, RN));
// sin(j pi / 128) then cos(j pi / 128) for j in 0..32, each as a pair of doubles, bit patterns
for j from 0 to 32 do {
  v = sin(j * pi / 128);
  high = round(v, D, RN);
  printdouble(high);
  printdouble(round(v - high, D, RN));
  v = cos(j * pi / 128);
  high = round(v, D, RN);
  printdouble(high);
  printdouble(round(v - high, D, RN));
};

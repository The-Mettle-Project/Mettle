# Standards

- POSIX Utility Syntax Guidelines, IEEE Std 1003.1-2017, XBD chapter 12.2.
- GNU long options as in `getopt_long`. Unique prefixes are off by default (`args_set_abbrev`). POSIX order is `args_set_posix`.
- Bash programmable completion, zsh completion system and fish `complete`.
- Integers follow Go's `strconv.ParseInt` with base 0. Floats take the decimal form of IEEE 754-2019 text plus `inf`, `infinity` and `nan`.

`mbuild ref` runs 1500 command lines through args and GNU getopt(1) and compares options, values, operands and errors. It then runs the bash completion script in bash. It needs getopt(1), bash and python3.

# args API

`import "args/args";` brings in every name below. An `Args` is about 60 KB, so keep it global or in `main`.

## Building the spec

Builders add to the current command: the root after `args_init`, then the command made last by `args_cmd` (switch with `args_use`). `s` is a short name such as `'v'` or 0 for none. `l` is the long name without dashes or `""` for none. Option builders return the option index, or -1 when the spec is wrong; `args_parse` then returns `ARGS_E_SPEC`. Variables passed by pointer must be initialised first.

- `args_init(a, name, about)` starts a parser and adds `-h`/`--help`.
- `args_version(a, version)` adds `-V`/`--version` to the root.
- `args_flag(a, &b, s, l, help)` sets a `bool`; `--l=false` also works.
- `args_count(a, &n, s, l, help)` counts repeats into an `int64` (`-vvv` is 3).
- `args_int(a, &n, s, l, def, help)` reads an `int64` in decimal, `0x`, `0o` or `0b`.
- `args_uint(a, &n, s, l, def, help)` reads a `uint64`.
- `args_float(a, &x, s, l, def, help)` reads a `float64`, also `inf` and `nan`.
- `args_str(a, &s, s, l, def, help)` reads a `string` that views into argv.
- `args_choice(a, &i, s, l, names, def, help)` stores an `int32` index into `names`, which you keep alive.
- `args_list(a, buf, cap, &n, s, l, help)` stores each value in `buf[0..cap)`; `n` is how many.
- `args_custom(a, dest, parse, s, l, metavar, help)` calls `parse(text, dest)`, which returns 0 when good.
- `args_pos(a, &s, NAME, help)` adds a required positional.
- `args_pos_opt(a, &s, NAME, def, help)` adds an optional positional.
- `args_rest(a, buf, cap, &n, NAME, help)` takes every remaining positional; it must be last.
- `args_cmd(a, parent, name, help)` adds a subcommand of `parent` (0 is the root), makes it current and returns its id.
- `args_completion_cmd(a)` adds a `completion SHELL` command that `args_run` handles.

### Modifiers

These act on the option, positional or command added last.

- `args_env(a, "NAME")` falls back to `$NAME` when the option is not given.
- `args_required(a)` requires the option or positional.
- `args_global(a)` accepts the option after this command's subcommands too.
- `args_hidden(a)` keeps the option or command out of help and completions.
- `args_metavar(a, "FILE")` sets the value name in help, or a positional's name.
- `args_alias(a, "b bld")` adds other names for the current command.
- `args_about(a, text)` adds a paragraph under the current command's usage line.
- `args_need_sub(a)` requires a subcommand.
- `args_use(a, cmd)` makes `cmd` the current command.

### Settings

- `args_set_abbrev(a, true)` accepts unique prefixes such as `--verb`; off by default.
- `args_set_posix(a, true)` stops reading options at the first positional.
- `args_set_width(a, cols)` sets the help width; 0 uses `$COLUMNS`, else 80.

## Parsing

- `args_run(a) -> int32` parses this process's arguments and prints help, version, completion scripts or errors. It returns -1 to go on, else the exit code.
- `args_parse(a, words) -> int32` parses `words` (no program name) and prints nothing.
- `args_report(a, r) -> int32` prints what a result calls for and returns the same as `args_run`.
- `args_error_text(a) -> string` returns the error message, kept inside `a`.
- `args_seen(a, opt) -> int32` returns how many times the option was on the command line.
- `args_is_set(a, opt) -> bool` is true when the option came from the command line or its environment variable.
- `args_exit_code(r) -> int32` returns 0 for success, help and version, and 2 for errors.

After parsing, `a.cmd` is the chosen command's id (0 for the root). Values come from the command line, then the environment variable, then the default. A repeated option keeps its last value, except lists, which keep all.

### Results

`ARGS_OK`, `ARGS_SHOW_HELP`, `ARGS_SHOW_VERSION`, or an error:

- `ARGS_E_UNKNOWN`: unknown option, with a suggestion when one is close.
- `ARGS_E_NO_VALUE`: an option that needs a value got none.
- `ARGS_E_BAD_VALUE`: the value did not parse.
- `ARGS_E_EXTRA_VALUE`: a flag was given a value, as in `--help=1`.
- `ARGS_E_MISSING`: a required option is missing.
- `ARGS_E_MISSING_POS`: a required positional is missing.
- `ARGS_E_TOO_MANY`: more positionals than the spec holds.
- `ARGS_E_FULL`: a list option ran out of room.
- `ARGS_E_UNKNOWN_CMD`: unknown subcommand, with a suggestion when one is close.
- `ARGS_E_NEED_CMD`: a subcommand is required.
- `ARGS_E_AMBIGUOUS`: a prefix matches several long options.
- `ARGS_E_SPEC`: the spec itself is wrong, for example a name used twice.

## Syntax

- `-abc` is `-a -b -c`. If `-b` takes a value, `-abc` is `-a -b c`.
- `-o=x` is `-o x`.
- A word starting with `-` is never an option's separate value, except `-` and negative numbers. Write `--opt=-x` for such a value.
- `-5` is a positional unless the command has a digit short option.
- `--` ends the options. A lone `-` is a positional.
- The first positional that names a subcommand switches to it. `prog help a b` shows the help for `prog a b`.
- A command's own `-h` or `--help` replaces the built-in one.

## Text output

- `args_help`, `args_usage` and `args_completion` write into a buffer and return the length needed, which is more than `cap` when the text did not fit.
- `args_write_help`, `args_write_usage`, `args_write_version`, `args_write_error` and `args_write_completion` write to an `ArgsOut`, made with `args_out_buf` or with `args_out_stream` (such as `get_stdout()`, then `args_out_flush`).
- `ARGS_BASH`, `ARGS_ZSH` and `ARGS_FISH` name the shells; `args_shell_id("zsh")` maps a name.

## Values on their own

- `args_parse_bool`, `args_parse_int`, `args_parse_uint` and `args_parse_float` return `Result<T, string>`.
- `args_edit_distance` returns the Levenshtein distance for names up to 63 bytes.

## Limits

A parser holds 256 options, 64 positionals and 64 commands (`ARGS_MAX_*` in `src/types.mettle`). `args_run` reads up to 1024 arguments without allocating and allocates once for more.

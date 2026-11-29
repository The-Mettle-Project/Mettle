# API

`import "semver/semver";` brings in everything. Names start with `semver_`, `Semver` or `SEMVER_`.

A parsed version keeps views into the text it came from, so keep that text alive. Ranges from
`semver_npm_parse` keep their own copy of the text; ranges from `semver_cargo_parse` point into
yours. Free every range with `semver_range_free`. Strings returned by `semver_format` are yours.

## Types

```mettle
struct SemverVersion { major: uint64; minor: uint64; patch: uint64; pre: string; build: string; }
struct SemverError { at: int64; why: string; }
struct SemverComparator { op: int32; parts: int32; major: uint64; minor: uint64; patch: uint64; pre: string; }
struct SemverRange { cmps: List<SemverComparator>; ends: List<int64>; style: int32; include_pre: bool; owned: uint8*; }
```

`pre` and `build` hold the text without the leading `-` or `+`, or `""`. `SemverError.at` is a byte
offset in the input. Comparator operators are `SEMVER_EQ`, `SEMVER_GT`, `SEMVER_GE`, `SEMVER_LT`,
`SEMVER_LE`, `SEMVER_TILDE`, `SEMVER_CARET`, `SEMVER_WILD` and `SEMVER_ANY`. Range styles are
`SEMVER_STYLE_NPM` and `SEMVER_STYLE_CARGO`.

A range is sets joined by OR, each set a list of comparators joined by AND. Set `k` holds
comparators `semver_range_set_start(&r, k)` up to `semver_range_set_end(&r, k)`;
`semver_range_sets(&r)` counts sets and `semver_range_cmp(&r, i)` reads one comparator.

## Versions

- `semver_parse(s) -> Result<SemverVersion, SemverError>`: strict SemVer 2.0.0; numbers up to 2^64 - 1.
- `semver_valid(s) -> bool`: `semver_parse` succeeds.
- `semver_parse_loose(s) -> Result<SemverVersion, SemverError>`: node-semver loose mode.
- `semver_coerce(s) -> Option<SemverVersion>`: the first version-like run in any text.
- `semver_new(major, minor, patch) -> SemverVersion`: a release version.
- `semver_format(v) -> string`: `MAJOR.MINOR.PATCH[-PRE][+BUILD]`.
- `semver_format_nobuild(v) -> string`: without build metadata.

## Comparing

- `semver_cmp(a, b) -> int32`: precedence as -1, 0 or 1; build metadata is ignored.
- `semver_cmp_build(a, b) -> int32`: precedence, then build metadata (node-semver `compareBuild`).
- `semver_eq`, `semver_lt`, `semver_gt`, `semver_le`, `semver_ge`: precedence tests.
- `semver_is_pre(v) -> bool`: has a pre-release.
- `semver_cmp_pre(a, b)`, `semver_cmp_idents(a, b)`, `semver_cmp_ident(a, b)`: the parts of precedence, on raw text.
- `semver_sort(list, n)`, `semver_sort_desc(list, n)`: stable sort by `semver_cmp_build`.
- `semver_max(list, n, include_pre) -> int64`: index of the highest version, releases first unless `include_pre`; -1 if empty.

## Bumps

`semver_bump_major`, `semver_bump_minor` and `semver_bump_patch` follow node-semver's `inc` and
drop pre-release and build. A pre-release of the target becomes that release: bumping
`2.0.0-rc.1` major gives `2.0.0`.

## Ranges

- `semver_npm_parse(text, include_pre) -> Result<SemverRange, SemverError>`: npm syntax as node-semver reads it; `include_pre` is `includePrerelease`.
- `semver_cargo_parse(text) -> Result<SemverRange, SemverError>`: Cargo syntax as the semver crate reads it; at most 32 comparators.
- `semver_satisfies(&r, v) -> bool`: `v` is in the range.
- `semver_max_satisfying(&r, list, n) -> int64`: index of the highest match, or -1.
- `semver_min_satisfying(&r, list, n) -> int64`: index of the lowest match, or -1.
- `semver_range_format(&r) -> string`: node-semver's `range.range` for npm, the crate's Display for Cargo.
- `semver_cmp_test(&c, &v) -> bool`: one comparator, without the pre-release rule.
- `semver_npm_satisfies(version, range) -> bool`: both as text; false if either does not parse.
- `semver_cargo_matches(version, req) -> bool`: both as text; false if either does not parse.
- `semver_range_free(&r)`: release a range.

A version with a pre-release only matches a set with a comparator naming a pre-release of the
same `MAJOR.MINOR.PATCH`. `^1.2.3` does not take `1.3.0-beta`; `>=1.3.0-alpha <2` does.
`include_pre` turns the rule off.

## Limits

- Version numbers are 64-bit; larger ones fail with "number too large". npm ranges refuse numbers above 2^53 - 1, as node-semver does.
- npm ranges use node-semver's strict mode. Range intersection, `gtr`, `ltr`, `outside` and pre-release bumps are not provided.

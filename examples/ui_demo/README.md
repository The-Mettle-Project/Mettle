# UI Demo

A Windows viewer for Mettle's documentation. It scans the repository's `docs/`
tree for Markdown files, lists them in a sidebar, and shows the selected file
as wrapped plain text in a read-only control.

## Build and run

Build `bin\mettle.exe` first, then from the repository root:

```bat
examples\ui_demo\build.bat
examples\ui_demo\ui_demo.exe
```

The build uses the internal PE linker with `user32` and `gdi32`. Run it from the
repository root; it finds `docs/` by looking for `docs/LANGUAGE.md`, and also
tries `../docs`, `../../docs` and `<cwd>/docs`.

## What it does

`dir_list_md_files` in `std/dir` scans `docs/` recursively and the sidebar lists
the files in alphabetical order. Selecting one reads it with `fopen` and
`fread` and converts headings, lists, code blocks and rules to plain text. The
window has a banner, a choice of three accent colors, a status bar and a File
menu.

F5 rescans `docs/` and Esc exits. The viewer scrolls with the mouse wheel, the
scroll bar, or the keyboard when it has focus.

## Source

The demo is [`ui_demo.mettle`](ui_demo.mettle). It uses
[`std/dir`](../../stdlib/std/dir.mettle) and the Win32 layer in
[`std/ui`](../../stdlib/std/ui.mettle); both are described in
[`docs/standard-library.md`](../../docs/standard-library.md).

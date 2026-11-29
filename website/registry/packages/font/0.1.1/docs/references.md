# References

- OpenType 1.9.1 (ISO/IEC 14496-22): font file, cmap, metrics, glyf, loca, kern, GSUB, GPOS, GDEF
- Adobe Technical Notes #5176 (CFF) and #5177 (Type 2 charstrings)
- Apple TrueType Reference Manual, "kern"
- RFC 3629 and Unicode chapter 3.9 (UTF-8, U+FFFD)
- Unicode Standard Annexes #14 (line breaking) and #15 (normalization), Unicode 18.0 data
- HarfBuzz (MIT): shaping behaviour, checked glyph for glyph with `tools/compare_harfbuzz.py`
- FreeType: behaviour only, speed reference in `tools/bench_reference.py`
- font-rs and fontdue: signed-area rasteriser
- stb_truetype, stb_rect_pack, fontstash: pixel boxes, skyline atlas packing
- msdfgen (MIT): multi-channel distance fields
- fontTools (MIT): reference for `tools/compare_fonttools.py`

`tests/data/LineBreakTest.txt` and `tests/data/NormalizationTest.txt` are the official Unicode conformance files.
`tests/data/shape_expected.txt` is HarfBuzz output for `tests/data/shape_texts.txt`.

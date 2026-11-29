# References

Specifications Etch follows and the projects its methods come from.

## Standards

| Area | Specification |
|---|---|
| PNG | ISO/IEC 15948:2004, and the W3C PNG Specification (Third Edition, 2025), which also defines APNG (acTL, fcTL, fdAT) |
| zlib and DEFLATE (inside PNG) | RFC 1950 and RFC 1951, implemented by [Press](https://github.com/Lex-Dellimere/Press) |
| JPEG | ITU-T T.81 / ISO/IEC 10918-1 (baseline, extended and progressive Huffman coding) |
| JFIF | ITU-T T.871 / ISO/IEC 10918-5 (YCbCr conversion, APP0) |
| Adobe JPEG color | Adobe Technical Note 5116 (the APP14 "Adobe" segment and its color transform flag) |
| QOI | The QOI Specification, version 1.0 (qoiformat.org) |
| BMP | Microsoft's BITMAPCOREHEADER, BITMAPINFOHEADER, BITMAPV4HEADER and BITMAPV5HEADER documentation |
| TGA | Truevision TGA File Format Specification, version 2.0 |
| GIF | CompuServe GIF89a Specification (1990), and the NETSCAPE2.0 application extension for loop counts |
| Radiance HDR | Greg Ward, "Real Pixels", Graphics Gems II (1991), and the Radiance file format notes (RGBE, run-length scanlines) |
| PNM | The Netpbm format pages for PGM, PPM and PAM |
| sRGB | IEC 61966-2-1:1999 (the transfer curve in ops/color) |
| Gray from color | ITU-R BT.601 luma weights |
| OpenGL formats | The OpenGL 4.6 Core Profile specification (internal formats and pixel transfer) |

## Methods

Rewritten in Mettle; no code was copied.

- libjpeg and libjpeg-turbo (IJG license): the "islow" integer IDCT of `jidctint.c`, the "fancy" chroma upsampling of `jdsample.c`, the color tables of `jdcolor.c`, and quality scaling.
- stb_image and stb_image_write (public domain or MIT): the JPEG Huffman fast lookup, progressive refinement, inverted Adobe CMYK, and the float AAN forward DCT.
- libspng and libpng (BSD-2-Clause, libpng license): chunk policy and the per-row filter choice by smallest sum of absolute differences.
- qoi.h (MIT): the QOI encoder and decoder.
- Pillow and stb_image_resize (MIT-CMU, public domain): separable resizing with per-output weights. Mitchell and Netravali, "Reconstruction Filters in Computer Graphics" (1988), with B = C = 1/3.

## Tests

Expected pixels come from the PngSuite (176 files, 14 broken ones refused), libjpeg-turbo's `djpeg`, ImageMagick, Pillow and ffmpeg. `tools/refs.py` makes the expected hashes and `tools/make_testdata.sh` remakes the files. `mbuild test` also runs round trips for every encoder and a short fuzz run; `mbuild fuzz N` runs N rounds under the safe profile.

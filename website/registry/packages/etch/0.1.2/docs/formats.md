# Formats

| Format | Decodes | Encodes |
|---|---|---|
| PNG | every color type and bit depth (1 to 16), palettes, tRNS, Adam7 | gray, gray+alpha, RGB, RGBA at 8 or 16 bits; per-row filter choice |
| APNG | every frame composed onto the canvas (offsets, both blend modes, all dispose modes) | none |
| JPEG | baseline, extended and progressive Huffman; 8-bit gray, YCbCr, RGB, CMYK, YCCK; any sampling; restarts | baseline, 4:2:0 or 4:4:4, gray |
| QOI | RGB8, RGBA8 | RGB8, RGBA8 |
| BMP | 1 to 32 bits, palettes, bit fields, RLE4, RLE8, OS/2 and V1 to V5 headers | 24-bit RGB, 32-bit with alpha |
| TGA | color-mapped, true-color, gray; raw or RLE; any origin | gray, RGB, RGBA; raw or RLE |
| GIF | GIF87a and GIF89a, transparency, interlacing, disposal, loop count | none |
| Radiance HDR | flat and run-length scanlines, to RGBF | RGBF, run-length |
| PNM | binary PGM, PPM, PAM at 8 or 16 bits | same |

## Behavior

- Every decoder checks the size against the limits before it allocates and returns an error code for broken data.
- PNG: a bad CRC on a needed chunk is `ETCH_E_CHECK`; on an extra chunk it drops the chunk. An unknown needed chunk is `ETCH_E_UNSUPPORTED`. gAMA and sRGB are reported by `etch_png_info` and not applied. A broken APNG falls back to its still image.
- PNG output: tRNS adds alpha, palette images become RGB8 or RGBA8, depths below 8 scale to 8 bits, 16-bit files give 16-bit formats.
- JPEG output is GRAY8 or RGB8 and matches libjpeg-turbo's `djpeg`. EXIF orientation is not applied. Arithmetic coding, 12-bit, lossless and hierarchical JPEG give `ETCH_E_UNSUPPORTED`.
- BMP: 32-bit files whose alpha is all zero are read as opaque.
- GIF: `delay_ms` is the delay as written in the file. Disposal to background clears to transparent.

# Benchmarks

`mbuild bench` times Etch (release build) on 1920x1080 files, then times the C reference libraries on the same files with `tools/refbench.c`. One thread each, best of 5, in megapixels per second. Measured on an AMD Ryzen 7 8845HS, Linux, GCC -O2 for the C libraries.

| Work | Etch | Fastest reference | Others |
|---|---|---|---|
| PNG decode, RGB8 | 59 | 95 libpng | 94 stb_image, 93 libspng |
| PNG decode, RGBA8 | 51 | 81 libspng | |
| PNG encode, level 6 | 3.2 (1523 KiB) | 2.0 libpng (1529 KiB) | |
| JPEG decode, 4:2:0 | 81 | 608 libjpeg-turbo | 268 stb_image |
| JPEG decode, progressive | 53 | 211 libjpeg-turbo | 140 stb_image |
| JPEG encode, quality 90 | 35 (195 KiB) | 636 libjpeg-turbo (199 KiB) | |
| QOI decode | 176 | 235 qoi.h | |
| QOI encode | 103 | 210 qoi.h | |
| BMP decode | 879 | 431 stb_image | |
| TGA decode (RLE) | 193 | 228 stb_image | |
| GIF decode | 136 | 152 stb_image | |

Lanczos resize to a quarter runs at 74 and RGB8 to RGBA8 conversion at 880.

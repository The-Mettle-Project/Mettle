# Formats

## Readers and writers

```mermaid
flowchart LR
  WAV[WAV, RF64] <--> PCM[AudioPcm]
  FLAC <--> PCM
  Vorbis[Ogg Vorbis] --> PCM
  Opus[Ogg Opus] --> PCM
  MP3[MP3, MP2, MP1] --> PCM
```

## WAV

RIFF/WAVE, RF64 and BW64, plain or WAVE_FORMAT_EXTENSIBLE, up to 8 channels. Reads PCM 8 to 32 bits, IEEE float 32 and 64, A-law, mu-law, IMA ADPCM and Microsoft ADPCM; a file cut short plays what is there. Writes PCM and float, with WAVE_FORMAT_EXTENSIBLE for more than 2 channels or a speaker mask, and RF64 past 4 GB.

## FLAC

RFC 9639. Reads every block size, 1 to 8 channels and 4 to 32 bits per sample, with seek tables and MD5 checking; a frame with a bad CRC is skipped. A 32-bit stereo stream with side coding needs a 33-bit side channel and is not read. Ogg FLAC is not read. Writes levels 0 to 8 with libFLAC's settings, the streamable subset, an MD5 and a seek table.

## Ogg

RFC 3533. A page with a bad CRC is skipped. A file with chained streams plays its first stream.

## Vorbis

Vorbis I specification, 1 to 8 channels, output in WAV order. Length and seeking follow the granule positions.

## Opus

RFC 6716 with the RFC 8251 updates, and RFC 7845. CELT, SILK and hybrid modes, frame sizes 2.5 to 60 ms, multistream for channel mapping families 0, 1, 2 and 255, output at 48 kHz float. Pre-skip, output gain and end trimming are applied. SILK output is bit exact with libopus. A lost packet gives shaped noise (CELT) or silence (SILK), unlike the pitch-based concealment of libopus. Channel mapping family 3 is not read.

## MP3

ISO/IEC 11172-3, ISO/IEC 13818-3 and MPEG-2.5; Layers I, II and III. ID3v2, ID3v1 and APEv2 tags are skipped. A Xing, Info or LAME frame gives the exact length by removing encoder delay and padding, as ffmpeg does.

## Devices

PulseAudio (also PipeWire's PulseAudio service) then ALSA on Linux, loaded with dlopen when a device is opened. WASAPI on Windows; that back end compiles and has not been run on Windows.

## Test files

`mbuild testdata` remakes `tests/data` with ffmpeg and the reference encoders through `tools/make_testdata.sh`, and writes ffmpeg's float decodes (`*.f32`, not in git). Every decoder is fuzzed under `mbuild -p safe test`.

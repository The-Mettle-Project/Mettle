# audio API

```mettle
import "audio/audio";
```

Names start with `audio_`, `Audio` or `AUDIO_`. A function that can fail returns `AUDIO_OK` (0) or a negative `AUDIO_E_*` code. Channels are in WAV order: FL FR FC LFE BL BR SL SR.

## Status

- `audio_error_text(rc: int32) -> string` A short English message for a status code.

## AudioPcm

`AudioPcm` holds `data`, `frames`, `channels`, `rate`, `fmt` (`AUDIO_U8`, `AUDIO_S16`, `AUDIO_S24`, `AUDIO_S32`, `AUDIO_F32` or `AUDIO_F64`), `bits` and the speaker `mask` (0 for the usual layout). Samples are interleaved.

- `audio_pcm_alloc(p: AudioPcm*, frames: int64, channels: int32, rate: int32, fmt: int32) -> int32` Allocates zeroed room for `frames` frames.
- `audio_pcm_free(p: AudioPcm*)` Frees the samples.
- `audio_fmt_size(fmt: int32) -> int32` Bytes in one sample of a format, or 0 for an unknown format.
- `audio_pcm_frame_size(p: AudioPcm*) -> int64` Bytes in one frame.
- `audio_default_mask(ch: int32) -> uint32` The usual speaker mask for a channel count.
- `audio_pcm_convert(src: AudioPcm*, fmt: int32, dst: AudioPcm*) -> int32` Copies `src` into another sample format.
- `audio_pcm_channels(src: AudioPcm*, out_ch: int32, dst: AudioPcm*) -> int32` Float copy with another channel count (ITU-R BS.775 downmix).
- `audio_pcm_resample(src: AudioPcm*, rate: int32, quality: int32, dst: AudioPcm*) -> int32` Float copy at another rate, the same length in time, with no delay.

## Loading and saving

- `audio_load_file(path: string, pcm: AudioPcm*) -> int32` Decodes a file of any supported format; WAV and FLAC keep their integer format, the rest give `AUDIO_F32`.
- `audio_load(p: uint8*, n: int64, pcm: AudioPcm*) -> int32` The same from memory.
- `audio_load_for_mixer(path: string, rate: int32, channels: int32, pcm: AudioPcm*) -> int32` Loads a float sound at the mixer's rate and channel count (1 or 2).
- `audio_probe(p: uint8*, n: int64) -> int32` The format of the data: `AUDIO_FMT_WAV`, `_FLAC`, `_VORBIS`, `_OPUS`, `_MP3` or `_NONE`.
- `audio_wav_decode(p: uint8*, n: int64, pcm: AudioPcm*) -> int32` Decodes a WAV file; A-law, mu-law and ADPCM become `AUDIO_S16`.
- `audio_wav_encode(pcm: AudioPcm*, out: AudioBuf*) -> int32` Writes a WAV file; U8, S16, S24 and S32 become PCM, F32 and F64 become float.
- `audio_flac_decode(p: uint8*, n: int64, pcm: AudioPcm*, check: bool) -> int32` Decodes a FLAC stream; `check` compares the MD5 of the samples.
- `audio_flac_encode(pcm: AudioPcm*, level: int32, out: AudioBuf*) -> int32` Writes a FLAC file at level 0 (fastest) to 8 (smallest).
- `audio_file_read(path: string, out: AudioBuf*) -> int32` Appends a file's bytes to `out`; `out->limit` caps the size.
- `audio_file_write(path: string, p: uint8*, n: int64) -> int32` Writes `n` bytes to a file, replacing it.

## AudioBuf

`AudioBuf` is a growable byte buffer with `data`, `len`, `cap` and `limit` (0 means no limit). A zeroed one is empty.

- `audio_buf_free(b: AudioBuf*)` Frees the memory; the limit stays.
- `audio_buf_reserve(b: AudioBuf*, extra: int64) -> int32` Makes room for `extra` more bytes.
- `audio_buf_append(b: AudioBuf*, p: uint8*, n: int64) -> int32` Appends `n` bytes.
- `audio_buf_push(b: AudioBuf*, v: int64) -> int32` Appends one byte.
- `audio_buf_u16le`, `audio_buf_u32le`, `audio_buf_u64le`, `audio_buf_u16be`, `audio_buf_u24be`, `audio_buf_u32be` `(b: AudioBuf*, v: int64) -> int32` Append an integer in that byte order.
- `audio_buf_str(b: AudioBuf*, s: string) -> int32` Appends the bytes of a string.

## AudioStream

`AudioStream` reads any supported format a block at a time. After opening, `s.info` holds `channels`, `rate`, `frames` (-1 when the stream does not say), `fmt`, `bits` and `mask`.

- `audio_stream_open(s: AudioStream*, p: uint8*, n: int64) -> int32` Opens a stream over data in memory, which must outlive the stream.
- `audio_stream_open_file(s: AudioStream*, path: string) -> int32` Reads a file and opens a stream over it.
- `audio_stream_read(s: AudioStream*, out: float32*, frames: int64) -> int64` Reads up to `frames` interleaved float frames; returns 0 at the end or a negative status.
- `audio_stream_seek(s: AudioStream*, frame: int64) -> int32` Moves to a frame, sample exact.
- `audio_stream_tell(s: AudioStream*) -> int64` Frames read so far, or the frame last sought to.
- `audio_stream_close(s: AudioStream*)` Frees the stream.

## Format decoders

Each decoder has the same four calls, with `AudioWav`, `AudioFlac`, `AudioVorbis`, `AudioOpus` or `AudioMp3` as the state `d`.

- `audio_<fmt>_open(d, p: uint8*, n: int64) -> int32` Reads the headers into `d.info`; the data must outlive `d`.
- `audio_<fmt>_next(d) -> int32` Decodes a block into `d.out` (float) or `d.outi` (int32), with `d.out_frames` frames, or returns `AUDIO_END`.
- `audio_<fmt>_seek(d, frame: int64) -> int32` Makes the next block start at `frame`.
- `audio_<fmt>_close(d)` Frees the decoder.

## Mixer

`AudioMixer` plays many sounds at once. Calls from the game thread reach the audio thread through a lock-free queue. A voice handle is an `int64`; a handle of an ended voice does nothing.

- `audio_mixer_init(m: AudioMixer*, rate: int32, channels: int32, voices: int32) -> int32` Sets up a mixer with 1 to 8 channels and room for `voices` sounds.
- `audio_mixer_free(m: AudioMixer*)` Frees the mixer.
- `audio_mixer_play(m: AudioMixer*, pcm: AudioPcm*, gain: float32, pan: float32, looping: bool) -> int64` Plays an `AUDIO_F32` sound of 1 or 2 channels, which must stay alive while it plays; pan is -1 (left) to 1 (right); returns a handle or -1 when every voice is busy.
- `audio_mixer_play_ex(m, pcm, gain, pan, pitch: float32, looping, group: int32, fade_ms: float32) -> int64` Plays with a pitch (1.0 as recorded), a group (0 to 15) and a fade-in.
- `audio_mixer_play_stream(m, fill: fn(rawptr, float32*, int32, int32) -> int32, user: rawptr, gain: float32, group: int32, fade_ms: float32) -> int64` Plays from a fill function `fill(user, out, frames, channels)` called on the audio thread; it returns the frames written, fewer than asked at the end.
- `audio_mixer_stop(m, v: int64, fade_ms: float32) -> bool` Stops a voice, fading out over `fade_ms`.
- `audio_mixer_pause(m, v: int64) -> bool` Pauses a voice.
- `audio_mixer_resume(m, v: int64) -> bool` Resumes a voice.
- `audio_mixer_set_gain(m, v: int64, gain: float32, ms: float32) -> bool` Moves a voice's gain over `ms` milliseconds.
- `audio_mixer_set_pan(m, v: int64, pan: float32, ms: float32) -> bool` Moves a voice's pan over `ms` milliseconds.
- `audio_mixer_set_pitch(m, v: int64, pitch: float32) -> bool` Sets the pitch; 2.0 is an octave up.
- `audio_mixer_set_loop(m, v: int64, looping: bool) -> bool` Turns looping on or off.
- `audio_mixer_seek(m, v: int64, frame: int64) -> bool` Moves a voice to a frame of its sound.
- `audio_mixer_set_group_gain(m, group: int32, gain: float32, ms: float32) -> bool` Moves the gain of a group over `ms`.
- `audio_mixer_set_master(m, gain: float32, ms: float32) -> bool` Moves the gain of everything over `ms`.
- `audio_mixer_set_limiter(m, on: bool)` Soft limiting (true) or hard clipping (false, the default).
- `audio_mixer_playing(m, v: int64) -> bool` True while the voice plays or is paused.
- `audio_mixer_active(m) -> int32` Voices in use.
- `audio_mixer_mix(m, out: float32*, frames: int32)` Fills `out` with interleaved float frames; call it from the audio thread only.

## AudioPlayer

- `audio_player_open(pl: AudioPlayer*, path: string, rate: int32, channels: int32, looping: bool) -> int32` Opens a file for streaming into a mixer of `rate` Hz and `channels`.
- `audio_player_fill(user: rawptr, out: float32*, frames: int32, ch: int32) -> int32` The fill function for `audio_mixer_play_stream`; `user` is the `AudioPlayer`.
- `audio_player_close(pl: AudioPlayer*)` Frees the player.

## Devices

- `audio_device_open(d: AudioDevice*, playback: bool, name: string, rate: int32, channels: int32, period: int32, cb: fn(rawptr, float32*, int32, int32) -> void, user: rawptr) -> int32` Opens a device; name "" is the default, `"hw:0,0"` or `"alsa:NAME"` picks ALSA; `cb(user, buf, frames, channels)` runs on the device thread and must not block.
- `audio_device_open_mixer(d: AudioDevice*, m: AudioMixer*, period: int32) -> int32` Opens the default playback device at the mixer's rate and channels, playing the mixer.
- `audio_device_start(d: AudioDevice*) -> int32` Starts the callbacks.
- `audio_device_stop(d: AudioDevice*)` Stops the callbacks, waiting for the one running.
- `audio_device_status(d: AudioDevice*) -> int32` `AUDIO_OK`, or `AUDIO_E_DEVICE` once the device has failed.
- `audio_device_backend(d: AudioDevice*) -> int32` `AUDIO_DEV_PULSE`, `AUDIO_DEV_ALSA` or `AUDIO_DEV_WASAPI`.
- `audio_device_latency_ms(d: AudioDevice*) -> int32` About how many milliseconds are buffered ahead of the speakers.
- `audio_device_close(d: AudioDevice*)` Stops and closes the device.

## Ring buffer

`AudioRing` is a single-producer, single-consumer ring of float frames.

- `audio_ring_init(q: AudioRing*, ch: int32, frames: int32) -> int32` Makes a ring for at least `frames` frames of `ch` channels.
- `audio_ring_free(q: AudioRing*)` Frees the ring.
- `audio_ring_count(q: AudioRing*) -> int32` Frames that can be read now.
- `audio_ring_space(q: AudioRing*) -> int32` Frames that can be written now.
- `audio_ring_write(q: AudioRing*, src: float32*, n: int32) -> int32` Writes up to `n` frames; returns how many fit.
- `audio_ring_read(q: AudioRing*, dst: float32*, n: int32) -> int32` Reads up to `n` frames; returns how many there were.

## Resampling, mixing and conversion

- `audio_resampler_init(r: AudioResampler*, ch: int32, in_rate: int32, out_rate: int32, quality: int32) -> int32` Sets up a resampler; quality is 0 (fast) to 10 (best).
- `audio_resample(r: AudioResampler*, src: float32*, in_frames: int64, used: int64*, dst: float32*, out_cap: int64) -> int64` Resamples interleaved frames; `*used` gets the input frames taken; returns the output frames made.
- `audio_resampler_latency(r: AudioResampler*) -> int32` Input frames by which the output trails the input.
- `audio_resampler_skip_latency(r: AudioResampler*)` Removes that delay; call right after init.
- `audio_resampler_free(r: AudioResampler*)` Frees the resampler.
- `audio_channel_matrix(in_ch: int32, in_mask: uint32, out_ch: int32, out_mask: uint32, m: float32*) -> int32` Fills `m[out_ch * in_ch]` with the gains that mix `in_ch` channels to `out_ch`; a mask may be 0.
- `audio_mix_channels(src: float32*, in_ch: int32, dst: float32*, out_ch: int32, frames: int64, m: float32*)` Mixes interleaved float frames with that matrix; `src` and `dst` must not overlap.
- `audio_convert_samples(src: uint8*, sfmt: int32, dst: uint8*, dfmt: int32, n: int64)` Converts `n` samples between sample formats.

## Readers and checksums

- `AudioRd` reads bytes in either byte order (`audio_rd_*`); `AudioBits` and `AudioBitsL` read bits most and least significant first (`audio_bits_*`, `audio_bitsl_*`); `AudioBitW` writes bits (`audio_bitw_*`). A read past the end gives zeros and sets a flag.
- `audio_crc8`, `audio_crc16` and `audio_crc32_ogg` `(crc: uint32, p: uint8*, n: int64) -> uint32` The CRCs of FLAC and Ogg.
- `audio_md5_init`, `audio_md5_add`, `audio_md5_end` MD5 of a byte stream (`AudioMd5`).
- `AudioOgg` reads Ogg pages and packets (`audio_ogg_*`).

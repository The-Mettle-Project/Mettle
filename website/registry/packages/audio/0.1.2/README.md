# audio

Sound in pure Mettle: WAV, FLAC, Ogg Vorbis, Ogg Opus and MP3 decoders, WAV and FLAC encoders, resampling, a game mixer, and playback and capture devices on Linux and Windows.

```bash
mbuild get audio
```

```mettle
import "std/io";
import "audio/audio";

fn main() -> int32 {
  var pcm: AudioPcm;
  var rc: int32 = audio_load_file("in.wav", &pcm);
  if (rc != AUDIO_OK) { println("{audio_error_text(rc)}"); return 1; }
  println("{pcm.frames} frames, {pcm.channels} channels, {pcm.rate} Hz");
  var out: AudioBuf;
  audio_flac_encode(&pcm, 5, &out);
  audio_file_write("out.flac", out.data, out.len);
  audio_buf_free(&out);
  audio_pcm_free(&pcm);
  return 0;
}
```

The API is in [docs/api.md](docs/api.md) and the supported formats in [docs/formats.md](docs/formats.md).

## License

Apache-2.0. See [LICENSE](LICENSE).

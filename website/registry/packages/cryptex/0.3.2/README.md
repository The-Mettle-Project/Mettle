# Cryptex

Misuse-resistant crypto for Mettle, written in pure Mettle: hashes, MACs, Argon2id, AEAD ciphers,
X25519, Ed25519, P-256, P-384, RSA signatures, TOTP, signed values and tokens. It needs no C and no
shared libraries, and every function is safe on any thread. It has not been audited.

## Install

In your `mbuild.mettle`:

```mettle
fn deps() {
  mb_dep_path("cryptex", "../cryptex");
}
```

Then `import "cryptex/cryptex";`.

## Example

```mettle
import "cryptex/cryptex";

fn main() -> int32 {
  var k: CrKey32;
  if (cr_aead_keygen(&k) != CR_OK) { return 1; }
  defer cr_wipe(&k.b[0], 32);
  var msg: string = "hello";
  var box: uint8[64];
  var blen: int64 = 0;
  if (cr_seal(&box[0], 64, &blen, msg.chars, (int64)msg.length, 0, 0, &k) != CR_OK) { return 1; }

  var out: uint8[64];
  var olen: int64 = 0;
  if (cr_open(&out[0], 64, &olen, &box[0], blen, 0, 0, &k) != CR_OK) { return 1; }
  return 0;
}
```

Functions return `CR_OK` or a negative `CR_E_*` code. The caller owns every buffer and wipes secrets
with `cr_wipe`.

## Reference

- [docs/API.md](docs/API.md): every public function
- [docs/references.md](docs/references.md): standards and ported code

## License

Apache License 2.0. See [LICENSE](LICENSE). Some code is ported from BearSSL (MIT), Monocypher
(BSD-2-Clause) and OpenSSL (Apache-2.0); see [NOTICE](NOTICE).

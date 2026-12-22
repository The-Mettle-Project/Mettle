# Cryptex API

Generated from the `///` contracts in `src/`. Do not edit by hand.

Pure Mettle: no C, no shared state. Every function is safe on any thread.

Primitives: [core/status](#corestatus), [core/types](#coretypes), [core/util](#coreutil), [core/encode](#coreencode), [hash/hash](#hashhash), [hash/legacy](#hashlegacy), [mac/mac](#macmac), [mac/kdf](#mackdf), [password/pwhash](#passwordpwhash), [cipher/aead](#cipheraead), [cipher/gcm](#ciphergcm), [ecc/kx](#ecckx), [ecc/sign](#eccsign), [ecc/p256](#eccp256), [ecc/p384](#eccp384), [ecc/ecdsa](#eccecdsa), [rsa/rsa](#rsarsa).
Recipes: [recipes/signed](#recipessigned), [recipes/token](#recipestoken), [recipes/seal](#recipesseal), [recipes/totp](#recipestotp).

## core/status

status codes shared by every crypto module.

### CR_OK

```mettle
export const CR_OK: int32 = 0;
```

the operation succeeded.


### CR_E_INIT

```mettle
export const CR_E_INIT: int32 = -1;
```

never returned.


### CR_E_ARG

```mettle
export const CR_E_ARG: int32 = -2;
```

an argument is invalid (null pointer with a non-zero length, negative length, length outside the primitive's allowed range).


### CR_E_SPACE

```mettle
export const CR_E_SPACE: int32 = -3;
```

the caller's output buffer is too small. nothing is written.


### CR_E_VERIFY

```mettle
export const CR_E_VERIFY: int32 = -4;
```

authentication failed (AEAD tag mismatch). the output is wiped.


### CR_E_DECODE

```mettle
export const CR_E_DECODE: int32 = -5;
```

hex or base64url input is malformed or non-canonical.


### CR_E_INTERNAL

```mettle
export const CR_E_INTERNAL: int32 = -6;
```

an internal failure that is not the caller's fault (the kernel random source failed, or memory for Argon2id could not be mapped).


### CR_E_KEY

```mettle
export const CR_E_KEY: int32 = -7;
```

a public key is unusable (X25519 result is all zero, i.e. the peer sent a low-order point). outputs are wiped.


### CR_E_EXPIRED

```mettle
export const CR_E_EXPIRED: int32 = -8;
```

a signed value is authentic but its expiry time has passed (cr_signed_verify_until). the value is not released.


### cr_status_name

```mettle
export fn cr_status_name(code: int32) -> string
```

names a status code for logs.

- **returns:** a static string such as "CR_E_ARG", or "CR_E_UNKNOWN", never free it

## core/types

fixed-size value types: one field b of raw bytes, addressed as &v.b[0]. callers wipe secret types with cr_wipe.

### CrKey32

```mettle
export struct CrKey32 {
  b: uint8[32];
}
```

a 32-byte symmetric secret key for XChaCha20-Poly1305 and the cr_kx_* session keys. secret, wipe with cr_wipe(&k.b[0], 32) when done.


### CrNonce24

```mettle
export struct CrNonce24 {
  b: uint8[24];
}
```

a 24-byte XChaCha20-Poly1305 nonce. safe to generate at random per message.


### CrNonce12

```mettle
export struct CrNonce12 {
  b: uint8[12];
}
```

a 12-byte IETF ChaCha20-Poly1305 nonce (RFC 8439). never reuse a key and nonce pair. for random nonces use CrNonce24.


### CrSha256

```mettle
export struct CrSha256 {
  b: uint8[32];
}
```

a SHA-256 digest.


### CrSha384

```mettle
export struct CrSha384 {
  b: uint8[48];
}
```

a SHA-384 digest.


### CrSha512

```mettle
export struct CrSha512 {
  b: uint8[64];
}
```

a SHA-512 digest.


### CrHmacSha256

```mettle
export struct CrHmacSha256 {
  b: uint8[32];
}
```

an HMAC-SHA256 tag.


### CrHmacSha384

```mettle
export struct CrHmacSha384 {
  b: uint8[48];
}
```

an HMAC-SHA384 tag.


### CrHmacSha512

```mettle
export struct CrHmacSha512 {
  b: uint8[64];
}
```

an HMAC-SHA512 tag.


### CrX25519Public

```mettle
export struct CrX25519Public {
  b: uint8[32];
}
```

an X25519 (Curve25519 Diffie-Hellman) public key, also the key type of cr_kx_*.


### CrX25519Secret

```mettle
export struct CrX25519Secret {
  b: uint8[32];
}
```

an X25519 secret scalar, also the key type of cr_kx_*. secret, wipe with cr_wipe(&sk.b[0], 32) when done.


### CrX25519Shared

```mettle
export struct CrX25519Shared {
  b: uint8[32];
}
```

a raw X25519 shared point, hash it with both public keys or use cr_kx_*. secret, wipe with cr_wipe(&s.b[0], 32) when done.


### CrEd25519Public

```mettle
export struct CrEd25519Public {
  b: uint8[32];
}
```

an Ed25519 public (verification) key.


### CrEd25519Secret

```mettle
export struct CrEd25519Secret {
  b: uint8[64];
}
```

an Ed25519 secret key, the 32-byte seed then the 32-byte public key (RFC 8032). secret, wipe with cr_wipe(&sk.b[0], 64) when done.


### CrSeed32

```mettle
export struct CrSeed32 {
  b: uint8[32];
}
```

a 32-byte seed for cr_ed25519_seed_keypair, equal to the RFC 8032 private key. secret, wipe with cr_wipe(&s.b[0], 32) when done.


### CrEd25519Sig

```mettle
export struct CrEd25519Sig {
  b: uint8[64];
}
```

a detached Ed25519 signature.


### CrPwHash

```mettle
export struct CrPwHash {
  b: uint8[128];
}
```

an Argon2id password hash as a nul-terminated PHC string with salt and costs. store cr_pwhash_text(&h), not secret but sensitive: it allows offline guessing.


## core/util

initialization, randomness, constant-time comparison and wiping, every function is thread safe.

### cr_init

```mettle
export fn cr_init() -> int32
```

does nothing and returns CR_OK, kept for compatibility.


### cr_random_bytes

```mettle
export fn cr_random_bytes(buf: uint8*, n: int64) -> int32
```

fills buf with n secure random bytes from getrandom(2).

- **returns:** CR_OK, CR_E_ARG for a null buf with n > 0 or n < 0, CR_E_INTERNAL if getrandom fails

### cr_random_u32_below

```mettle
export fn cr_random_u32_below(n: uint32, out: uint32*) -> int32
```

picks a uniform random integer in [0, n) without modulo bias.

- **returns:** CR_OK, CR_E_ARG if n == 0 or out is null, CR_E_INTERNAL if getrandom fails

### cr_equal

```mettle
export fn cr_equal(a: uint8*, b: uint8*, n: int64) -> bool
```

compares n bytes in constant time (the time depends on n only), use it for secrets and tags.

- **returns:** true if all n bytes are equal, false otherwise and for invalid arguments

### cr_wipe

```mettle
export fn cr_wipe(buf: uint8*, n: int64) -> int32
```

overwrites n bytes with zeros using volatile stores, call it on every secret, also on errors.

- **returns:** CR_OK, CR_E_ARG for a null buf with n > 0 or n < 0

### cr_is_zero

```mettle
export fn cr_is_zero(buf: uint8*, n: int64) -> bool
```

checks in constant time (the time depends on n only) whether all n bytes are zero.

- **returns:** true if all n bytes are zero (also for n == 0), false on any other input

## core/encode

hex and base64url (RFC 4648 section 5, no padding) encoders and strict decoders. they are constant time in the data.

### cr_hex_encoded_cap

```mettle
export fn cr_hex_encoded_cap(n: int64) -> int64
```

capacity cr_hex_encode needs for n bytes: 2n + 1 (the nul). returns -1 for a negative or very large n.


### cr_base64url_encoded_cap

```mettle
export fn cr_base64url_encoded_cap(n: int64) -> int64
```

capacity cr_base64url_encode needs for n bytes, nul included: (4n + 2) / 3 + 1. returns -1 for a negative or very large n.


### cr_hex_encode

```mettle
export fn cr_hex_encode(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  bin: uint8*,
  n: int64
) -> int32
```

encodes n bytes as lowercase hex plus a nul, *out_len excludes the nul and is 0 on error.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if out_cap is too small

### cr_hex_decode

```mettle
export fn cr_hex_decode(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  text: uint8*,
  n: int64
) -> int32
```

decodes hex of either case strictly: an even number of digits, no whitespace or trailing nul.

- **returns:** CR_OK with *out_len = n / 2, CR_E_DECODE, CR_E_SPACE, CR_E_ARG, on error out is wiped

### cr_base64url_encode

```mettle
export fn cr_base64url_encode(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  bin: uint8*,
  n: int64
) -> int32
```

encodes n bytes as unpadded base64url plus a nul, *out_len excludes the nul and is 0 on error.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if out_cap is too small

### cr_base64url_decode

```mettle
export fn cr_base64url_decode(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  text: uint8*,
  n: int64
) -> int32
```

decodes unpadded base64url strictly: no '=' padding, no length 4k+1, zero trailing bits.

- **returns:** CR_OK with *out_len set, CR_E_DECODE, CR_E_SPACE, CR_E_ARG, out is wiped on error

## hash/hash

SHA-256, SHA-384, SHA-512 (FIPS 180-4) and BLAKE2b (RFC 7693), one-shot and streaming.

### CR_BLAKE2B_MIN

```mettle
export const CR_BLAKE2B_MIN: int64 = 16;
```

smallest BLAKE2b output length cr_blake2b accepts.


### CR_BLAKE2B_MAX

```mettle
export const CR_BLAKE2B_MAX: int64 = 64;
```

largest BLAKE2b output and key length (the RFC 7693 maximum).


### CR_BLAKE2B_KEY_MIN

```mettle
export const CR_BLAKE2B_KEY_MIN: int64 = 16;
```

smallest non-empty BLAKE2b key.


### cr_sha256

```mettle
export fn cr_sha256(out: CrSha256*, msg: uint8*, n: int64) -> int32
```

computes SHA-256 of n bytes (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null out, null msg with n > 0, n < 0), out is not written on error

### cr_sha384

```mettle
export fn cr_sha384(out: CrSha384*, msg: uint8*, n: int64) -> int32
```

computes SHA-384 of n bytes (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null out, null msg with n > 0, n < 0), out is not written on error

### cr_sha512

```mettle
export fn cr_sha512(out: CrSha512*, msg: uint8*, n: int64) -> int32
```

computes SHA-512 of n bytes (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null out, null msg with n > 0, n < 0), out is not written on error

### cr_blake2b

```mettle
export fn cr_blake2b(
  out: uint8*,
  outlen: int64,
  msg: uint8*,
  n: int64,
  key: uint8*,
  keylen: int64
) -> int32
```

computes BLAKE2b (RFC 7693), optionally keyed, with an output length of 16 to 64 bytes.

- **returns:** CR_OK, CR_E_ARG for a bad length or a null pointer with a length, out is kept on error

### CrSha256State

```mettle
export struct CrSha256State {
  s: CrxSha256;
}
```

streaming SHA-256 state. treat as opaque, the caller provides the memory. _final wipes it, to abandon a hash early use cr_wipe((uint8*)st, (int64)sizeof(CrSha256State)).


### CrSha384State

```mettle
export struct CrSha384State {
  s: CrxSha384;
}
```

streaming SHA-384 state. treat as opaque, the caller provides the memory. _final wipes it, to abandon a hash early use cr_wipe((uint8*)st, (int64)sizeof(CrSha384State)).


### CrSha512State

```mettle
export struct CrSha512State {
  s: CrxSha512;
}
```

streaming SHA-512 state. treat as opaque, the caller provides the memory. _final wipes it, to abandon a hash early use cr_wipe((uint8*)st, (int64)sizeof(CrSha512State)).


### CrBlake2bState

```mettle
export struct CrBlake2bState {
  s: CrxBlake2b;
}
```

streaming BLAKE2b state, opaque, in caller memory, a keyed state holds the key. _final wipes it, to abandon a hash early call cr_wipe((uint8*)st, (int64)sizeof(CrBlake2bState)).


### cr_sha256_init

```mettle
export fn cr_sha256_init(st: CrSha256State*) -> int32
```

starts a streaming SHA-256 hash (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null st)

### cr_sha256_update

```mettle
export fn cr_sha256_update(st: CrSha256State*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming SHA-256 hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_sha256_final

```mettle
export fn cr_sha256_final(st: CrSha256State*, out: CrSha256*) -> int32
```

finishes a streaming SHA-256 hash and writes the digest, always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null st or out, a null out still wipes the state)

### cr_sha384_init

```mettle
export fn cr_sha384_init(st: CrSha384State*) -> int32
```

starts a streaming SHA-384 hash (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null st)

### cr_sha384_update

```mettle
export fn cr_sha384_update(st: CrSha384State*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming SHA-384 hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_sha384_final

```mettle
export fn cr_sha384_final(st: CrSha384State*, out: CrSha384*) -> int32
```

finishes a streaming SHA-384 hash and writes the digest, always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null st or out, a null out still wipes the state)

### cr_sha512_init

```mettle
export fn cr_sha512_init(st: CrSha512State*) -> int32
```

starts a streaming SHA-512 hash (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null st)

### cr_sha512_update

```mettle
export fn cr_sha512_update(st: CrSha512State*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming SHA-512 hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_sha512_final

```mettle
export fn cr_sha512_final(st: CrSha512State*, out: CrSha512*) -> int32
```

finishes a streaming SHA-512 hash and writes the digest, always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null st or out, a null out still wipes the state)

### cr_blake2b_init

```mettle
export fn cr_blake2b_init(st: CrBlake2bState*, outlen: int64, key: uint8*, keylen: int64) -> int32
```

starts a streaming BLAKE2b hash (RFC 7693), optionally keyed, the caller wipes its key copy.

- **returns:** CR_OK, CR_E_ARG (bad length or null), on error st is wiped so a later _final fails too

### cr_blake2b_update

```mettle
export fn cr_blake2b_update(st: CrBlake2bState*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming BLAKE2b hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_blake2b_final

```mettle
export fn cr_blake2b_final(st: CrBlake2bState*, out: uint8*, outlen: int64) -> int32
```

finishes a streaming BLAKE2b hash and writes the digest. always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null or outlen differs from init), st is wiped and out is not written

### CR_HASH_SHA256

```mettle
export const CR_HASH_SHA256: int32 = 1;
```

hash choice SHA-256 for ECDSA and RSA functions.


### CR_HASH_SHA384

```mettle
export const CR_HASH_SHA384: int32 = 2;
```

hash choice SHA-384 for ECDSA and RSA functions.


### CR_HASH_SHA512

```mettle
export const CR_HASH_SHA512: int32 = 3;
```

hash choice SHA-512 for ECDSA and RSA functions.


## hash/legacy

legacy hashes MD5 and SHA-1, one-shot and streaming. not for security: use them only where a standard requires them, such as RFC 9562 UUIDs.

### CrMd5

```mettle
export struct CrMd5 {
  b: uint8[16];
}
```

an MD5 digest (16 bytes). not for security.


### CrMd5State

```mettle
export struct CrMd5State {
  s: CrxMd5;
}
```

streaming MD5 state. treat as opaque, the caller provides the memory. _final wipes it, to abandon a hash early use cr_wipe((uint8*)st, (int64)sizeof(CrMd5State)).


### cr_md5

```mettle
export fn cr_md5(out: CrMd5*, msg: uint8*, n: int64) -> int32
```

computes MD5 of n bytes (RFC 1321).

- **returns:** CR_OK, CR_E_ARG (null out, null msg with n > 0, n < 0), out is not written on error

### cr_md5_init

```mettle
export fn cr_md5_init(st: CrMd5State*) -> int32
```

starts a streaming MD5 hash (RFC 1321).

- **returns:** CR_OK, CR_E_ARG (null st)

### cr_md5_update

```mettle
export fn cr_md5_update(st: CrMd5State*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming MD5 hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_md5_final

```mettle
export fn cr_md5_final(st: CrMd5State*, out: CrMd5*) -> int32
```

finishes a streaming MD5 hash and writes the digest, always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null st or out, a null out still wipes the state)

### CrSha1

```mettle
export struct CrSha1 {
  b: uint8[20];
}
```

an SHA-1 digest (20 bytes). not for security.


### CrSha1State

```mettle
export struct CrSha1State {
  s: CrxSha1;
}
```

streaming SHA-1 state. treat as opaque, the caller provides the memory. _final wipes it, to abandon a hash early use cr_wipe((uint8*)st, (int64)sizeof(CrSha1State)).


### cr_sha1

```mettle
export fn cr_sha1(out: CrSha1*, msg: uint8*, n: int64) -> int32
```

computes SHA-1 of n bytes (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null out, null msg with n > 0, n < 0), out is not written on error

### cr_sha1_init

```mettle
export fn cr_sha1_init(st: CrSha1State*) -> int32
```

starts a streaming SHA-1 hash (FIPS 180-4).

- **returns:** CR_OK, CR_E_ARG (null st)

### cr_sha1_update

```mettle
export fn cr_sha1_update(st: CrSha1State*, msg: uint8*, n: int64) -> int32
```

feeds n bytes into a streaming SHA-1 hash.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0), the state is unchanged on error

### cr_sha1_final

```mettle
export fn cr_sha1_final(st: CrSha1State*, out: CrSha1*) -> int32
```

finishes a streaming SHA-1 hash and writes the digest, always wipes st, also on error.

- **returns:** CR_OK, CR_E_ARG (null st or out, a null out still wipes the state)

## mac/mac

HMAC-SHA256, HMAC-SHA384 and HMAC-SHA512 (RFC 2104, FIPS 198-1), verification is constant time.

### CrHmacSha256State

```mettle
export struct CrHmacSha256State {
  st: uint64[32];
}
```

incremental HMAC-SHA256 state in caller memory (256 bytes), one per use. secret, _final wipes it, to abandon it call cr_wipe(cr_hmac_sha256_state_bytes(&st), 256).


### cr_hmac_sha256_state_bytes

```mettle
export fn cr_hmac_sha256_state_bytes(st: CrHmacSha256State*) -> uint8*
```

gives the address of a state's storage, for cr_wipe.

- **returns:** a pointer to its 256 bytes, or 0 if st is 0

### cr_hmac_sha256_init

```mettle
export fn cr_hmac_sha256_init(st: CrHmacSha256State*, key: uint8*, keylen: int64) -> int32
```

starts an HMAC-SHA256 computation (RFC 2104) with a key of any length, you may wipe the key at once. returns: CR_OK, CR_E_ARG (null st, null key with keylen > 0, keylen < 0)


### cr_hmac_sha256_update

```mettle
export fn cr_hmac_sha256_update(st: CrHmacSha256State*, msg: uint8*, n: int64) -> int32
```

feeds n more message bytes into an HMAC-SHA256 computation.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0)

### cr_hmac_sha256_final

```mettle
export fn cr_hmac_sha256_final(st: CrHmacSha256State*, out: CrHmacSha256*) -> int32
```

finishes an HMAC-SHA256 computation, writes the tag and wipes the state.

- **returns:** CR_OK, CR_E_ARG (null st or out)

### cr_hmac_sha256

```mettle
export fn cr_hmac_sha256(
  out: CrHmacSha256*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> int32
```

computes HMAC-SHA256(key, msg) in one call, for a key of any length.

- **returns:** CR_OK, CR_E_ARG (out is left zeroed)

### cr_hmac_sha256_verify

```mettle
export fn cr_hmac_sha256_verify(
  tag: CrHmacSha256*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> bool
```

checks an HMAC-SHA256 tag in constant time: recomputes the tag and compares with cr_equal.

- **returns:** true only if the tag is valid, false for a wrong tag and for every error

### CrHmacSha384State

```mettle
export struct CrHmacSha384State {
  st: uint64[64];
}
```

incremental HMAC-SHA384 state in caller memory (512 bytes), one per use. secret, _final wipes it, to abandon it call cr_wipe(cr_hmac_sha384_state_bytes(&st), 512).


### cr_hmac_sha384_state_bytes

```mettle
export fn cr_hmac_sha384_state_bytes(st: CrHmacSha384State*) -> uint8*
```

gives the address of a state's storage, for cr_wipe.

- **returns:** a pointer to its 512 bytes, or 0 if st is 0

### cr_hmac_sha384_init

```mettle
export fn cr_hmac_sha384_init(st: CrHmacSha384State*, key: uint8*, keylen: int64) -> int32
```

starts an HMAC-SHA384 computation (RFC 2104) with a key of any length, you may wipe the key at once. returns: CR_OK, CR_E_ARG (null st, null key with keylen > 0, keylen < 0)


### cr_hmac_sha384_update

```mettle
export fn cr_hmac_sha384_update(st: CrHmacSha384State*, msg: uint8*, n: int64) -> int32
```

feeds n more message bytes into an HMAC-SHA384 computation.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0)

### cr_hmac_sha384_final

```mettle
export fn cr_hmac_sha384_final(st: CrHmacSha384State*, out: CrHmacSha384*) -> int32
```

finishes an HMAC-SHA384 computation, writes the tag and wipes the state.

- **returns:** CR_OK, CR_E_ARG (null st or out)

### cr_hmac_sha384

```mettle
export fn cr_hmac_sha384(
  out: CrHmacSha384*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> int32
```

computes HMAC-SHA384(key, msg) in one call, for a key of any length.

- **returns:** CR_OK, CR_E_ARG (out is left zeroed)

### cr_hmac_sha384_verify

```mettle
export fn cr_hmac_sha384_verify(
  tag: CrHmacSha384*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> bool
```

checks an HMAC-SHA384 tag in constant time: recomputes the tag and compares with cr_equal.

- **returns:** true only if the tag is valid, false for a wrong tag and for every error

### CrHmacSha512State

```mettle
export struct CrHmacSha512State {
  st: uint64[64];
}
```

incremental HMAC-SHA512 state in caller memory (512 bytes), one per use. secret, _final wipes it, to abandon it call cr_wipe(cr_hmac_sha512_state_bytes(&st), 512).


### cr_hmac_sha512_state_bytes

```mettle
export fn cr_hmac_sha512_state_bytes(st: CrHmacSha512State*) -> uint8*
```

gives the address of a state's storage, for cr_wipe.

- **returns:** a pointer to its 512 bytes, or 0 if st is 0

### cr_hmac_sha512_init

```mettle
export fn cr_hmac_sha512_init(st: CrHmacSha512State*, key: uint8*, keylen: int64) -> int32
```

starts an HMAC-SHA512 computation (RFC 2104) with a key of any length, you may wipe the key at once. returns: CR_OK, CR_E_ARG (null st, null key with keylen > 0, keylen < 0)


### cr_hmac_sha512_update

```mettle
export fn cr_hmac_sha512_update(st: CrHmacSha512State*, msg: uint8*, n: int64) -> int32
```

feeds n more message bytes into an HMAC-SHA512 computation.

- **returns:** CR_OK, CR_E_ARG (null st, null msg with n > 0, n < 0)

### cr_hmac_sha512_final

```mettle
export fn cr_hmac_sha512_final(st: CrHmacSha512State*, out: CrHmacSha512*) -> int32
```

finishes an HMAC-SHA512 computation, writes the tag and wipes the state.

- **returns:** CR_OK, CR_E_ARG (null st or out)

### cr_hmac_sha512

```mettle
export fn cr_hmac_sha512(
  out: CrHmacSha512*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> int32
```

computes HMAC-SHA512(key, msg) in one call, for a key of any length.

- **returns:** CR_OK, CR_E_ARG (out is left zeroed)

### cr_hmac_sha512_verify

```mettle
export fn cr_hmac_sha512_verify(
  tag: CrHmacSha512*,
  key: uint8*,
  keylen: int64,
  msg: uint8*,
  n: int64
) -> bool
```

checks an HMAC-SHA512 tag in constant time: recomputes the tag and compares with cr_equal.

- **returns:** true only if the tag is valid, false for a wrong tag and for every error

## mac/kdf

HKDF with HMAC-SHA256 and HMAC-SHA384 (RFC 5869), loop bounds depend only on public lengths.

### CR_HKDF_SHA256_PRK_BYTES

```mettle
export const CR_HKDF_SHA256_PRK_BYTES: int64 = 32;
```

size of a pseudorandom key made by cr_hkdf_sha256_extract (the HMAC-SHA256 output size).


### CR_HKDF_SHA256_MAX

```mettle
export const CR_HKDF_SHA256_MAX: int64 = 8160;
```

largest output of cr_hkdf_sha256_expand and cr_hkdf_sha256: 255 * 32 bytes (RFC 5869 2.3).


### cr_hkdf_sha256_extract

```mettle
export fn cr_hkdf_sha256_extract(
  prk: uint8*,
  salt: uint8*,
  saltlen: int64,
  ikm: uint8*,
  ikmlen: int64
) -> int32
```

HKDF-Extract (RFC 5869 section 2.2): prk = HMAC-SHA256(salt, ikm), an empty salt acts as zeros.

- **returns:** CR_OK, CR_E_ARG (null pointer with a non-zero length, negative length), prk is secret

### cr_hkdf_sha256_expand

```mettle
export fn cr_hkdf_sha256_expand(
  out: uint8*,
  outlen: int64,
  prk: uint8*,
  prklen: int64,
  info: uint8*,
  infolen: int64
) -> int32
```

HKDF-Expand (RFC 5869 section 2.3): expands a pseudorandom key into outlen bytes, out is secret.

- **returns:** CR_OK, CR_E_ARG (null pointer, outlen outside 1..8160, prklen < 32, bad infolen)

### cr_hkdf_sha256

```mettle
export fn cr_hkdf_sha256(
  out: uint8*,
  outlen: int64,
  salt: uint8*,
  saltlen: int64,
  ikm: uint8*,
  ikmlen: int64,
  info: uint8*,
  infolen: int64
) -> int32
```

HKDF-SHA256 in one call (RFC 5869): extract with salt and ikm, then expand with info.

- **returns:** CR_OK, CR_E_ARG (as extract and expand), out is secret and wiped on error

### CR_HKDF_SHA384_PRK_BYTES

```mettle
export const CR_HKDF_SHA384_PRK_BYTES: int64 = 48;
```

size of a pseudorandom key made by cr_hkdf_sha384_extract (the HMAC-SHA384 output size).


### CR_HKDF_SHA384_MAX

```mettle
export const CR_HKDF_SHA384_MAX: int64 = 12240;
```

largest output of cr_hkdf_sha384_expand and cr_hkdf_sha384: 255 * 48 bytes (RFC 5869 2.3).


### cr_hkdf_sha384_extract

```mettle
export fn cr_hkdf_sha384_extract(
  prk: uint8*,
  salt: uint8*,
  saltlen: int64,
  ikm: uint8*,
  ikmlen: int64
) -> int32
```

HKDF-Extract (RFC 5869 section 2.2): prk = HMAC-SHA384(salt, ikm), an empty salt acts as zeros.

- **returns:** CR_OK, CR_E_ARG (null pointer with a non-zero length, negative length), prk is secret

### cr_hkdf_sha384_expand

```mettle
export fn cr_hkdf_sha384_expand(
  out: uint8*,
  outlen: int64,
  prk: uint8*,
  prklen: int64,
  info: uint8*,
  infolen: int64
) -> int32
```

HKDF-Expand (RFC 5869 section 2.3): expands a pseudorandom key into outlen bytes, out is secret.

- **returns:** CR_OK, CR_E_ARG (null pointer, outlen outside 1..12240, prklen < 48, bad infolen)

### cr_hkdf_sha384

```mettle
export fn cr_hkdf_sha384(
  out: uint8*,
  outlen: int64,
  salt: uint8*,
  saltlen: int64,
  ikm: uint8*,
  ikmlen: int64,
  info: uint8*,
  infolen: int64
) -> int32
```

HKDF-SHA384 in one call (RFC 5869): extract with salt and ikm, then expand with info.

- **returns:** CR_OK, CR_E_ARG (as extract and expand), out is secret and wiped on error

## password/pwhash

Argon2id (RFC 9106) password hashes as $argon2id$v=19$m=<m>,t=<t>,p=1$<salt b64>$<hash b64>, at most 127 bytes.

### CR_PW_INTERACTIVE

```mettle
export const CR_PW_INTERACTIVE: int32 = 1;
```

preset for online logins: Argon2id t=2, m=64 MiB.


### CR_PW_MODERATE

```mettle
export const CR_PW_MODERATE: int32 = 2;
```

preset with a higher margin: Argon2id t=3, m=256 MiB.


### CR_PW_SENSITIVE

```mettle
export const CR_PW_SENSITIVE: int32 = 3;
```

preset for rarely used high-value secrets: Argon2id t=4, m=1 GiB, several seconds per hash, never for servers that hash on request.


### cr_pwhash_preset_limits

```mettle
export fn cr_pwhash_preset_limits(preset: int32, ops: uint64*, mem: uint64*) -> int32
```

reads the passes and memory in bytes of a preset CR_E_ARG for an unknown preset or null pointer.


### cr_pwhash_str

```mettle
export fn cr_pwhash_str(out: CrPwHash*, pw: uint8*, n: int64, preset: int32) -> int32
```

hashes a password with Argon2id and a fresh random salt, the caller wipes the password.

- **returns:** CR_OK, CR_E_ARG (null out, bad n or preset), CR_E_INTERNAL, out is zero on error

### cr_pwhash_verify

```mettle
export fn cr_pwhash_verify(h: CrPwHash*, pw: uint8*, n: int64) -> bool
```

checks a password against a stored hash in constant time using the stored costs and salt.

- **returns:** true only on a match, false for a wrong password, a bad hash or a failure

### cr_pwhash_needs_rehash

```mettle
export fn cr_pwhash_needs_rehash(h: CrPwHash*, preset: int32) -> bool
```

tells whether a stored hash needs replacing because it is not Argon2id as cr_pwhash_str writes it. returns: false only for a well-formed hash with exactly the preset's costs, true otherwise


### cr_pwhash_text

```mettle
export fn cr_pwhash_text(h: CrPwHash*) -> string
```

views a hash as text (without the nul) the view borrows h and is empty if h is null or unterminated.


### cr_pwhash_from_text

```mettle
export fn cr_pwhash_from_text(out: CrPwHash*, text: string) -> int32
```

loads a stored hash string into a CrPwHash, only the shape is checked, verify parses the rest.

- **returns:** CR_OK, CR_E_ARG (null out), CR_E_DECODE if text is no Argon2 string, out is zeroed

## cipher/aead

XChaCha20-Poly1305 and RFC 8439 ChaCha20-Poly1305 AEAD, decryption fails closed.

### CR_AEAD_TAG_BYTES

```mettle
export const CR_AEAD_TAG_BYTES: int64 = 16;
```

bytes the authentication tag adds to every ciphertext.


### cr_aead_keygen

```mettle
export fn cr_aead_keygen(k: CrKey32*) -> int32
```

generates a random XChaCha20-Poly1305 key, the caller wipes k with cr_wipe(&k.b[0], 32).

- **returns:** CR_OK, CR_E_ARG (null k), CR_E_INTERNAL if the kernel random source fails

### cr_aead_nonce

```mettle
export fn cr_aead_nonce(n: CrNonce24*) -> int32
```

generates a random 24-byte nonce for one message.

- **returns:** CR_OK, CR_E_ARG (null n), CR_E_INTERNAL if the kernel random source fails

### cr_aead_encrypt

```mettle
export fn cr_aead_encrypt(
  ct: uint8*,
  ct_cap: int64,
  ct_len: int64*,
  msg: uint8*,
  mlen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce24*,
  key: CrKey32*
) -> int32
```

seals msg and authenticates ad, ct may equal msg, the nonce must be unique per key.

- **returns:** CR_OK with *ct_len = mlen + 16, CR_E_ARG (null, negative or mlen too big), CR_E_SPACE

### cr_aead_decrypt

```mettle
export fn cr_aead_decrypt(
  pt: uint8*,
  pt_cap: int64,
  pt_len: int64*,
  ct: uint8*,
  clen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce24*,
  key: CrKey32*
) -> int32
```

verifies and decrypts ct from cr_aead_encrypt, pt may equal ct, on failure *pt_len is 0.

- **returns:** CR_OK, CR_E_VERIFY (bad tag or clen under 16), CR_E_ARG, CR_E_SPACE (pt_cap too small)

### cr_chacha20poly1305_encrypt

```mettle
export fn cr_chacha20poly1305_encrypt(
  ct: uint8*,
  ct_cap: int64,
  ct_len: int64*,
  msg: uint8*,
  mlen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce12*,
  key: CrKey32*
) -> int32
```

seals msg with RFC 8439 2.8 ChaCha20-Poly1305, ct may equal msg, never reuse a key and nonce.

- **returns:** CR_OK with *ct_len = mlen + 16, CR_E_ARG (null, negative or mlen too big), CR_E_SPACE

### cr_chacha20poly1305_decrypt

```mettle
export fn cr_chacha20poly1305_decrypt(
  pt: uint8*,
  pt_cap: int64,
  pt_len: int64*,
  ct: uint8*,
  clen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce12*,
  key: CrKey32*
) -> int32
```

verifies and decrypts ct from cr_chacha20poly1305_encrypt, pt may equal ct, failure zeroes pt.

- **returns:** CR_OK, CR_E_VERIFY (bad tag or clen under 16), CR_E_ARG, CR_E_SPACE (pt_cap too small)

## cipher/gcm

AES-128 and AES-256 GCM (SP 800-38D, 96-bit IV) in constant time, ported from BearSSL. the AES-NI path gives identical output.

### CrAesGcm

```mettle
export struct CrAesGcm {
  skey: uint64[120];
  h: uint8[16];
  rounds: uint32;
  ready: uint32;
  hw: uint32;
  rk: uint8[240];
}
```

an AES-GCM key: expanded round keys and the GHASH key. zero it when declared, set it up with cr_aes_gcm_init and wipe it with cr_aes_gcm_wipe.


### cr_aes_gcm_init

```mettle
export fn cr_aes_gcm_init(ctx: CrAesGcm*, key: uint8*, keylen: int64) -> int32
```

prepares an AES-128 or AES-256 GCM key (keylen 16 or 32), the caller wipes its own key copy.

- **returns:** CR_OK, CR_E_ARG (null ctx or key, bad keylen, ctx is left zeroed)

### cr_aes_gcm_encrypt

```mettle
export fn cr_aes_gcm_encrypt(
  ctx: CrAesGcm*,
  ct: uint8*,
  ct_cap: int64,
  ct_len: int64*,
  msg: uint8*,
  mlen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce12*
) -> int32
```

encrypts msg with AES-GCM, ct may equal msg, never reuse an IV, random IVs: under 2^32 per key.

- **returns:** CR_OK with *ct_len = mlen + 16, CR_E_ARG (null, negative, bad ctx or mlen), CR_E_SPACE

### cr_aes_gcm_decrypt

```mettle
export fn cr_aes_gcm_decrypt(
  ctx: CrAesGcm*,
  pt: uint8*,
  pt_cap: int64,
  pt_len: int64*,
  ct: uint8*,
  clen: int64,
  ad: uint8*,
  adlen: int64,
  nonce: CrNonce12*
) -> int32
```

verifies and decrypts ct from cr_aes_gcm_encrypt, pt may equal ct, on failure *pt_len is 0.

- **returns:** CR_OK, CR_E_VERIFY (bad tag or clen under 16), CR_E_ARG, CR_E_SPACE (pt_cap too small)

### cr_aes_gcm_wipe

```mettle
export fn cr_aes_gcm_wipe(ctx: CrAesGcm*)
```

erases ctx (round keys and GHASH key) and marks it uninitialized, ctx may be null.


## ecc/kx

X25519 (RFC 7748) key exchange and BLAKE2b-512 session key derivation. cr_x25519_shared is for protocols with their own KDF.

### cr_x25519_keypair

```mettle
export fn cr_x25519_keypair(pk: CrX25519Public*, sk: CrX25519Secret*) -> int32
```

generates a random X25519 key pair for cr_x25519_shared and cr_kx_*. returns CR_E_INTERNAL if the random source fails, wipe sk when done.


### cr_x25519_public_from_secret

```mettle
export fn cr_x25519_public_from_secret(pk: CrX25519Public*, sk: CrX25519Secret*) -> int32
```

computes the public key X25519(sk, 9) of a secret scalar (clamped per RFC 7748). returns CR_E_KEY if the result is zero.


### cr_x25519_shared

```mettle
export fn cr_x25519_shared(
  out: CrX25519Shared*,
  sk: CrX25519Secret*,
  peer: CrX25519Public*
) -> int32
```

computes the raw X25519 shared point, feed it with both public keys into a KDF or use cr_kx_*. returns CR_E_KEY and wipes out if peer is a low-order point, wipe out when done.


### cr_kx_client_session_keys

```mettle
export fn cr_kx_client_session_keys(
  rx: CrKey32*,
  tx: CrKey32*,
  client_pk: CrX25519Public*,
  client_sk: CrX25519Secret*,
  server_pk: CrX25519Public*
) -> int32
```

derives the client's session keys: rx decrypts server data, tx encrypts client data. returns CR_E_KEY, with rx and tx wiped, if server_pk is unusable, wipe rx and tx when done.


### cr_kx_server_session_keys

```mettle
export fn cr_kx_server_session_keys(
  rx: CrKey32*,
  tx: CrKey32*,
  server_pk: CrX25519Public*,
  server_sk: CrX25519Secret*,
  client_pk: CrX25519Public*
) -> int32
```

derives the server's session keys (server rx is client tx), wipe rx and tx when done. returns CR_E_KEY, with rx and tx wiped, if client_pk is unusable.


## ecc/sign

Ed25519 signatures (RFC 8032 section 5.1), detached, the secret key is seed then public key.

### cr_ed25519_keypair

```mettle
export fn cr_ed25519_keypair(pk: CrEd25519Public*, sk: CrEd25519Secret*) -> int32
```

generates a random Ed25519 key pair, wipe sk when done. returns CR_E_INTERNAL if the random source fails.


### cr_ed25519_seed_keypair

```mettle
export fn cr_ed25519_seed_keypair(
  pk: CrEd25519Public*,
  sk: CrEd25519Secret*,
  seed: CrSeed32*
) -> int32
```

derives the Ed25519 key pair of a 32-byte seed, wipe seed and sk when done. returns CR_E_ARG on a null pointer.


### cr_ed25519_sign

```mettle
export fn cr_ed25519_sign(
  sig: CrEd25519Sig*,
  msg: uint8*,
  n: int64,
  sk: CrEd25519Secret*
) -> int32
```

signs n bytes of msg (msg may be null when n is 0) into a detached 64-byte signature. returns CR_E_ARG on bad arguments and zeroes sig.


### cr_ed25519_verify

```mettle
export fn cr_ed25519_verify(
  sig: CrEd25519Sig*,
  msg: uint8*,
  n: int64,
  pk: CrEd25519Public*
) -> bool
```

verifies a detached Ed25519 signature, rejects a non-canonical S and weak keys and R. returns false on any argument error.


## ecc/p256

NIST P-256 (secp256r1) key pairs and ECDH per FIPS 186-5 and SEC 1, constant time in the scalar. ported from BearSSL (ec_p256_m31.c, ec_secp256r1.c), (c) 2017 Thomas Pornin, MIT, see NOTICE.

### CR_P256_PUBLIC_BYTES

```mettle
export const CR_P256_PUBLIC_BYTES: int64 = 65;
```

size in bytes of a P-256 public key, the uncompressed point 0x04 || X || Y.


### CrP256Secret

```mettle
export struct CrP256Secret {
  b: uint8[32];
}
```

A P-256 secret key: the scalar d as 32 big-endian bytes, 1 <= d <= n-1. wipe it with cr_wipe when done.


### cr_p256_keypair

```mettle
export fn cr_p256_keypair(pk: uint8*, pk_cap: int64, sk: CrP256Secret*) -> int32
```

generates a P-256 key pair, pk gets the 65-byte point 0x04 || X || Y, wipe sk when done.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if pk_cap < 65, CR_E_INTERNAL if the random source fails

### cr_p256_public_from_secret

```mettle
export fn cr_p256_public_from_secret(pk: uint8*, pk_cap: int64, sk: CrP256Secret*) -> int32
```

computes the public key 0x04 || X || Y (65 bytes) of the secret scalar sk.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if pk_cap < 65, CR_E_KEY if sk is not in [1, n-1]

### cr_p256_ecdh

```mettle
export fn cr_p256_ecdh(
  shared: CrKey32*,
  sk: CrP256Secret*,
  peer: uint8*,
  peer_len: int64
) -> int32
```

computes the P-256 ECDH shared secret, the 32-byte big-endian X of sk * peer, feed it to a KDF.

- **returns:** CR_OK, CR_E_ARG, CR_E_KEY if peer or sk is invalid (shared is wiped), shared is secret

## ecc/p384

NIST P-384 (secp384r1) key pairs and ECDH per FIPS 186-5 and SEC 1, constant time in the scalar. ported from BearSSL (ec_prime_i31.c, ec_secp384r1.c), (c) 2016 Thomas Pornin, MIT, see NOTICE.

### CR_P384_PUBLIC_BYTES

```mettle
export const CR_P384_PUBLIC_BYTES: int64 = 97;
```

size in bytes of a P-384 public key, the uncompressed point 0x04 || X || Y.


### CrP384Secret

```mettle
export struct CrP384Secret {
  b: uint8[48];
}
```

A P-384 secret key: the scalar d as 48 big-endian bytes, 1 <= d <= n-1. wipe it with cr_wipe when done.


### cr_p384_keypair

```mettle
export fn cr_p384_keypair(pk: uint8*, pk_cap: int64, sk: CrP384Secret*) -> int32
```

generates a P-384 key pair, pk gets the 97-byte point 0x04 || X || Y, wipe sk when done.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if pk_cap < 97, CR_E_INTERNAL if the random source fails

### cr_p384_public_from_secret

```mettle
export fn cr_p384_public_from_secret(pk: uint8*, pk_cap: int64, sk: CrP384Secret*) -> int32
```

computes the public key 0x04 || X || Y (97 bytes) of the secret scalar sk.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE if pk_cap < 97, CR_E_KEY if sk is not in [1, n-1]

### cr_p384_ecdh

```mettle
export fn cr_p384_ecdh(
  shared: uint8*,
  shared_cap: int64,
  sk: CrP384Secret*,
  peer: uint8*,
  peer_len: int64
) -> int32
```

computes the P-384 ECDH shared secret, the 48-byte big-endian X of sk * peer, feed it to a KDF.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE, CR_E_KEY if peer or sk is invalid, shared is secret

## ecc/ecdsa

ECDSA on NIST P-256 and P-384 with deterministic signatures (RFC 6979), strict per FIPS 186-5. ported from BearSSL (ecdsa_i31_*.c, hmac_drbg.c), (c) 2016 Thomas Pornin, MIT, see NOTICE.

### CR_P256_ECDSA_SIG_MAX

```mettle
export const CR_P256_ECDSA_SIG_MAX: int64 = 72;
```

largest DER signature cr_p256_ecdsa_sign can write, in bytes.


### CR_P384_ECDSA_SIG_MAX

```mettle
export const CR_P384_ECDSA_SIG_MAX: int64 = 104;
```

largest DER signature cr_p384_ecdsa_sign can write, in bytes.


### cr_p256_ecdsa_sign

```mettle
export fn cr_p256_ecdsa_sign(
  sig: uint8*,
  sig_cap: int64,
  sig_len: int64*,
  msg: uint8*,
  n: int64,
  hash: int32,
  sk: CrP256Secret*
) -> int32
```

signs msg with ECDSA on P-256 with an RFC 6979 nonce, wipe sk when done, *sig_len is 0 on error

- **returns:** CR_OK, CR_E_ARG, CR_E_KEY if sk is not in [1, n-1], CR_E_SPACE (DER up to 72 bytes)

### cr_p256_ecdsa_verify

```mettle
export fn cr_p256_ecdsa_verify(
  sig: uint8*,
  sig_len: int64,
  msg: uint8*,
  n: int64,
  hash: int32,
  pk: uint8*,
  pk_len: int64
) -> bool
```

verifies a strict DER ECDSA P-256 signature, the 65-byte key is fully validated.

- **returns:** true only for a valid signature, false on every error (fails closed)

### cr_p384_ecdsa_sign

```mettle
export fn cr_p384_ecdsa_sign(
  sig: uint8*,
  sig_cap: int64,
  sig_len: int64*,
  msg: uint8*,
  n: int64,
  hash: int32,
  sk: CrP384Secret*
) -> int32
```

signs msg with ECDSA on P-384 with an RFC 6979 nonce, wipe sk when done, *sig_len is 0 on error

- **returns:** CR_OK, CR_E_ARG, CR_E_KEY if sk is not in [1, n-1], CR_E_SPACE (DER up to 104 bytes)

### cr_p384_ecdsa_verify

```mettle
export fn cr_p384_ecdsa_verify(
  sig: uint8*,
  sig_len: int64,
  msg: uint8*,
  n: int64,
  hash: int32,
  pk: uint8*,
  pk_len: int64
) -> bool
```

verifies a strict DER ECDSA P-384 signature, the 97-byte key is fully validated.

- **returns:** true only for a valid signature, false on every error (fails closed)

## rsa/rsa

RSASSA-PKCS1-v1_5 and RSASSA-PSS (RFC 8017) signing and verification over cryptex/ecc/i31. ported from BearSSL (rsa_i31_*.c, rsa_*_sig_*.c, mgf1.c), (c) 2016-2018 Thomas Pornin, MIT, see NOTICE.

### cr_rsa_verify_pkcs1

```mettle
export fn cr_rsa_verify_pkcs1(
  sig: uint8*,
  sig_len: int64,
  msg: uint8*,
  n: int64,
  hash: int32,
  mod: uint8*,
  mod_len: int64,
  e: uint8*,
  e_len: int64
) -> bool
```

verifies an RSASSA-PKCS1-v1_5 signature (RFC 8017 8.2.2), mod and e are big-endian, public.

- **returns:** true only for a valid signature (mod 2048 to 4096 bits and odd, e odd up to 8 bytes)

### cr_rsa_verify_pss

```mettle
export fn cr_rsa_verify_pss(
  sig: uint8*,
  sig_len: int64,
  msg: uint8*,
  n: int64,
  hash: int32,
  mod: uint8*,
  mod_len: int64,
  e: uint8*,
  e_len: int64
) -> bool
```

verifies an RSASSA-PSS signature (RFC 8017 8.1.2), salt as long as the hash, MGF1 same hash.

- **returns:** true only for a valid signature (mod 2048 to 4096 bits and odd, e odd up to 8 bytes)

### CrRsaPrivate

```mettle
export struct CrRsaPrivate {
  n: uint8*;
  n_len: int64;
  e: uint8*;
  e_len: int64;
  p: uint8*;
  p_len: int64;
  q: uint8*;
  q_len: int64;
  dp: uint8*;
  dp_len: int64;
  dq: uint8*;
  dq_len: int64;
  qinv: uint8*;
  qinv_len: int64;
}
```

an RSA private key: big-endian PKCS#1 fields (RFC 8017 A.1.2) n, e, p, q, dp, dq, qinv, lengths the modulus has 2048 to 4096 bits, the caller owns and wipes the bytes, zero it on declare.


### cr_rsa_sign_pss

```mettle
export fn cr_rsa_sign_pss(
  sig: uint8*,
  sig_cap: int64,
  sig_len: int64*,
  msg: uint8*,
  n: int64,
  hash: int32,
  key: CrRsaPrivate*
) -> int32
```

signs msg with RSASSA-PSS (RFC 8017 8.1.1) and a random salt, checked with the public key first.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE (*sig_len is the length needed), CR_E_INTERNAL (sig zeroed)

### cr_rsa_sign_pkcs1

```mettle
export fn cr_rsa_sign_pkcs1(
  sig: uint8*,
  sig_cap: int64,
  sig_len: int64*,
  msg: uint8*,
  n: int64,
  hash: int32,
  key: CrRsaPrivate*
) -> int32
```

signs msg with RSASSA-PKCS1-v1_5 (RFC 8017 8.2.1), deterministic, checked with the public key.

- **returns:** CR_OK, CR_E_ARG, CR_E_SPACE (*sig_len is the length needed), CR_E_INTERNAL (sig zeroed)

## recipes/signed

signed values "value.SIG", where SIG is HMAC-SHA256 (RFC 2104) over le64(len(purpose)) || purpose || value.

### CR_SIGNED_EXTRA

```mettle
export const CR_SIGNED_EXTRA: int64 = 44;
```

the bytes cr_signed_sign adds to a value: '.' plus the 43-character tag.


### CR_SIGNED_MAX_KEYS

```mettle
export const CR_SIGNED_MAX_KEYS: int32 = 8;
```

the most keys cr_signed_verify accepts.


### cr_signed_sign

```mettle
export fn cr_signed_sign(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  key: CrKey32*,
  purpose: string,
  value: string
) -> int32
```

signs a value as "value.SIG" with a 43-character base64url tag, no nul, value not encrypted.

- **returns:** CR_OK with *out_len = value.length + 44, CR_E_ARG (purpose outside 1..255), CR_E_SPACE

### cr_signed_verify

```mettle
export fn cr_signed_verify(
  out_value: string*,
  key_index: int32*,
  keys: CrKey32*,
  nkeys: int32,
  purpose: string,
  signed_value: string
) -> int32
```

verifies "value.SIG" against up to 8 keys (keys[0] current), a key_index above 0 means re-sign.

- **returns:** CR_OK, CR_E_VERIFY, CR_E_ARG, on error *out_value is "" and *key_index is -1

### CR_SIGNED_UNTIL_EXTRA

```mettle
export const CR_SIGNED_UNTIL_EXTRA: int64 = 61;
```

the bytes cr_signed_sign_until adds to a value: '.', 16 hex digits, '.', and the 43-character tag.


### cr_signed_sign_until

```mettle
export fn cr_signed_sign_until(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  key: CrKey32*,
  purpose: string,
  value: string,
  expires: int64
) -> int32
```

signs a value with an expiry as "value.EXP.SIG", EXP is expires (Unix seconds) in 16 hex digits.

- **returns:** CR_OK with *out_len = value.length + 61, CR_E_ARG (expires < 0 or purpose), CR_E_SPACE

### cr_signed_verify_until

```mettle
export fn cr_signed_verify_until(
  out_value: string*,
  key_index: int32*,
  keys: CrKey32*,
  nkeys: int32,
  purpose: string,
  signed_value: string,
  now: int64
) -> int32
```

verifies "value.EXP.SIG" against up to 8 keys, EXP is checked against now (units of expires).

- **returns:** CR_OK, CR_E_EXPIRED (now >= expires), CR_E_VERIFY, CR_E_ARG, key_index above 0: re-sign

## recipes/token

machine tokens (SHA-256, FIPS 180-4) and human codes (HMAC-SHA256, RFC 2104) from an alphabet. output is nul terminated.

### CR_TOKEN_BASE62

```mettle
export const CR_TOKEN_BASE62: int32 = 1;
```

alphabet selector: base62, 0-9 A-Z a-z (5.954 bits per character).


### CR_TOKEN_BASE32

```mettle
export const CR_TOKEN_BASE32: int32 = 2;
```

alphabet selector: Crockford base32, lowercase, without i l o u (5 bits per character).


### CR_TOKEN_MIN_BITS

```mettle
export const CR_TOKEN_MIN_BITS: int64 = 128;
```

fewest bits of entropy a token may have.


### CR_TOKEN_MAX_CHARS

```mettle
export const CR_TOKEN_MAX_CHARS: int64 = 256;
```

most random characters a token may have.


### CR_TOKEN_MAX_PREFIX

```mettle
export const CR_TOKEN_MAX_PREFIX: int64 = 32;
```

longest prefix in bytes.


### CR_CODE_MIN_CHARS

```mettle
export const CR_CODE_MIN_CHARS: int64 = 8;
```

fewest random characters a code may have.


### CR_CODE_MAX_CHARS

```mettle
export const CR_CODE_MAX_CHARS: int64 = 32;
```

most random characters a code may have.


### cr_token_new

```mettle
export fn cr_token_new(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  prefix: string,
  alphabet: int32,
  nchars: int64
) -> int32
```

generates a token: prefix, then nchars characters drawn uniformly from the alphabet, then a nul.

- **returns:** CR_OK with *out_len = prefix.length + nchars, CR_E_ARG, CR_E_SPACE, CR_E_INTERNAL

### cr_token_check

```mettle
export fn cr_token_check(tok: string, prefix: string, alphabet: int32, nchars: int64) -> bool
```

checks that tok is prefix plus nchars characters from the alphabet, a format check only.

- **returns:** true if the token has the format, false otherwise

### cr_token_bits

```mettle
export fn cr_token_bits(alphabet: int32, nchars: int64) -> int64
```

entropy of a random part in whole bits, rounded down, base62 gives 5.954 bits per character.

- **returns:** the bits, or -1 for an unknown alphabet or nchars outside 1..256.

### cr_token_hash

```mettle
export fn cr_token_hash(out: CrSha256*, tok: string) -> int32
```

SHA-256 of the token text, for tokens of at least 128 bits only, store codes with cr_code_hash.

- **returns:** CR_OK, CR_E_ARG for a null out.

### cr_code_new

```mettle
export fn cr_code_new(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  nchars: int64,
  group: int64
) -> int32
```

generates a random Crockford base32 code of nchars (8..32) with a '-' every group, show it once.

- **returns:** CR_OK with *out_len = length without the nul, CR_E_ARG, CR_E_SPACE, CR_E_INTERNAL

### cr_code_normalize

```mettle
export fn cr_code_normalize(out: uint8*, out_cap: int64, out_len: int64*, input: string) -> int32
```

normalizes typed text into the canonical code: skips '-' and ' ', lowercases, i l are 1, o is 0.

- **returns:** CR_OK with *out_len = 8..32, CR_E_DECODE, CR_E_SPACE, CR_E_ARG, out holds a secret

### cr_code_hash

```mettle
export fn cr_code_hash(out: CrHmacSha256*, pepper: CrKey32*, code: string) -> int32
```

hashes a code as HMAC-SHA256(pepper, "cryptex/code/v1" || code), keep the pepper off the db.

- **returns:** CR_OK, CR_E_ARG, CR_E_DECODE if cr_code_normalize refuses the code, out wiped on fail

## recipes/seal

XChaCha20-Poly1305 sealed messages (draft-irtf-cfrg-xchacha, RFC 8439) that carry their nonce.

### CR_SEAL_OVERHEAD

```mettle
export const CR_SEAL_OVERHEAD: int64 = 40;
```

bytes a sealed message adds to the plaintext: 24-byte nonce + 16-byte tag.


### CR_SEAL_VERSION

```mettle
export const CR_SEAL_VERSION: int32 = 1;
```

the format version in the first nonce byte, cr_open accepts only this one.


### cr_seal

```mettle
export fn cr_seal(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  msg: uint8*,
  mlen: int64,
  ad: uint8*,
  adlen: int64,
  key: CrKey32*
) -> int32
```

encrypts msg with a fresh nonce and authenticates ad, out is nonce || ciphertext || tag.

- **returns:** CR_OK with *out_len = mlen + 40, CR_E_SPACE, CR_E_ARG, CR_E_INTERNAL

### cr_open

```mettle
export fn cr_open(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  sealed: uint8*,
  slen: int64,
  ad: uint8*,
  adlen: int64,
  key: CrKey32*
) -> int32
```

verifies and decrypts a cr_seal message, out must not overlap sealed, on failure out is wiped.

- **returns:** CR_OK, CR_E_VERIFY (bad tag, slen < 40, wrong version), CR_E_SPACE, CR_E_ARG

## recipes/totp

HOTP (RFC 4226), TOTP (RFC 6238), base32 (RFC 4648) and otpauth:// URIs no branch or index depends on secret data.

### CR_TOTP_SECRET_BYTES

```mettle
export const CR_TOTP_SECRET_BYTES: int64 = 20;
```

the recommended authenticator secret size in bytes (160 bits, RFC 4226 requires at least 16).


### cr_hotp

```mettle
export fn cr_hotp(out: uint32*, secret: uint8*, n: int64, counter: uint64, digits: int32) -> int32
```

computes an HOTP (RFC 4226 section 5) with 6, 7 or 8 digits, the secret is 1..64 bytes. returns: CR_OK with *out the code as a number (pad with zeros), CR_E_ARG for a null or bad argument


### cr_totp

```mettle
export fn cr_totp(
  out: uint32*,
  secret: uint8*,
  n: int64,
  unix_time: int64,
  period: int32,
  digits: int32
) -> int32
```

computes a TOTP (RFC 6238, HMAC-SHA1): the HOTP of floor(unix_time / period), period 1..300.

- **returns:** CR_OK with *out the code as a number, CR_E_ARG for a null or bad argument

### cr_totp_verify

```mettle
export fn cr_totp_verify(
  code: string,
  secret: uint8*,
  n: int64,
  unix_time: int64,
  period: int32,
  digits: int32,
  window: int32,
  matched_step: int64*
) -> bool
```

checks a typed code against the steps window before to window after the current, constant time.

- **returns:** true with *matched_step set (else -1), reject steps at or below the last accepted one

### cr_totp_secret_text

```mettle
export fn cr_totp_secret_text(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  secret: uint8*,
  n: int64
) -> int32
```

writes a secret as RFC 4648 base32 (A-Z 2-7, no padding) plus a nul, out_cap >= (8n+4)/5 + 1.

- **returns:** CR_OK with *out_len = text length, CR_E_ARG, CR_E_SPACE, out holds the secret, wipe it

### cr_totp_secret_from_text

```mettle
export fn cr_totp_secret_from_text(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  text: string
) -> int32
```

reads canonical base32 text (any case, skipping spaces and '-', no '=' padding) into a secret.

- **returns:** CR_OK with *out_len set, CR_E_DECODE, CR_E_SPACE, CR_E_ARG, out is wiped on error

### cr_totp_uri

```mettle
export fn cr_totp_uri(
  out: uint8*,
  out_cap: int64,
  out_len: int64*,
  issuer: string,
  account: string,
  secret_text: string,
  digits: int32,
  period: int32
) -> int32
```

builds the otpauth://totp URI for authenticator apps plus a nul, issuer and account are encoded.

- **returns:** CR_OK with *out_len = URI length, CR_E_ARG (bad label, secret, digits), CR_E_SPACE

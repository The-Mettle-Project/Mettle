# References

## Standards

- SHA-1, SHA-256, SHA-384, SHA-512: FIPS 180-4
- BLAKE2b: RFC 7693
- HMAC: RFC 2104
- HKDF: RFC 5869
- Argon2id: RFC 9106
- ChaCha20, Poly1305, ChaCha20-Poly1305: RFC 8439
- XChaCha20-Poly1305: draft-irtf-cfrg-xchacha-03
- AES: FIPS 197, GCM: NIST SP 800-38D
- X25519: RFC 7748
- Ed25519: RFC 8032
- P-256, P-384, ECDH, ECDSA: FIPS 186-5, SEC 1 v2, RFC 6979
- RSA signatures: RFC 8017
- HOTP, TOTP: RFC 4226, RFC 6238
- Hex, base64url, base32: RFC 4648

## Ported code

Ported files say so in their header. The licenses are in [NOTICE](../NOTICE).

- `src/cipher/aes.mettle`, `src/cipher/ghash.mettle`: BearSSL `aes_ct64`, `ghash_ctmul64` (MIT)
- `src/cipher/aes_hw_x86_64.mettle`: BearSSL `aes_x86ni`, `aes_x86ni_ctr`, `ghash_pclmul` (MIT)
- `src/ecc/p256.mettle`: BearSSL `ec_p256_m31` (MIT)
- `src/ecc/p384.mettle`: BearSSL `ec_prime_i31` (MIT)
- `src/ecc/i31.mettle`: BearSSL `i31` (MIT)
- `src/ecc/ecdsa.mettle`: BearSSL `ecdsa_i31_*`, `hmac_drbg` (MIT)
- `src/rsa/rsa.mettle`: BearSSL `rsa_i31_pub`, `rsa_i31_priv`, `rsa_pkcs1_sig_*`, `rsa_pss_sig_*`, `mgf1` (MIT)
- `src/ecc/curve25519.mettle`: Monocypher 4.0.3 (BSD-2-Clause or CC0)
- `src/cipher/poly1305.mettle`: poly1305-donna 32-bit (public domain or MIT)
- `src/cipher/poly1305_x86_64.mettle`: OpenSSL `poly1305-x86_64` (Apache-2.0)
- `src/cipher/chacha_hw_x86_64.mettle`: OpenSSL `ChaCha20_8x`, libsodium `chacha20/dolbeau` (Apache-2.0, ISC)
- `src/hash/sha256_hw_x86_64.mettle`: SHA-Intrinsics `sha256-x86.c` by Jeffrey Walton (public domain)

## Test vectors

FIPS and RFC examples, NIST CAVP, Wycheproof, and vectors generated with libsodium and Python's `cryptography`. The library does not need either tool.

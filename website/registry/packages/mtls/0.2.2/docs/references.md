# Standards

| Standard | What mtls takes from it |
|---|---|
| RFC 8446 | TLS 1.3: handshake, key schedule, record protection, HelloRetryRequest, PSK resumption with `psk_dhe_ke`, KeyUpdate, exporters, downgrade protection (4.1.3), middlebox compatibility (D.4) |
| RFC 8448 | TLS 1.3 example handshakes: known-answer tests for the key schedule |
| RFC 5246 | TLS 1.2: handshake, PRF, Finished, record layer |
| RFC 5288, RFC 7905 | AES-GCM and ChaCha20-Poly1305 suites for TLS 1.2 (nonce layout) |
| RFC 8422 | ECDHE and ECDSA/EdDSA in TLS 1.2 |
| RFC 7627 | Extended master secret (required by default) |
| RFC 5746 | Secure renegotiation signalling (renegotiation itself is refused) |
| RFC 5077 | TLS 1.2 session tickets |
| RFC 7507 | TLS_FALLBACK_SCSV |
| RFC 6066 | Server Name Indication |
| RFC 7301 | ALPN |
| RFC 5280 | X.509 certificates and path validation |
| RFC 6125, RFC 9525 | Host name checks (subjectAltName only, one leftmost wildcard) |
| RFC 5869, RFC 2104 | HKDF and HMAC |
| RFC 5208, RFC 5915, RFC 8017, RFC 8410, RFC 7468 | Private key formats (PKCS#8, SEC 1, PKCS#1, Ed25519 keys) and PEM |
| X.690 | DER, strictly (minimal lengths, no indefinite forms) |

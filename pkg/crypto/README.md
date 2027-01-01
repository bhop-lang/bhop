# Platform authentication primitives

`pkg/crypto` uses Security.framework and CommonCrypto on macOS, and the
system OpenSSL 3 `libcrypto` on Linux. It provides `random`, `sha256`,
`hmac_sha256`, `pbkdf2_sha256` (32-byte output) and `equal` (timing-safe
for equal-length buffers). There is no software fallback in this package.

Calls are synchronous. Validate any untrusted PBKDF2 iteration count against
a protocol-specific work limit before calling. Provider failure is an error;
never use a random output buffer after failure. The API does not guarantee
zeroization of caller buffers or all temporary copies.

Use `pkg/tls` for authenticated streams. This package does not implement TLS
or certificate validation, and does not replace `pkg/digest` for ordinary
non-security-sensitive checksums and hashes.

# Vendored sources

## Mbed TLS

Entire builds offline from a subset of the
[Mbed TLS 4.1.2 release](https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-4.1.2).
It includes TF-PSA-Crypto. The selected C sources, headers and license files
are unmodified. Entire's build settings and platform port live in
`src/lib/tls`. See [Mbed TLS](mbedtls/LICENSE) and
[TF-PSA-Crypto](mbedtls/tf-psa-crypto/LICENSE) for licensing.

To reproduce the import, use an empty `vendor/mbedtls` directory in a
scratch checkout and run `python3 tools/import-mbedtls.py mbedtls-4.1.2.tar.bz2`
with the [release archive](https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-4.1.2/mbedtls-4.1.2.tar.bz2).
The importer checks SHA-256
`392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126`
before copying files. On upgrades, review the upstream release and advisories,
update the version and digest, compare the imported file list, build in a
fresh directory, and rerun `make tls-check` and `make audit64`.

## Webby

The original [Webby commit](https://github.com/cyberkm/webby/tree/8f4b58796a9cf0e32d28f1236e0cc5faba010c88)
is pinned at `8f4b58796a9cf0e32d28f1236e0cc5faba010c88`. The unmodified
files and the [BSD license](webby/LICENSE) entered this tree in commit
`a8b604e`. Subsequent changes adapt the socket backend, bound the HTTP
profile, preserve per-connection buffers on slot reuse and make response
formatting reject length overflow. See [the Entire integration](../docs/webby.md).

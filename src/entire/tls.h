#ifndef ENTIRE_TLS_H
#define ENTIRE_TLS_H

// A context has one owner and one live stream at a time. Paths are PEM
// files. A server with a CA requires a client certificate. Clients always
// need an explicit CA and a DNS name. TLS 1.2 requires explicit opt-in.
struct tls;
struct tls_options {
    int server, allow_tls12;
    const char *ca, *certificate, *key, *hostname;
    const char* const* alpn; // NULL-terminated, must outlive the context
};

struct tls* tls_create(const struct tls_options* options);
// The caller owns the connected TCP data descriptor throughout. Always
// disconnect before closing/reusing it, including on handshake failure.
int tls_handshake(struct tls* ctx, int fd, unsigned timeout_ms);
int tls_read(struct tls* ctx, void* buffer, unsigned size, unsigned timeout_ms);
int tls_write(struct tls* ctx, const void* data, unsigned size, unsigned timeout_ms);
const char* tls_version(struct tls* ctx);
const char* tls_cipher(struct tls* ctx);
const char* tls_alpn(struct tls* ctx);
int tls_disconnect(struct tls* ctx, unsigned timeout_ms);
void tls_destroy(struct tls* ctx);

#define TLS_ERROR (-1)
#define TLS_TIMEOUT (-2)
#define TLS_TRUNCATED (-3)
#define TLS_VERIFY_FAILED (-4)
#define TLS_CANCELLED (-5)

#endif

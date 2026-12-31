#include "entire/tls.h"
#include "entire/springtrap.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include "platform.h"
#include <mbedtls/ssl.h>
#include <mbedtls/oid.h>
#include <mbedtls/platform_util.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct tls {
    mbedtls_ssl_config config;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt trust, chain;
    mbedtls_pk_context key;
    char hostname[254];
    int fd, ring, verify, active, eof, failure;
    unsigned long deadline;
};

static const int suites[] = {
    MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256, MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, 0
};

static int dns_name(const char* name) {
    if (!name || !*name || strlen(name) > 253) return 0;
    unsigned label = 0, letters = 0;
    for (const char* p = name; *p; p++) {
        char c = *p;
        if (c == '.') {
            if (!label || p[-1] == '-') return 0;
            label = 0;
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) letters++;
        else if (!(c >= '0' && c <= '9') && !(c == '-' && label)) return 0;
        if (++label > 63) return 0;
    }
    return letters && label && name[strlen(name)-1] != '-';
}

// VFS opens are path based. Resolve credentials only through directories
// controlled by the process owner or root. Reject aliases such as ../.
static int trusted_path(const char* path, unsigned uid) {
    char dir[256] = "/";
    if (!path || *path != '/' || strnlen(path, sizeof(dir)) == sizeof(dir)) return 0;
    for (unsigned i = 1; ; i++) {
        struct fs_stat st;
        if (stat(dir, &st) || (st.mode & 0170022u) != 040000u ||
            (st.uid && st.uid != uid)) return 0;
        unsigned start = i;
        while (path[i] && path[i] != '/') i++;
        if (i == start || (path[start] == '.' && (i == start+1 ||
            (i == start+2 && path[start+1] == '.')))) return 0;
        if (!path[i]) return 1;
        memcpy(dir, path, i);
        dir[i] = 0;
    }
}

// The guest VFS supports regular files and virtual devices. Accept only
// bounded PEM files, and never parse a prefix terminated by an embedded NUL.
static int load(const char* path, mbedtls_x509_crt* chain, mbedtls_pk_context* key) {
    struct fs_stat st;
    unsigned uid = geteuid();
    if (!trusted_path(path, uid) || stat(path, &st) || (st.mode & 0177000u) != 0100000u ||
        (st.uid && st.uid != uid) || (st.mode & (key ? 0077 : 0022)) ||
        !st.size || st.size > 65536) return -1;
    unsigned char* text = tls_calloc(1, st.size + 1);
    if (!text) return -1;
    int fd = open(path);
    int rc = -1;
    if (fd >= 0) {
        int n = read(fd, (char*)text, st.size + 1);
        close(fd);
        if (n == (int)st.size && !memchr(text, 0, n)) {
            if (key) rc = mbedtls_pk_parse_key(key, text, n + 1, NULL, 0);
            else rc = mbedtls_x509_crt_parse(chain, text, n + 1);
        }
    }
    tls_free(text);
    return rc;
}

static unsigned long now(void) { return raw_syscall0(SYS_MONOTONIC_MS); }

static int transfer(struct tls* t, int writing, void* buf, size_t size) {
    unsigned long start = now();
    if (t->failure) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    int n = -1;
    if (start >= t->deadline) n = URING_TIMED_OUT;
    else {
        unsigned ms = t->deadline - start;
        if (st_current()) {
            n = writing ? st_write_timeout(t->fd, buf, size, ms)
                        : st_read_timeout(t->fd, buf, size, ms);
        } else {
            struct uring_sqe sqe = {.op = writing ? URING_OP_WRITE : URING_OP_READ,
                                    .fd = t->fd, .buf = buf, .len = size};
            struct uring_cqe cqe;
            if (!raw_syscall3(SYS_URING_SUBMIT_TIMED, t->ring, (uintptr_t)&sqe, ms)) {
                if (uring_wait(t->ring, &cqe, 1, ms) == 1) n = cqe.res;
                else {
                    // Retire the pending buffer reference before returning to TLS.
                    uring_free(t->ring);
                    t->ring = -1;
                    if (now() >= t->deadline) n = URING_TIMED_OUT;
                }
            }
        }
    }
    if (n > 0) return n;
    t->failure = n == URING_TIMED_OUT ? TLS_TIMEOUT :
                 n == ST_CANCELLED ? TLS_CANCELLED : !n && !writing ? TLS_TRUNCATED : TLS_ERROR;
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int send_bytes(void* ctx, const unsigned char* p, size_t len) {
    return transfer(ctx, 1, (void*)p, len);
}

static int receive_bytes(void* ctx, unsigned char* p, size_t len) {
    return transfer(ctx, 0, p, len);
}

static void clear_stream(struct tls* t) {
    if (t->ring >= 0) uring_free(t->ring);
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_init(&t->ssl);
    t->fd = t->ring = -1;
    t->failure = t->active = t->eof = 0;
}

void tls_destroy(struct tls* t) {
    if (!t) return;
    clear_stream(t);
    mbedtls_ssl_config_free(&t->config);
    mbedtls_pk_free(&t->key);
    mbedtls_x509_crt_free(&t->chain);
    mbedtls_x509_crt_free(&t->trust);
    tls_free(t);
}

// Enforce SAN inside verification, before sending a client identity.
// Mbed TLS checks the supplied DNS name against the SAN when present.
static int require_san(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    (void)ctx;
    if (!depth && !crt->subject_alt_names.buf.p) *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
    return 0;
}

static int identity_ok(const mbedtls_x509_crt* leaf, int server) {
    const char* usage = server ? MBEDTLS_OID_SERVER_AUTH : MBEDTLS_OID_CLIENT_AUTH;
    size_t length = server ? MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH) :
                             MBEDTLS_OID_SIZE(MBEDTLS_OID_CLIENT_AUTH);
    if (PSA_KEY_TYPE_IS_RSA(mbedtls_pk_get_key_type(&leaf->pk)) && mbedtls_pk_get_bitlen(&leaf->pk) < 2048)
        return 0;
    return !mbedtls_x509_crt_check_key_usage(leaf, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) &&
           !mbedtls_x509_crt_check_extended_key_usage(leaf, usage, length) &&
           !mbedtls_x509_time_is_future(&leaf->valid_from) && !mbedtls_x509_time_is_past(&leaf->valid_to);
}

struct tls* tls_create(const struct tls_options* o) {
    if (!o || (o->server && o->hostname) || (!o->server && (!o->ca || !dns_name(o->hostname))) ||
        (o->server && !o->key) || !!o->key != !!o->certificate || tls_platform_init()) return NULL;
    struct tls* t = tls_calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fd = t->ring = -1;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->config);
    mbedtls_x509_crt_init(&t->trust);
    mbedtls_x509_crt_init(&t->chain);
    mbedtls_pk_init(&t->key);
    if (mbedtls_ssl_config_defaults(&t->config, o->server ? MBEDTLS_SSL_IS_SERVER :
                                    MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT)) goto fail;
    mbedtls_ssl_conf_min_tls_version(&t->config, o->allow_tls12 ? MBEDTLS_SSL_VERSION_TLS1_2 :
                                     MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_max_tls_version(&t->config, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_ciphersuites(&t->config, suites);
    if (o->alpn && mbedtls_ssl_conf_alpn_protocols(&t->config, o->alpn)) goto fail;
    if (o->hostname) {
        strcpy(t->hostname, o->hostname);
        mbedtls_ssl_conf_verify(&t->config, require_san, NULL);
    }
    if (o->ca) {
        if (load(o->ca, &t->trust, NULL)) goto fail;
        t->verify = 1;
        mbedtls_ssl_conf_ca_chain(&t->config, &t->trust, NULL);
    }
    mbedtls_ssl_conf_authmode(&t->config, t->verify ? MBEDTLS_SSL_VERIFY_REQUIRED :
                                                    MBEDTLS_SSL_VERIFY_NONE);
    if (o->key && (load(o->certificate, &t->chain, NULL) || load(o->key, NULL, &t->key) ||
                   !identity_ok(&t->chain, o->server) ||
                   mbedtls_pk_check_pair(&t->chain.pk, &t->key) ||
                   mbedtls_ssl_conf_own_cert(&t->config, &t->chain, &t->key))) goto fail;
    return t;
fail:
    tls_destroy(t);
    return NULL;
}

static int finish(struct tls* t, int rc) {
    if (!t->failure && now() >= t->deadline) t->failure = TLS_TIMEOUT;
    if (!t->failure && rc < 0) t->failure = TLS_ERROR;
    return t->failure ? t->failure : rc;
}

int tls_handshake(struct tls* t, int fd, unsigned ms) {
    if (!t || fd < 0 || !ms || t->fd >= 0 || time(NULL) < 0) return TLS_ERROR;
    if (t->chain.raw.p && (mbedtls_x509_time_is_future(&t->chain.valid_from) ||
                           mbedtls_x509_time_is_past(&t->chain.valid_to))) return TLS_VERIFY_FAILED;
    t->deadline = now() + ms;
    t->fd = fd;
    if ((!st_current() && (t->ring = uring_create(1)) < 0) ||
        mbedtls_ssl_setup(&t->ssl, &t->config) ||
        (t->hostname[0] && mbedtls_ssl_set_hostname(&t->ssl, t->hostname)))
        return finish(t, -1);
    mbedtls_ssl_set_bio(&t->ssl, t, send_bytes, receive_bytes, NULL);
    int rc = mbedtls_ssl_handshake(&t->ssl);
    if (!t->failure && t->verify) {
        const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&t->ssl);
        if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || rc == MBEDTLS_ERR_SSL_BAD_CERTIFICATE ||
            (!rc && (mbedtls_ssl_get_verify_result(&t->ssl) || !peer))) t->failure = TLS_VERIFY_FAILED;
    }
    rc = finish(t, rc);
    t->active = !rc;
    return rc;
}

int tls_read(struct tls* t, void* buffer, unsigned size, unsigned ms) {
    if (!t || !t->active || t->failure || !buffer || !size || size > __INT_MAX__ || !ms) return TLS_ERROR;
    if (t->eof) return 0;
    t->deadline = now() + ms;
    int n = mbedtls_ssl_read(&t->ssl, buffer, size);
    if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { t->eof = 1; return 0; }
    if (!n) t->failure = TLS_TRUNCATED;
    return finish(t, n);
}

int tls_write(struct tls* t, const void* data, unsigned size, unsigned ms) {
    if (!t || !t->active || t->failure || t->eof || !data || !size || !ms || size > __INT_MAX__)
        return TLS_ERROR;
    t->deadline = now() + ms;
    for (unsigned offset = 0; offset < size;) {
        int n = mbedtls_ssl_write(&t->ssl, (const unsigned char*)data + offset, size - offset);
        if (!n || finish(t, n) < 0) return finish(t, -1);
        offset += n;
    }
    return size;
}

const char* tls_version(struct tls* t) { return t && t->active ? mbedtls_ssl_get_version(&t->ssl) : NULL; }
const char* tls_cipher(struct tls* t) { return t && t->active ? mbedtls_ssl_get_ciphersuite(&t->ssl) : NULL; }
const char* tls_alpn(struct tls* t) { return t && t->active ? mbedtls_ssl_get_alpn_protocol(&t->ssl) : NULL; }

int tls_disconnect(struct tls* t, unsigned ms) {
    if (!t) return TLS_ERROR;
    int rc = t->failure;
    if (t->active && !rc && ms) {
        t->deadline = now() + ms;
        rc = finish(t, mbedtls_ssl_close_notify(&t->ssl));
    }
    clear_stream(t);
    return rc;
}

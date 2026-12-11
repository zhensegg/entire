#ifndef CRYPTO_H
#define CRYPTO_H

#include "../kernel/stddef.h"

// SHA-256 context structure
typedef struct {
    unsigned char data[64];
    unsigned int datalen;
    unsigned long long bitlen;
    unsigned int state[8];
} SHA256_CTX;

void sha256_init(SHA256_CTX *ctx);
void sha256_update(SHA256_CTX *ctx, const unsigned char data[], size_t len);
void sha256_final(SHA256_CTX *ctx, unsigned char hash[]);

// p1$<16 byte salt in hex>$<32 byte PBKDF2-HMAC-SHA256 verifier in hex>.
#define PASSWORD_HASH_SIZE 101

void hash_password(const char* password, const char* seed, const char* account,
                   char output[PASSWORD_HASH_SIZE]);
int verify_password(const char* password, const char* stored);
void secure_clear(void* buffer, size_t size);

#endif

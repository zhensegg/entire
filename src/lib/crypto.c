#include "crypto.h"
#include "lib.h"

#define ROTLEFT(a,b) (((a) << (b)) | ((a) >> (32-(b))))
#define ROTRIGHT(a,b) (((a) >> (b)) | ((a) << (32-(b))))
#define CH(x,y,z) (((x) & (y)) ^ (~(x) & (z)))
#define MAJ(x,y,z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define EP0(x) (ROTRIGHT(x,2) ^ ROTRIGHT(x,13) ^ ROTRIGHT(x,22))
#define EP1(x) (ROTRIGHT(x,6) ^ ROTRIGHT(x,11) ^ ROTRIGHT(x,25))
#define SIG0(x) (ROTRIGHT(x,7) ^ ROTRIGHT(x,18) ^ ((x) >> 3))
#define SIG1(x) (ROTRIGHT(x,17) ^ ROTRIGHT(x,19) ^ ((x) >> 10))

static const unsigned int k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static void sha256_compress(unsigned int state[8], const unsigned int words[16]) {
    unsigned int a, b, c, d, e, f, g, h, i, t1, t2, m[64];
    for (i = 0; i < 16; i++) m[i] = words[i];
    for (i = 16; i < 64; ++i)
        m[i] = SIG1(m[i - 2]) + m[i - 7] + SIG0(m[i - 15]) + m[i - 16];
    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];
    f = state[5];
    g = state[6];
    h = state[7];
    for (i = 0; i < 64; ++i) {
        t1 = h + EP1(e) + CH(e,f,g) + k[i] + m[i];
        t2 = EP0(a) + MAJ(a,b,c);
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static unsigned int load_word(const unsigned char* data) {
    return ((unsigned int)data[0] << 24) | ((unsigned int)data[1] << 16) |
           ((unsigned int)data[2] << 8) | data[3];
}

static void sha256_transform(SHA256_CTX* ctx, const unsigned char data[64]) {
    unsigned int words[16];
    for (unsigned int i = 0; i < 16; i++) words[i] = load_word(data + i * 4);
    sha256_compress(ctx->state, words);
}

void sha256_init(SHA256_CTX *ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667;
    ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372;
    ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f;
    ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab;
    ctx->state[7] = 0x5be0cd19;
}

void sha256_update(SHA256_CTX *ctx, const unsigned char data[], size_t len) {
    unsigned int i;
    for (i = 0; i < len; ++i) {
        ctx->data[ctx->datalen] = data[i];
        ctx->datalen++;
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

void sha256_final(SHA256_CTX *ctx, unsigned char hash[]) {
    unsigned int i;
    i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) ctx->data[i++] = 0x00;
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) ctx->data[i++] = 0x00;
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }
    ctx->bitlen += ctx->datalen * 8;
    ctx->data[63] = ctx->bitlen;
    ctx->data[62] = ctx->bitlen >> 8;
    ctx->data[61] = ctx->bitlen >> 16;
    ctx->data[60] = ctx->bitlen >> 24;
    ctx->data[59] = ctx->bitlen >> 32;
    ctx->data[58] = ctx->bitlen >> 40;
    ctx->data[57] = ctx->bitlen >> 48;
    ctx->data[56] = ctx->bitlen >> 56;
    sha256_transform(ctx, ctx->data);
    for (i = 0; i < 4; ++i) {
        hash[i]      = (ctx->state[0] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 4]  = (ctx->state[1] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 8]  = (ctx->state[2] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 12] = (ctx->state[3] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 16] = (ctx->state[4] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 20] = (ctx->state[5] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 24] = (ctx->state[6] >> (24 - i * 8)) & 0x000000ff;
        hash[i + 28] = (ctx->state[7] >> (24 - i * 8)) & 0x000000ff;
    }
}

static void bytes_to_hex(const unsigned char* in, int in_len, char* out) {
    const char hex_chars[] = "0123456789abcdef";
    for(int i = 0; i < in_len; i++) {
        out[i*2] = hex_chars[(in[i] >> 4) & 0x0F];
        out[i*2+1] = hex_chars[in[i] & 0x0F];
    }
    out[in_len*2] = '\0';
}

void secure_clear(void* buffer, size_t size) {
    volatile unsigned char* bytes = buffer;
    while (size--) *bytes++ = 0;
}

static void hmac_pad(SHA256_CTX* ctx, const unsigned char* key, size_t size, unsigned char pad) {
    unsigned char block[64];
    memset(block, pad, sizeof(block));
    for (size_t i = 0; i < size; i++) block[i] ^= key[i];
    sha256_init(ctx);
    sha256_update(ctx, block, sizeof(block));
    secure_clear(block, sizeof(block));
}

static void pbkdf2(const char* password, const unsigned char salt[16], unsigned char result[32]) {
    unsigned char key_hash[32];
    const unsigned char* key = (const unsigned char*)password;
    size_t size = strlen(password);
    SHA256_CTX inner, outer;
    if (size > 64) {
        sha256_init(&inner);
        sha256_update(&inner, key, size);
        sha256_final(&inner, key_hash);
        key = key_hash;
        size = sizeof(key_hash);
    }
    hmac_pad(&inner, key, size, 0x36);
    hmac_pad(&outer, key, size, 0x5c);
    secure_clear(key_hash, sizeof(key_hash));

    // The HMAC pads are already compressed. Each remaining inner and
    // outer message fits one padded SHA-256 block. Keep digests in words
    // between rounds to avoid serializing and parsing them 600,000 times.
    unsigned int first[16] = {0};
    for (unsigned int i = 0; i < 4; i++) first[i] = load_word(salt + i * 4);
    first[4] = 1;
    first[5] = 0x80000000u;
    first[15] = (64 + 20) * 8;

    unsigned int inner_block[16] = {[8] = 0x80000000u, [15] = (64 + 32) * 8};
    unsigned int outer_block[16] = {[8] = 0x80000000u, [15] = (64 + 32) * 8};
    unsigned int digest[8] = {0};
    memcpy(outer_block, inner.state, sizeof(inner.state));
    sha256_compress(outer_block, first);
    for (unsigned int i = 0; i < 600000; i++) {
        memcpy(inner_block, outer.state, sizeof(outer.state));
        sha256_compress(inner_block, outer_block);
        for (unsigned int word = 0; word < 8; word++) digest[word] ^= inner_block[word];
        if (i + 1 == 600000) break;
        memcpy(outer_block, inner.state, sizeof(inner.state));
        sha256_compress(outer_block, inner_block);
    }
    for (unsigned int i = 0; i < 32; i++) result[i] = digest[i / 4] >> (24 - 8 * (i % 4));
    secure_clear(digest, sizeof(digest));
    secure_clear(inner_block, sizeof(inner_block));
    secure_clear(outer_block, sizeof(outer_block));
    secure_clear(&inner, sizeof(inner));
    secure_clear(&outer, sizeof(outer));
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void encode_password(const char* password, const unsigned char salt[16],
                            char output[PASSWORD_HASH_SIZE]) {
    unsigned char digest[32];
    pbkdf2(password, salt, digest);
    memcpy(output, "p1$", 3);
    bytes_to_hex(salt, 16, output + 3);
    output[35] = '$';
    bytes_to_hex(digest, 32, output + 36);
    secure_clear(digest, sizeof(digest));
}

void hash_password(const char* password, const char* seed, const char* account,
                   char output[PASSWORD_HASH_SIZE]) {
    // The initial root verifier is salted with host-generated random bytes.
    // Successive changes derive a fresh salt from the previous verifier and
    // account name, so password changes do not depend on guest clock entropy.
    SHA256_CTX ctx;
    unsigned char digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, (const unsigned char*)seed, strlen(seed) + 1);
    sha256_update(&ctx, (const unsigned char*)account, strlen(account));
    sha256_final(&ctx, digest);
    encode_password(password, digest, output);
    secure_clear(digest, sizeof(digest));
    secure_clear(&ctx, sizeof(ctx));
}

int verify_password(const char* password, const char* stored) {
    if (strlen(stored) != PASSWORD_HASH_SIZE - 1 || strncmp(stored, "p1$", 3) || stored[35] != '$')
        return 0;
    unsigned char salt[16];
    for (unsigned int i = 0; i < sizeof(salt); i++) {
        int upper = hex_digit(stored[3 + i * 2]);
        int lower = hex_digit(stored[4 + i * 2]);
        if (upper < 0 || lower < 0) return 0;
        salt[i] = (unsigned char)((upper << 4) | lower);
    }
    char computed[PASSWORD_HASH_SIZE];
    encode_password(password, salt, computed);
    unsigned int differing = 0;
    for (unsigned int i = 36; i < sizeof(computed) - 1; i++)
        differing |= (unsigned char)computed[i] ^ (unsigned char)stored[i];
    secure_clear(computed, sizeof(computed));
    return differing == 0;
}

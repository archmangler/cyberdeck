/* SHA-256, HMAC and ChaCha20-Poly1305: see deck_crypto.h. No tables indexed
 * by secrets and no branches on them. */
#include <string.h>

#include "deck_crypto.h"

static uint32_t le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

bool deck_equal_ct(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t d = 0;
    for (size_t i = 0; i < len; i++) {
        d |= a[i] ^ b[i];
    }
    return d == 0;
}

void deck_wipe(void *p, size_t len)
{
    volatile uint8_t *v = p;
    while (len-- > 0) {
        *v++ = 0;
    }
}

/* ------------------------------------------------------------ SHA-256 */

typedef struct {
    uint32_t h[8];
    uint8_t block[64];
    size_t fill;
    uint64_t total;
} sha_t;

static uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha_block(sha_t *s, const uint8_t *p)
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t a = w[i - 15], b = w[i - 2];
        w[i] = w[i - 16] + (ror(a, 7) ^ ror(a, 18) ^ (a >> 3)) + w[i - 7] + (ror(b, 17) ^ ror(b, 19) ^ (b >> 10));
    }
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
        uint32_t t2 = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof v[0]);
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) {
        s->h[i] += v[i];
    }
}

static void sha_start(sha_t *s)
{
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof h0);
    s->fill = 0;
    s->total = 0;
}

static void sha_add(sha_t *s, const void *data, size_t len)
{
    const uint8_t *p = data;
    s->total += len;
    while (len > 0) {
        size_t n = sizeof s->block - s->fill;
        n = n < len ? n : len;
        memcpy(s->block + s->fill, p, n);
        s->fill += n;
        p += n;
        len -= n;
        if (s->fill == sizeof s->block) {
            sha_block(s, s->block);
            s->fill = 0;
        }
    }
}

static void sha_end(sha_t *s, uint8_t out[32])
{
    uint64_t bits = s->total * 8u;
    uint8_t len[8];
    sha_add(s, "\x80", 1);
    while (s->fill != 56) {
        sha_add(s, "", 1); /* one zero byte */
    }
    for (int i = 0; i < 8; i++) {
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha_add(s, len, 8);
    for (int i = 0; i < 32; i++) {
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
    }
    deck_wipe(s, sizeof *s);
}

void deck_sha256(const void *data, size_t len, uint8_t out[32])
{
    sha_t s;
    sha_start(&s);
    sha_add(&s, data, len);
    sha_end(&s, out);
}

void deck_hmac_sha256(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[32])
{
    uint8_t k[64] = {0};
    sha_t s;
    if (key_len > sizeof k) {
        deck_sha256(key, key_len, k);
    } else {
        memcpy(k, key, key_len);
    }
    for (int i = 0; i < 64; i++) {
        k[i] ^= 0x36;
    }
    sha_start(&s);
    sha_add(&s, k, sizeof k);
    sha_add(&s, data, len);
    sha_end(&s, out);
    for (int i = 0; i < 64; i++) {
        k[i] ^= 0x36 ^ 0x5c;
    }
    sha_start(&s);
    sha_add(&s, k, sizeof k);
    sha_add(&s, out, 32);
    sha_end(&s, out);
    deck_wipe(k, sizeof k);
}

/* ----------------------------------------------------------- ChaCha20 */

static uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void quarter(uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    *a += *b; *d = rol(*d ^ *a, 16);
    *c += *d; *b = rol(*b ^ *c, 12);
    *a += *b; *d = rol(*d ^ *a, 8);
    *c += *d; *b = rol(*b ^ *c, 7);
}

static void chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t s[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574}, x[16];
    for (int i = 0; i < 8; i++) {
        s[4 + i] = le32(key + 4 * i);
    }
    s[12] = counter;
    for (int i = 0; i < 3; i++) {
        s[13 + i] = le32(nonce + 4 * i);
    }
    memcpy(x, s, sizeof x);
    for (int i = 0; i < 10; i++) {
        quarter(&x[0], &x[4], &x[8], &x[12]);
        quarter(&x[1], &x[5], &x[9], &x[13]);
        quarter(&x[2], &x[6], &x[10], &x[14]);
        quarter(&x[3], &x[7], &x[11], &x[15]);
        quarter(&x[0], &x[5], &x[10], &x[15]);
        quarter(&x[1], &x[6], &x[11], &x[12]);
        quarter(&x[2], &x[7], &x[8], &x[13]);
        quarter(&x[3], &x[4], &x[9], &x[14]);
    }
    for (int i = 0; i < 16; i++) {
        put_le32(out + 4 * i, x[i] + s[i]);
    }
    deck_wipe(s, sizeof s);
    deck_wipe(x, sizeof x);
}

static void chacha_xor(const uint8_t key[32], const uint8_t nonce[12], uint8_t *data, size_t len)
{
    uint8_t ks[64];
    for (uint32_t counter = 1; len > 0; counter++) {
        size_t n = len < sizeof ks ? len : sizeof ks;
        chacha_block(key, counter, nonce, ks);
        for (size_t i = 0; i < n; i++) {
            data[i] ^= ks[i];
        }
        data += n;
        len -= n;
    }
    deck_wipe(ks, sizeof ks);
}

/* ----------------------------------------------------------- Poly1305 */

typedef struct {
    uint32_t r[5], h[5], pad[4]; /* 26-bit limbs */
} poly_t;

static void poly_start(poly_t *p, const uint8_t key[32])
{
    p->r[0] = le32(key) & 0x3ffffff;
    p->r[1] = (le32(key + 3) >> 2) & 0x3ffff03;
    p->r[2] = (le32(key + 6) >> 4) & 0x3ffc0ff;
    p->r[3] = (le32(key + 9) >> 6) & 0x3f03fff;
    p->r[4] = (le32(key + 12) >> 8) & 0x00fffff;
    memset(p->h, 0, sizeof p->h);
    for (int i = 0; i < 4; i++) {
        p->pad[i] = le32(key + 16 + 4 * i);
    }
}

/* Adds data padded with zeros to whole 16-byte blocks, as RFC 8439 wants. */
static void poly_add_padded(poly_t *p, const uint8_t *data, size_t len)
{
    const uint32_t *r = p->r;
    uint32_t *h = p->h;
    while (len > 0) {
        uint8_t b[16] = {0};
        size_t n = len < 16 ? len : 16;
        memcpy(b, data, n);
        data += n;
        len -= n;
        h[0] += le32(b) & 0x3ffffff;
        h[1] += (le32(b + 3) >> 2) & 0x3ffffff;
        h[2] += (le32(b + 6) >> 4) & 0x3ffffff;
        h[3] += (le32(b + 9) >> 6) & 0x3ffffff;
        h[4] += (le32(b + 12) >> 8) | (1u << 24);

        uint64_t d[5];
        for (int i = 0; i < 5; i++) {
            d[i] = 0;
            for (int j = 0; j < 5; j++) {
                /* limbs above 2^130 wrap round multiplied by 5 */
                d[i] += (uint64_t)h[j] * (j <= i ? r[i - j] : 5u * r[5 + i - j]);
            }
        }
        uint64_t c = 0;
        for (int i = 0; i < 5; i++) {
            d[i] += c;
            h[i] = (uint32_t)d[i] & 0x3ffffff;
            c = d[i] >> 26;
        }
        c = h[0] + c * 5u;
        h[0] = (uint32_t)c & 0x3ffffff;
        h[1] += (uint32_t)(c >> 26);
    }
}

static void poly_end(poly_t *p, uint8_t tag[16])
{
    uint32_t *h = p->h, g[5], c = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < 5; i++) {
            h[i] += c;
            c = h[i] >> 26;
            h[i] &= 0x3ffffff;
        }
        c *= 5u;
    }
    h[0] += c;

    /* g = h - (2^130 - 5); use it if that did not go negative */
    c = 5;
    for (int i = 0; i < 5; i++) {
        g[i] = h[i] + c;
        c = g[i] >> 26;
        g[i] &= 0x3ffffff;
    }
    uint32_t use_g = 0u - c;
    for (int i = 0; i < 5; i++) {
        h[i] = (h[i] & ~use_g) | (g[i] & use_g);
    }
    uint32_t w[4] = {h[0] | (h[1] << 26), (h[1] >> 6) | (h[2] << 20), (h[2] >> 12) | (h[3] << 14),
                     (h[3] >> 18) | (h[4] << 8)};
    uint64_t f = 0;
    for (int i = 0; i < 4; i++) {
        f += (uint64_t)w[i] + p->pad[i];
        put_le32(tag + 4 * i, (uint32_t)f);
        f >>= 32;
    }
    deck_wipe(p, sizeof *p);
}

/* --------------------------------------------------------------- AEAD */

static void aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
                     const uint8_t *data, size_t len, uint8_t tag[16])
{
    uint8_t block[64], lens[16] = {0};
    poly_t p;
    chacha_block(key, 0, nonce, block);
    poly_start(&p, block);
    poly_add_padded(&p, aad, aad_len);
    poly_add_padded(&p, data, len);
    put_le32(lens, (uint32_t)aad_len);
    put_le32(lens + 8, (uint32_t)len);
    poly_add_padded(&p, lens, sizeof lens);
    poly_end(&p, tag);
    deck_wipe(block, sizeof block);
}

void deck_aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len, uint8_t *data,
                    size_t len, uint8_t tag[16])
{
    chacha_xor(key, nonce, data, len);
    aead_tag(key, nonce, aad, aad_len, data, len, tag);
}

bool deck_aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len, uint8_t *data,
                    size_t len, const uint8_t tag[16])
{
    uint8_t want[16];
    aead_tag(key, nonce, aad, aad_len, data, len, want);
    if (!deck_equal_ct(want, tag, sizeof want)) {
        return false;
    }
    chacha_xor(key, nonce, data, len);
    return true;
}

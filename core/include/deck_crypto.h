/* The standard algorithms the deck link's security uses, in portable C:
 * SHA-256 (FIPS 180-4), HMAC-SHA-256 (RFC 2104) and ChaCha20-Poly1305
 * (RFC 8439). Checked against the published test vectors in tests/. */
#ifndef DECK_CRYPTO_H
#define DECK_CRYPTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DECK_SHA256_LEN 32u
#define DECK_KEY_LEN 32u
#define DECK_TAG_LEN 16u

void deck_sha256(const void *data, size_t len, uint8_t out[DECK_SHA256_LEN]);
void deck_hmac_sha256(const uint8_t *key, size_t key_len, const void *data, size_t len, uint8_t out[DECK_SHA256_LEN]);

/* Encrypts or decrypts data in place. Never use a nonce twice with one key.
 * deck_aead_open leaves data untouched and returns false if anything differs. */
void deck_aead_seal(const uint8_t key[DECK_KEY_LEN], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
                    uint8_t *data, size_t len, uint8_t tag[DECK_TAG_LEN]);
bool deck_aead_open(const uint8_t key[DECK_KEY_LEN], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
                    uint8_t *data, size_t len, const uint8_t tag[DECK_TAG_LEN]);

bool deck_equal_ct(const uint8_t *a, const uint8_t *b, size_t len); /* time does not depend on the contents */
void deck_wipe(void *p, size_t len);                                /* not optimised away */

#endif /* DECK_CRYPTO_H */

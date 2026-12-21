// ML-KEM-768 (FIPS 203) and the SHA-3 functions X-Wing needs, from
// mlkem-native (vendor/mlkem-native-2.1.0.tar.gz). build.rs compiles
// qiq_mlkem.c, which includes all of mlkem-native, into libmlkem.a, so
// only programs that seal data link it. Every function returns 0 on
// success.
#ifndef QIQ_MLKEM_H
#define QIQ_MLKEM_H

#include <stddef.h>
#include <stdint.h>

#define QIQ_MLKEM768_PUBLIC 1184
#define QIQ_MLKEM768_SECRET 2400
#define QIQ_MLKEM768_CIPHERTEXT 1088

// A key pair from 64 bytes of seed (FIPS 203's d then z).
int qiq_mlkem768_keypair_derand(uint8_t public_key[QIQ_MLKEM768_PUBLIC], uint8_t secret_key[QIQ_MLKEM768_SECRET],
                                const uint8_t coins[64]);
// A ciphertext and shared secret for `public_key`, from 32 random bytes;
// fails if the key doesn't pass FIPS 203's check.
int qiq_mlkem768_enc_derand(uint8_t ciphertext[QIQ_MLKEM768_CIPHERTEXT], uint8_t shared[32],
                            const uint8_t public_key[QIQ_MLKEM768_PUBLIC], const uint8_t coins[32]);
// The shared secret in `ciphertext` (implicit rejection: a changed
// ciphertext gives an unrelated secret, not an error).
int qiq_mlkem768_dec(uint8_t shared[32], const uint8_t ciphertext[QIQ_MLKEM768_CIPHERTEXT],
                     const uint8_t secret_key[QIQ_MLKEM768_SECRET]);
// FIPS 203's check of an encapsulation key: 0 if it's valid.
int qiq_mlkem768_check_public(const uint8_t public_key[QIQ_MLKEM768_PUBLIC]);
void qiq_shake256(uint8_t *out, size_t out_length, const uint8_t *in, size_t in_length);
void qiq_sha3_256(uint8_t out[32], const uint8_t *in, size_t in_length);

#endif

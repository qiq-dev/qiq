// mlkem-native built as one unit for ML-KEM-768, with only the
// deterministic API (qiq passes in its own randomness) and everything of
// its own made static, so the functions in qiq_mlkem.h are all it exports.
// Compiled by build.rs into libmlkem.a, not into the runtime's bitcode.
#define MLK_CONFIG_PARAMETER_SET 768
#define MLK_CONFIG_NAMESPACE_PREFIX qiq_mlkem
#define MLK_CONFIG_INTERNAL_API_QUALIFIER static
#define MLK_CONFIG_EXTERNAL_API_QUALIFIER static
#define MLK_CONFIG_NO_RANDOMIZED_API
#include "mlkem_native.c"

#include "qiq_mlkem.h"

int qiq_mlkem768_keypair_derand(uint8_t public_key[QIQ_MLKEM768_PUBLIC], uint8_t secret_key[QIQ_MLKEM768_SECRET],
                                const uint8_t coins[64]) {
    return qiq_mlkem_keypair_derand(public_key, secret_key, coins);
}

int qiq_mlkem768_enc_derand(uint8_t ciphertext[QIQ_MLKEM768_CIPHERTEXT], uint8_t shared[32],
                            const uint8_t public_key[QIQ_MLKEM768_PUBLIC], const uint8_t coins[32]) {
    return qiq_mlkem_enc_derand(ciphertext, shared, public_key, coins);
}

int qiq_mlkem768_dec(uint8_t shared[32], const uint8_t ciphertext[QIQ_MLKEM768_CIPHERTEXT],
                     const uint8_t secret_key[QIQ_MLKEM768_SECRET]) {
    return qiq_mlkem_dec(shared, ciphertext, secret_key);
}

int qiq_mlkem768_check_public(const uint8_t public_key[QIQ_MLKEM768_PUBLIC]) {
    return qiq_mlkem_check_pk(public_key);
}

void qiq_shake256(uint8_t *out, size_t out_length, const uint8_t *in, size_t in_length) {
    qiq_mlkem_shake256(out, out_length, in, in_length);
}

void qiq_sha3_256(uint8_t out[32], const uint8_t *in, size_t in_length) {
    qiq_mlkem_sha3_256(out, in, in_length);
}

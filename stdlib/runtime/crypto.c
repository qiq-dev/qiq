// Hashing for std/crypto (stdlib/crypto.qiq): message digests and HMACs,
// computed with Mbed TLS (already linked into every program for HTTPS).
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "mbedtls/md.h"
#include "qiq_runtime.h"

// The algorithm named `algorithm` (in any case, as in PHP).
static const mbedtls_md_info_t *qiq_digest(const char *function, const char *algorithm) {
    if (algorithm == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the algorithm is null", function);
    static const struct {
        const char *name;
        mbedtls_md_type_t type;
    } algorithms[] = {
        {"md5", MBEDTLS_MD_MD5},       {"sha1", MBEDTLS_MD_SHA1},     {"sha224", MBEDTLS_MD_SHA224},
        {"sha256", MBEDTLS_MD_SHA256}, {"sha384", MBEDTLS_MD_SHA384}, {"sha512", MBEDTLS_MD_SHA512},
    };
    for (size_t index = 0; index < sizeof algorithms / sizeof *algorithms; index++) {
        if (strcasecmp(algorithm, algorithms[index].name) == 0) {
            const mbedtls_md_info_t *info = mbedtls_md_info_from_type(algorithms[index].type);
            if (info == NULL) break;
            return info;
        }
    }
    qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION,
               "%s: unknown algorithm \"%s\"; use md5, sha1, sha224, sha256, sha384, or sha512", function, algorithm);
}

static const char *qiq_require_text(const char *function, const char *text, const char *what) {
    if (text == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the %s is null", function, what);
    return text;
}

// `length` bytes as lowercase hex, as a new string: both digits of a byte
// from one lookup.
static char *qiq_hex(const unsigned char *bytes, size_t length) {
    static char pairs[256][2];
    static bool ready = false;
    if (!ready) {
        static const char digits[] = "0123456789abcdef";
        for (int byte = 0; byte < 256; byte++) {
            pairs[byte][0] = digits[byte >> 4];
            pairs[byte][1] = digits[byte & 0x0f];
        }
        ready = true;
    }
    char *text = qiq_string_new(length * 2);
    for (size_t index = 0; index < length; index++) memcpy(text + index * 2, pairs[bytes[index]], 2);
    return text;
}

static char *qiq_hash_hex(const char *function, const mbedtls_md_info_t *info, const char *text) {
    unsigned char digest[MBEDTLS_MD_MAX_SIZE];
    if (mbedtls_md(info, (const unsigned char *)text, strlen(text), digest) != 0) {
        qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: hashing failed", function);
    }
    return qiq_hex(digest, mbedtls_md_get_size(info));
}

QIQ_GUARDED(char *, qiq_stdlib_md5, NULL, (const char *text), (text)) {
    return qiq_hash_hex("md5", qiq_digest("md5", "md5"), qiq_require_text("md5", text, "text"));
}

QIQ_GUARDED(char *, qiq_stdlib_sha1, NULL, (const char *text), (text)) {
    return qiq_hash_hex("sha1", qiq_digest("sha1", "sha1"), qiq_require_text("sha1", text, "text"));
}

QIQ_GUARDED(char *, qiq_stdlib_hash, NULL, (const char *algorithm, const char *text), (algorithm, text)) {
    const mbedtls_md_info_t *info = qiq_digest("hash", algorithm);
    return qiq_hash_hex("hash", info, qiq_require_text("hash", text, "text"));
}

QIQ_GUARDED(char *, qiq_stdlib_hash_hmac, NULL, (const char *algorithm, const char *text, const char *key),
            (algorithm, text, key)) {
    const mbedtls_md_info_t *info = qiq_digest("hash_hmac", algorithm);
    qiq_require_text("hash_hmac", text, "text");
    qiq_require_text("hash_hmac", key, "key");
    unsigned char digest[MBEDTLS_MD_MAX_SIZE];
    if (mbedtls_md_hmac(info, (const unsigned char *)key, strlen(key), (const unsigned char *)text, strlen(text), digest) != 0) {
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "hash_hmac: hashing failed");
    }
    return qiq_hex(digest, mbedtls_md_get_size(info));
}

QIQ_GUARDED(void *, qiq_stdlib_hash_bytes, NULL, (const char *algorithm, void *data), (algorithm, data)) {
    const mbedtls_md_info_t *info = qiq_digest("hash_bytes", algorithm);
    if (data == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "hash_bytes: the array is null (declared without a value)");
    size_t size = mbedtls_md_get_size(info);
    void *digest = qiq_array_create((int64_t)size, 1, 0);
    if (mbedtls_md(info, QIQ_ARRAY_DATA(data), (size_t)QIQ_ARRAY_LENGTH(data), QIQ_ARRAY_DATA(digest)) != 0) {
        qiq_release(digest);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "hash_bytes: hashing failed");
    }
    return digest;
}

QIQ_GUARDED(char *, qiq_stdlib_bin2hex, NULL, (void *data), (data)) {
    if (data == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "bin2hex: the array is null (declared without a value)");
    return qiq_hex(QIQ_ARRAY_DATA(data), (size_t)QIQ_ARRAY_LENGTH(data));
}

// ---------------------------------------------------------------------------
// Base64 (RFC 4648). Encoding uses the standard alphabet with '=' padding,
// as PHP does. Decoding also accepts the URL-safe alphabet ('-' and '_'),
// skips whitespace (encoded data is often wrapped in lines), and doesn't
// require the padding, but throws InvalidArgumentException for anything
// else, where PHP silently drops what it can't read.

static char *qiq_base64_encode(const unsigned char *data, size_t length) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    // The two characters for each 12 bits, so three bytes take two lookups.
    static char pairs[4096][2];
    static bool ready = false;
    if (!ready) {
        for (int bits = 0; bits < 4096; bits++) {
            pairs[bits][0] = alphabet[bits >> 6];
            pairs[bits][1] = alphabet[bits & 63];
        }
        ready = true;
    }
    char *text = qiq_string_new((length + 2) / 3 * 4);
    char *out = text;
    size_t index = 0;
    for (; index + 3 <= length; index += 3) {
        uint32_t group = (uint32_t)data[index] << 16 | (uint32_t)data[index + 1] << 8 | data[index + 2];
        memcpy(out, pairs[group >> 12], 2);
        memcpy(out + 2, pairs[group & 0xfff], 2);
        out += 4;
    }
    if (index < length) {
        uint32_t group = (uint32_t)data[index] << 16 | (index + 1 < length ? (uint32_t)data[index + 1] << 8 : 0);
        *out++ = alphabet[group >> 18];
        *out++ = alphabet[group >> 12 & 63];
        *out++ = index + 1 < length ? alphabet[group >> 6 & 63] : '=';
        *out++ = '=';
    }
    return text;
}

// What each character is in base64 text: a digit's value (0 to 63, from
// either alphabet), or one of these.
#define QIQ_BASE64_INVALID (-1)
#define QIQ_BASE64_SPACE (-2)
#define QIQ_BASE64_PADDING (-3)

static const int8_t *qiq_base64_table(void) {
    static int8_t table[256];
    static bool ready = false;
    if (!ready) {
        memset(table, QIQ_BASE64_INVALID, sizeof table);
        const char *digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        for (int value = 0; value < 62; value++) table[(unsigned char)digits[value]] = (int8_t)value;
        table['+'] = table['-'] = 62;
        table['/'] = table['_'] = 63;
        table[' '] = table['\t'] = table['\r'] = table['\n'] = QIQ_BASE64_SPACE;
        table['='] = QIQ_BASE64_PADDING;
        ready = true;
    }
    return table;
}

// Throws for `text` at byte `offset`, giving the position in characters,
// after releasing `owner` (the output being decoded into).
_Noreturn static void qiq_base64_error(const char *function, const char *text, size_t offset, const char *problem, void *owner) {
    qiq_release(owner);
    size_t position = 0;
    for (size_t index = 0; index < offset; index++) {
        if (((unsigned char)text[index] & 0xc0) != 0x80) position++;
    }
    qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: %s at position %zu", function, problem, position);
}

_Noreturn static void qiq_base64_fail(const char *function, const char *problem, void *owner) {
    qiq_release(owner);
    qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: %s", function, problem);
}

// The most bytes `length` characters of base64 can decode to.
static size_t qiq_base64_capacity(size_t length) {
    return length / 4 * 3 + 2;
}

// Decodes the `length` characters of `text` into `out`, which has room for
// qiq_base64_capacity(length) bytes, and returns how many it wrote. Four
// digits at a time while there are no spaces or padding; one character at
// a time otherwise, which also checks the text. On an error, releases
// `owner` and throws.
static size_t qiq_base64_decode_into(const char *function, const char *text, size_t length, unsigned char *out, void *owner) {
    const int8_t *table = qiq_base64_table();
    const unsigned char *in = (const unsigned char *)text;
    const unsigned char *end = in + length;
    unsigned char *start = out;
    uint32_t group = 0;
    int digits = 0;      // in the current group of four
    int padding = 0;
    while (in < end) {
        if (digits == 0 && padding == 0) {
            while (end - in >= 4) {
                int a = table[in[0]], b = table[in[1]], c = table[in[2]], d = table[in[3]];
                if ((a | b | c | d) < 0) break;
                uint32_t bits = (uint32_t)a << 18 | (uint32_t)b << 12 | (uint32_t)c << 6 | (uint32_t)d;
                out[0] = (unsigned char)(bits >> 16);
                out[1] = (unsigned char)(bits >> 8);
                out[2] = (unsigned char)bits;
                out += 3;
                in += 4;
            }
            if (in == end) break;
        }
        int value = table[*in];
        if (value >= 0) {
            if (padding > 0) qiq_base64_error(function, text, (size_t)(in - (const unsigned char *)text), "data after the '=' padding", owner);
            group = group << 6 | (uint32_t)value;
            if (++digits == 4) {
                out[0] = (unsigned char)(group >> 16);
                out[1] = (unsigned char)(group >> 8);
                out[2] = (unsigned char)group;
                out += 3;
                digits = 0;
                group = 0;
            }
        } else if (value == QIQ_BASE64_PADDING) {
            if (++padding > 2 || digits < 2) qiq_base64_error(function, text, (size_t)(in - (const unsigned char *)text), "unexpected '='", owner);
        } else if (value != QIQ_BASE64_SPACE) {
            qiq_base64_error(function, text, (size_t)(in - (const unsigned char *)text),
                             *in < 0x80 ? "a character that isn't base64" : "a non-ASCII character", owner);
        }
        in++;
    }
    if (digits == 1) qiq_base64_fail(function, "the text ends partway through a byte", owner);
    if (padding > 0 && digits + padding != 4) qiq_base64_fail(function, "wrong '=' padding at the end", owner);
    // The last, partial group: 2 digits are 1 byte, 3 are 2.
    if (digits == 2) {
        *out++ = (unsigned char)(group >> 4);
    } else if (digits == 3) {
        *out++ = (unsigned char)(group >> 10);
        *out++ = (unsigned char)(group >> 2);
    }
    return (size_t)(out - start);
}

static void *qiq_base64_decode(const char *function, const char *text) {
    if (text == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the text is null", function);
    size_t length = strlen(text);
    void *bytes = qiq_array_create((int64_t)qiq_base64_capacity(length), 1, 0);
    QIQ_ARRAY_LENGTH(bytes) = (int64_t)qiq_base64_decode_into(function, text, length, QIQ_ARRAY_DATA(bytes), bytes);
    return bytes;
}

QIQ_GUARDED(char *, qiq_stdlib_base64_encode, NULL, (const char *text), (text)) {
    qiq_require_text("base64_encode", text, "text");
    return qiq_base64_encode((const unsigned char *)text, strlen(text));
}

QIQ_GUARDED(char *, qiq_stdlib_base64_encode_bytes, NULL, (void *data), (data)) {
    if (data == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "base64_encode_bytes: the array is null (declared without a value)");
    return qiq_base64_encode(QIQ_ARRAY_DATA(data), (size_t)QIQ_ARRAY_LENGTH(data));
}

QIQ_GUARDED(void *, qiq_stdlib_base64_decode_bytes, NULL, (const char *text), (text)) {
    return qiq_base64_decode("base64_decode_bytes", text);
}

// Whether `length` bytes are UTF-8 text a qiq string can hold: valid, and
// without NUL bytes.
bool qiq_is_utf8_text(const unsigned char *bytes, size_t length) {
    size_t index = 0;
    while (index < length) {
        // Eight bytes at a time while they're ASCII and not NUL (a word
        // with a 0 byte or a byte >= 0x80 has a high bit set here).
        while (index + 8 <= length) {
            uint64_t word;
            memcpy(&word, bytes + index, sizeof word);
            if (((word - UINT64_C(0x0101010101010101)) | word) & UINT64_C(0x8080808080808080)) break;
            index += 8;
        }
        if (index >= length) break;
        unsigned char c = bytes[index];
        if (c == 0) return false;
        if (c < 0x80) {
            index++;
            continue;
        }
        size_t width = (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (width == 0 || index + width > length) return false;
        for (size_t offset = 1; offset < width; offset++) {
            if ((bytes[index + offset] & 0xc0) != 0x80) return false;
        }
        index += width;
    }
    return true;
}

// Decodes straight into the result string, which can be up to two bytes
// longer than the text it ends up holding.
QIQ_GUARDED(char *, qiq_stdlib_base64_decode, NULL, (const char *text), (text)) {
    qiq_require_text("base64_decode", text, "text");
    size_t length = strlen(text);
    char *result = qiq_string_new(qiq_base64_capacity(length));
    size_t decoded = qiq_base64_decode_into("base64_decode", text, length, (unsigned char *)result, result);
    if (!qiq_is_utf8_text((const unsigned char *)result, decoded)) {
        qiq_release(result);
        qiq_throw(QIQ_INVALID_UTF8_EXCEPTION, "base64_decode: the decoded bytes aren't UTF-8 text; use base64_decode_bytes for binary data");
    }
    result[decoded] = '\0';
    return result;
}

// ---------------------------------------------------------------------------
// bcrypt, for bcrypt_hash and bcrypt_verify: the "$2y$" hashes PHP
// makes, computed as PHP's crypt_blowfish computes them (including its
// countermeasure for an old bug, which changes some "$2a$" hashes).

#include <errno.h>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include "blowfish_tables.h"

typedef struct {
    uint32_t p[18];
    uint32_t s[4][256];
} QiqBlowfish;

#define QIQ_BLOWFISH_F(state, x) \
    ((((state)->s[0][(x) >> 24] + (state)->s[1][((x) >> 16) & 0xff]) ^ (state)->s[2][((x) >> 8) & 0xff]) + (state)->s[3][(x) & 0xff])

static void qiq_blowfish_encrypt(const QiqBlowfish *state, uint32_t *left, uint32_t *right) {
    uint32_t l = *left ^ state->p[0];
    uint32_t r = *right;
    for (int round = 1; round <= 16; round += 2) {
        r ^= QIQ_BLOWFISH_F(state, l) ^ state->p[round];
        l ^= QIQ_BLOWFISH_F(state, r) ^ state->p[round + 1];
    }
    *left = r ^ state->p[17];
    *right = l;
}

// Encrypts zero (or, with `salt`, the salt's words) through the state,
// replacing the P-array and S-boxes with the output as it goes.
static void qiq_blowfish_mix(QiqBlowfish *state, const uint32_t salt[4]) {
    uint32_t left = 0, right = 0;
    int word = 0;
    uint32_t *slots = state->p;
    for (int index = 0; index < 18 + 4 * 256; index += 2) {
        if (salt != NULL) {
            left ^= salt[word];
            right ^= salt[word + 1];
            word = (word + 2) % 4;
        }
        qiq_blowfish_encrypt(state, &left, &right);
        if (index < 18) {
            slots[index] = left;
            slots[index + 1] = right;
        } else {
            int box = (index - 18) / 256, entry = (index - 18) % 256;
            state->s[box][entry] = left;
            state->s[box][entry + 1] = right;
        }
    }
}

static const char qiq_bcrypt_alphabet[] = "./ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

// bcrypt's base64: its own alphabet, no padding.
static void qiq_bcrypt_encode(const unsigned char *data, size_t length, char *out) {
    size_t index = 0;
    while (index < length) {
        unsigned c1 = data[index++];
        *out++ = qiq_bcrypt_alphabet[c1 >> 2];
        c1 = (c1 & 0x03) << 4;
        if (index >= length) {
            *out++ = qiq_bcrypt_alphabet[c1];
            break;
        }
        unsigned c2 = data[index++];
        *out++ = qiq_bcrypt_alphabet[c1 | c2 >> 4];
        c1 = (c2 & 0x0f) << 2;
        if (index >= length) {
            *out++ = qiq_bcrypt_alphabet[c1];
            break;
        }
        c2 = data[index++];
        *out++ = qiq_bcrypt_alphabet[c1 | c2 >> 6];
        *out++ = qiq_bcrypt_alphabet[c2 & 0x3f];
    }
}

static int qiq_bcrypt_digit(char c) {
    const char *at = c != 0 ? strchr(qiq_bcrypt_alphabet, c) : NULL;
    return at != NULL ? (int)(at - qiq_bcrypt_alphabet) : -1;
}

// The 16 salt bytes in 22 characters of bcrypt's base64; false if one isn't.
static bool qiq_bcrypt_decode_salt(const char *text, unsigned char salt[16]) {
    int digits[24] = {0};
    for (int index = 0; index < 22; index++) {
        digits[index] = qiq_bcrypt_digit(text[index]);
        if (digits[index] < 0) return false;
    }
    for (int group = 0, out = 0; out < 16; group += 4) {
        salt[out++] = (unsigned char)(digits[group] << 2 | digits[group + 1] >> 4);
        if (out == 16) break;
        salt[out++] = (unsigned char)((digits[group + 1] & 0x0f) << 4 | digits[group + 2] >> 2);
        salt[out++] = (unsigned char)((digits[group + 2] & 0x03) << 6 | digits[group + 3]);
    }
    return true;
}

// The 60-character hash of `password` with `salt` and `cost`, written to
// `out` (61 bytes with the NUL), with "$2<variant>$" in front.
static void qiq_bcrypt(const char *password, const unsigned char salt[16], int cost, char variant, char out[61]) {
    // The key: the password and its NUL, repeated to fill 18 words.
    // crypt_blowfish also works out the words an old bug (sign extension of
    // bytes >= 0x80) gave; for "$2a$", where that bug and the right answer
    // coincide in a way that matters, it flips a bit of the first P word so
    // that the two can't be confused.
    uint32_t key[18];
    uint32_t sign = 0, diff = 0;
    const char *cursor = password;
    for (int word = 0; word < 18; word++) {
        uint32_t correct = 0, buggy = 0;
        for (int byte = 0; byte < 4; byte++) {
            correct = correct << 8 | (unsigned char)*cursor;
            buggy = buggy << 8 | (uint32_t)(int32_t)(signed char)*cursor;
            if (byte != 0) sign |= buggy & 0x80;
            cursor = *cursor == 0 ? password : cursor + 1;
        }
        diff |= correct ^ buggy;
        key[word] = correct;
    }
    diff |= diff >> 16;
    diff &= 0xffff;
    diff += 0xffff;
    uint32_t safety = variant == 'a' ? 0x10000 : 0;
    sign <<= 9;
    sign &= ~diff & safety;

    uint32_t salt_words[4];
    for (int word = 0; word < 4; word++) {
        salt_words[word] = (uint32_t)salt[word * 4] << 24 | (uint32_t)salt[word * 4 + 1] << 16
                         | (uint32_t)salt[word * 4 + 2] << 8 | salt[word * 4 + 3];
    }

    QiqBlowfish *state = malloc(sizeof *state);
    if (state == NULL) qiq_fatal("out of memory");
    memcpy(state->s, qiq_blowfish_s, sizeof state->s);
    for (int word = 0; word < 18; word++) state->p[word] = qiq_blowfish_p[word] ^ key[word];
    state->p[0] ^= sign;
    qiq_blowfish_mix(state, salt_words);
    // The expensive part: 2^cost rounds of mixing in the key, then the salt.
    for (uint64_t round = 0; round < (UINT64_C(1) << cost); round++) {
        for (int word = 0; word < 18; word++) state->p[word] ^= key[word];
        qiq_blowfish_mix(state, NULL);
        for (int word = 0; word < 18; word++) state->p[word] ^= salt_words[word % 4];
        qiq_blowfish_mix(state, NULL);
    }
    // Encrypt "OrpheanBeholderScryDoubt" 64 times.
    uint32_t text[6] = {0x4f727068, 0x65616e42, 0x65686f6c, 0x64657253, 0x63727944, 0x6f756274};
    for (int pass = 0; pass < 64; pass++) {
        for (int block = 0; block < 6; block += 2) qiq_blowfish_encrypt(state, &text[block], &text[block + 1]);
    }
    memset(state, 0, sizeof *state);
    free(state);
    unsigned char digest[24];
    for (int word = 0; word < 6; word++) {
        digest[word * 4] = (unsigned char)(text[word] >> 24);
        digest[word * 4 + 1] = (unsigned char)(text[word] >> 16);
        digest[word * 4 + 2] = (unsigned char)(text[word] >> 8);
        digest[word * 4 + 3] = (unsigned char)text[word];
    }
    memset(key, 0, sizeof key);
    out[0] = '$';
    out[1] = '2';
    out[2] = variant;
    out[3] = '$';
    out[4] = (char)('0' + cost / 10);
    out[5] = (char)('0' + cost % 10);
    out[6] = '$';
    qiq_bcrypt_encode(salt, 16, out + 7);
    qiq_bcrypt_encode(digest, 23, out + 29);   // bcrypt keeps 23 of the 24 bytes
    out[60] = '\0';
}

// Fills `out` with `length` random bytes from the kernel; false if there's
// no source of them. It doesn't throw, so Mbed TLS can call it (through
// qiq_crypto_random) in the middle of an operation.
static bool qiq_try_random_bytes(unsigned char *out, size_t length) {
    size_t done = 0;
    while (done < length) {
        ssize_t got = getrandom(out + done, length - done, 0);
        if (got > 0) {
            done += (size_t)got;
        } else if (got < 0 && errno != EINTR) {
            // Kernels before 3.17 have no getrandom.
            int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            while (done < length) {
                ssize_t read_count = read(fd, out + done, length - done);
                if (read_count > 0) done += (size_t)read_count;
                else if (read_count < 0 && errno == EINTR) continue;
                else {
                    close(fd);
                    return false;
                }
            }
            close(fd);
        }
    }
    return true;
}

// `length` random bytes from the kernel, for `caller`'s errors (also used
// by random_int and random_double in math.c).
void qiq_random_bytes(unsigned char *out, size_t length, const char *caller) {
    if (!qiq_try_random_bytes(out, length)) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: no source of random numbers", caller);
}

QIQ_GUARDED(char *, qiq_stdlib_bcrypt_hash, NULL, (const char *password, int64_t cost), (password, cost)) {
    qiq_require_text("bcrypt_hash", password, "password");
    if (cost < 4 || cost > 31) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "bcrypt_hash: the cost must be 4 to 31, found %lld", (long long)cost);
    // bcrypt only uses the first 72 bytes; rather than ignore the rest, as
    // PHP does, say so.
    if (strlen(password) > 72) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "bcrypt_hash: bcrypt only uses the first 72 bytes of a password, and this one is longer");
    }
    unsigned char salt[16];
    qiq_random_bytes(salt, sizeof salt, "bcrypt_hash");
    char hash[61];
    qiq_bcrypt(password, salt, (int)cost, 'y', hash);
    return qiq_string_from(hash, 60);
}

QIQ_GUARDED(bool, qiq_stdlib_bcrypt_verify, false, (const char *password, const char *hash), (password, hash)) {
    qiq_require_text("bcrypt_verify", password, "password");
    qiq_require_text("bcrypt_verify", hash, "hash");
    // "$2y$10$" (or 2a, 2b), 22 characters of salt, 31 of hash.
    if (strlen(hash) != 60 || hash[0] != '$' || hash[1] != '2' || strchr("ayb", hash[2]) == NULL || hash[2] == 0
        || hash[3] != '$' || hash[4] < '0' || hash[4] > '3' || hash[5] < '0' || hash[5] > '9' || hash[6] != '$') {
        return false;
    }
    int cost = (hash[4] - '0') * 10 + (hash[5] - '0');
    if (cost < 4 || cost > 31) return false;
    unsigned char salt[16];
    if (!qiq_bcrypt_decode_salt(hash + 7, salt)) return false;
    for (int index = 29; index < 60; index++) {
        if (qiq_bcrypt_digit(hash[index]) < 0) return false;
    }
    char computed[61];
    qiq_bcrypt(password, salt, cost, hash[2], computed);
    // Compared in constant time, so the time taken says nothing about how
    // much of the hash matched.
    unsigned char difference = 0;
    for (int index = 0; index < 60; index++) difference |= (unsigned char)(computed[index] ^ hash[index]);
    memset(computed, 0, sizeof computed);
    return difference == 0;
}

// ---------------------------------------------------------------------------
// random_bytes and hash_equals.

QIQ_GUARDED(void *, qiq_stdlib_random_bytes, NULL, (int64_t length), (length)) {
    if (length < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "random_bytes: the length must be 0 or more, found %lld", (long long)length);
    void *bytes = qiq_array_create(length, 1, 0);
    if (length > 0 && !qiq_try_random_bytes(QIQ_ARRAY_DATA(bytes), (size_t)length)) {
        qiq_release(bytes);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "random_bytes: no source of random numbers");
    }
    return bytes;
}

// Compares every byte of `given`, whatever the differences, so the time it
// takes depends only on the lengths, as PHP's hash_equals does.
QIQ_GUARDED(bool, qiq_stdlib_hash_equals, false, (const char *known, const char *given), (known, given)) {
    qiq_require_text("hash_equals", known, "known string");
    qiq_require_text("hash_equals", given, "given string");
    size_t known_length = strlen(known), given_length = strlen(given);
    unsigned char difference = known_length != given_length;
    for (size_t index = 0; index < given_length; index++) {
        unsigned char expected = known_length > 0 ? (unsigned char)known[index % known_length] : 0;
        difference |= (unsigned char)given[index] ^ expected;
    }
    return difference == 0;
}

// ---------------------------------------------------------------------------
// encrypt and decrypt: AES-256-GCM, which both hides the data and detects
// any change to it. What encrypt returns is
//
//   version (1 byte, 1) | nonce (12 bytes) | ciphertext | tag (16 bytes)
//
// with the version byte authenticated too (as GCM's associated data). The
// nonce is random, so the same data encrypts differently each time; with
// 96-bit random nonces a key is good for about 2^32 messages.

#include "mbedtls/gcm.h"
#include "mbedtls/platform_util.h"

#define QIQ_SEALED_VERSION 1
#define QIQ_SEALED_NONCE 12
#define QIQ_SEALED_TAG 16
#define QIQ_SEALED_OVERHEAD (1 + QIQ_SEALED_NONCE + QIQ_SEALED_TAG)

static const unsigned char *qiq_cipher_key(const char *function, void *key) {
    if (key == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the key is null (declared without a value)", function);
    if (QIQ_ARRAY_LENGTH(key) != 32) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: the key must be 32 bytes, such as random_bytes(32), found %lld",
                   function, (long long)QIQ_ARRAY_LENGTH(key));
    }
    return QIQ_ARRAY_DATA(key);
}

QIQ_GUARDED(void *, qiq_stdlib_encrypt, NULL, (void *key, void *data), (key, data)) {
    const unsigned char *secret = qiq_cipher_key("encrypt", key);
    if (data == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "encrypt: the data is null (declared without a value)");
    size_t length = (size_t)QIQ_ARRAY_LENGTH(data);
    void *sealed = qiq_array_create((int64_t)(length + QIQ_SEALED_OVERHEAD), 1, 0);
    unsigned char *out = QIQ_ARRAY_DATA(sealed);
    out[0] = QIQ_SEALED_VERSION;
    if (!qiq_try_random_bytes(out + 1, QIQ_SEALED_NONCE)) {
        qiq_release(sealed);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "encrypt: no source of random numbers");
    }
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int error = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, secret, 256);
    if (error == 0) {
        error = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, length, out + 1, QIQ_SEALED_NONCE, out, 1,
                                          QIQ_ARRAY_DATA(data), out + 1 + QIQ_SEALED_NONCE, QIQ_SEALED_TAG,
                                          out + 1 + QIQ_SEALED_NONCE + length);
    }
    mbedtls_gcm_free(&gcm);
    if (error != 0) {
        qiq_release(sealed);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "encrypt: encryption failed");
    }
    return sealed;
}

QIQ_GUARDED(void *, qiq_stdlib_decrypt, NULL, (void *key, void *sealed), (key, sealed)) {
    const unsigned char *secret = qiq_cipher_key("decrypt", key);
    if (sealed == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "decrypt: the data is null (declared without a value)");
    size_t length = (size_t)QIQ_ARRAY_LENGTH(sealed);
    const unsigned char *in = QIQ_ARRAY_DATA(sealed);
    if (length < QIQ_SEALED_OVERHEAD || in[0] != QIQ_SEALED_VERSION) {
        qiq_throw(QIQ_CRYPTO_EXCEPTION, "decrypt: this isn't data from encrypt");
    }
    size_t plain = length - QIQ_SEALED_OVERHEAD;
    void *result = qiq_array_create((int64_t)plain, 1, 0);
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int error = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, secret, 256);
    if (error == 0) {
        error = mbedtls_gcm_auth_decrypt(&gcm, plain, in + 1, QIQ_SEALED_NONCE, in, 1, in + 1 + QIQ_SEALED_NONCE + plain,
                                         QIQ_SEALED_TAG, in + 1 + QIQ_SEALED_NONCE, QIQ_ARRAY_DATA(result));
    }
    mbedtls_gcm_free(&gcm);
    if (error != 0) {
        qiq_release(result);
        if (error == MBEDTLS_ERR_GCM_AUTH_FAILED) {
            qiq_throw(QIQ_CRYPTO_EXCEPTION, "decrypt: the key is wrong, or the data was changed");
        }
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "decrypt: decryption failed");
    }
    return result;
}

// ---------------------------------------------------------------------------
// Keys for PrivateKey and PublicKey (stdlib/crypto.qiq): ECDSA on P-256 or
// RSA (2048 to 8192 bits), always with SHA-256, so a key's type decides the
// algorithm: ES256 or RS256 in JWT's names. A key object holds its DER
// encoding (a private key's, or a public key's SubjectPublicKeyInfo), which
// each call parses again, so there's no C state to free. ECDSA signatures
// are deterministic (RFC 6979) and written as the 64 bytes r | s, as JWT
// and WebCrypto use them, rather than DER.

#include "mbedtls/ecdsa.h"
#include "mbedtls/pk.h"
#include "mbedtls/psa_util.h"

// Mbed TLS's random number generator: the kernel's.
static int qiq_crypto_random(void *context, unsigned char *out, size_t length) {
    (void)context;
    return qiq_try_random_bytes(out, length) ? 0 : -1;
}

// NULL if `pk` is a key qiq supports, or else what's wrong with it.
static const char *qiq_key_check(const mbedtls_pk_context *pk) {
    switch (mbedtls_pk_get_type(pk)) {
    case MBEDTLS_PK_ECKEY:
    case MBEDTLS_PK_ECDSA:
        if (mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(*pk)) != MBEDTLS_ECP_DP_SECP256R1) {
            return "only P-256 (prime256v1) elliptic curve keys are supported";
        }
        return NULL;
    case MBEDTLS_PK_RSA: {
        size_t bits = mbedtls_pk_get_bitlen(pk);
        if (bits < 2048) return "RSA keys must have at least 2048 bits";
        return NULL;
    }
    default:
        return "only elliptic curve (P-256) and RSA keys are supported";
    }
}

// Parses a key (PEM text with its NUL, or DER) into `pk`: NULL, or what's
// wrong with it.
static const char *qiq_key_parse(mbedtls_pk_context *pk, const unsigned char *bytes, size_t length, bool private_key) {
    int error = private_key ? mbedtls_pk_parse_key(pk, bytes, length, NULL, 0, qiq_crypto_random, NULL)
                            : mbedtls_pk_parse_public_key(pk, bytes, length);
    if (error == MBEDTLS_ERR_PK_PASSWORD_REQUIRED || error == MBEDTLS_ERR_PK_PASSWORD_MISMATCH) {
        return "the key is encrypted with a password; decrypt it first, e.g. with openssl pkey";
    }
    if (error == MBEDTLS_ERR_PK_UNKNOWN_PK_ALG || error == MBEDTLS_ERR_PK_FEATURE_UNAVAILABLE) {
        return "only elliptic curve (P-256) and RSA keys are supported";
    }
    if (error != 0) {
        return private_key ? "this isn't a private key in PEM (\"-----BEGIN PRIVATE KEY-----\", or EC or RSA PRIVATE KEY)"
                           : "this isn't a public key in PEM (\"-----BEGIN PUBLIC KEY-----\")";
    }
    return qiq_key_check(pk);
}

// Loads a key object's DER into `pk`, throwing (with `pk` freed) if it
// isn't one.
static void qiq_key_open(const char *function, mbedtls_pk_context *pk, void *der, bool private_key) {
    if (der == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the key is null", function);
    const char *failure = qiq_key_parse(pk, QIQ_ARRAY_DATA(der), (size_t)QIQ_ARRAY_LENGTH(der), private_key);
    if (failure != NULL) {
        mbedtls_pk_free(pk);
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: %s", function, failure);
    }
}

// Room for any key's DER or PEM: an 8192-bit RSA private key is under 5 KB
// of DER and 7 KB of PEM.
#define QIQ_KEY_BUFFER 16384

// `pk`'s private key (or its public key) as DER, a new byte[]; frees `pk`.
static void *qiq_key_der(const char *function, mbedtls_pk_context *pk, bool private_key) {
    unsigned char *buffer = malloc(QIQ_KEY_BUFFER);
    if (buffer == NULL) qiq_fatal("out of memory");
    // Both write at the end of the buffer.
    int length = private_key ? mbedtls_pk_write_key_der(pk, buffer, QIQ_KEY_BUFFER)
                             : mbedtls_pk_write_pubkey_der(pk, buffer, QIQ_KEY_BUFFER);
    mbedtls_pk_free(pk);
    void *der = NULL;
    if (length > 0) {
        der = qiq_array_create(length, 1, 0);
        memcpy(QIQ_ARRAY_DATA(der), buffer + QIQ_KEY_BUFFER - length, (size_t)length);
    }
    mbedtls_platform_zeroize(buffer, QIQ_KEY_BUFFER);
    free(buffer);
    if (der == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the key couldn't be written", function);
    return der;
}

// `pk`'s private key (or its public key) as PEM, a new string; frees `pk`.
static char *qiq_key_pem(const char *function, mbedtls_pk_context *pk, bool private_key) {
    unsigned char *buffer = malloc(QIQ_KEY_BUFFER);
    if (buffer == NULL) qiq_fatal("out of memory");
    int error = private_key ? mbedtls_pk_write_key_pem(pk, buffer, QIQ_KEY_BUFFER)
                            : mbedtls_pk_write_pubkey_pem(pk, buffer, QIQ_KEY_BUFFER);
    mbedtls_pk_free(pk);
    char *pem = error == 0 ? qiq_string_from((const char *)buffer, strlen((const char *)buffer)) : NULL;
    mbedtls_platform_zeroize(buffer, QIQ_KEY_BUFFER);
    free(buffer);
    if (pem == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the key couldn't be written", function);
    return pem;
}

// A new P-256 private key, as DER.
QIQ_GUARDED(void *, qiq_stdlib___key_generate, NULL, (void), ()) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int error = mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (error == 0) error = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk), qiq_crypto_random, NULL);
    if (error != 0) {
        mbedtls_pk_free(&pk);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "PrivateKey::generate: the key couldn't be made");
    }
    return qiq_key_der("PrivateKey::generate", &pk, true);
}

static void *qiq_key_from_pem(const char *function, const char *pem, bool private_key) {
    qiq_require_text(function, pem, "PEM text");
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    // PEM is parsed with its NUL, which tells Mbed TLS it's text.
    const char *failure = qiq_key_parse(&pk, (const unsigned char *)pem, strlen(pem) + 1, private_key);
    if (failure != NULL) {
        mbedtls_pk_free(&pk);
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: %s", function, failure);
    }
    return qiq_key_der(function, &pk, private_key);
}

QIQ_GUARDED(void *, qiq_stdlib___key_private_from_pem, NULL, (const char *pem), (pem)) {
    return qiq_key_from_pem("PrivateKey::fromPem", pem, true);
}

QIQ_GUARDED(void *, qiq_stdlib___key_public_from_pem, NULL, (const char *pem), (pem)) {
    return qiq_key_from_pem("PublicKey::fromPem", pem, false);
}

QIQ_GUARDED(char *, qiq_stdlib___key_private_pem, NULL, (void *der), (der)) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("PrivateKey::toPem", &pk, der, true);
    return qiq_key_pem("PrivateKey::toPem", &pk, true);
}

QIQ_GUARDED(char *, qiq_stdlib___key_public_pem, NULL, (void *der), (der)) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("PublicKey::toPem", &pk, der, false);
    return qiq_key_pem("PublicKey::toPem", &pk, false);
}

// A private key's public key, as DER.
QIQ_GUARDED(void *, qiq_stdlib___key_public, NULL, (void *der), (der)) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("PrivateKey::publicKey", &pk, der, true);
    return qiq_key_der("PrivateKey::publicKey", &pk, false);
}

// "EC" or "RSA".
QIQ_GUARDED(char *, qiq_stdlib___key_type, NULL, (void *der, bool private_key), (der, private_key)) {
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("type", &pk, der, private_key);
    bool rsa = mbedtls_pk_get_type(&pk) == MBEDTLS_PK_RSA;
    mbedtls_pk_free(&pk);
    return qiq_string_from(rsa ? "RSA" : "EC", rsa ? 3 : 2);
}

static void qiq_sha256(const char *function, void *data, unsigned char digest[32]) {
    if (data == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the data is null (declared without a value)", function);
    if (mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), QIQ_ARRAY_DATA(data), (size_t)QIQ_ARRAY_LENGTH(data), digest) != 0) {
        qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: hashing failed", function);
    }
}

QIQ_GUARDED(void *, qiq_stdlib___key_sign, NULL, (void *der, void *data), (der, data)) {
    unsigned char digest[32];
    qiq_sha256("sign", data, digest);
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("sign", &pk, der, true);
    bool ec = mbedtls_pk_get_type(&pk) != MBEDTLS_PK_RSA;
    unsigned char signature[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
    size_t length = 0;
    int error = mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, digest, sizeof digest, signature, sizeof signature, &length,
                                qiq_crypto_random, NULL);
    mbedtls_pk_free(&pk);
    if (error == 0 && ec) {
        unsigned char raw[64];
        size_t raw_length = 0;
        error = mbedtls_ecdsa_der_to_raw(256, signature, length, raw, sizeof raw, &raw_length);
        memcpy(signature, raw, raw_length);
        length = raw_length;
    }
    if (error != 0) qiq_throw(QIQ_RUNTIME_EXCEPTION, "sign: signing failed");
    void *result = qiq_array_create((int64_t)length, 1, 0);
    memcpy(QIQ_ARRAY_DATA(result), signature, length);
    return result;
}

QIQ_GUARDED(bool, qiq_stdlib___key_verify, false, (void *der, void *data, void *signature), (der, data, signature)) {
    unsigned char digest[32];
    qiq_sha256("verify", data, digest);
    if (signature == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "verify: the signature is null (declared without a value)");
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    qiq_key_open("verify", &pk, der, false);
    const unsigned char *given = QIQ_ARRAY_DATA(signature);
    size_t length = (size_t)QIQ_ARRAY_LENGTH(signature);
    bool valid = false;
    if (mbedtls_pk_get_type(&pk) == MBEDTLS_PK_RSA) {
        valid = length > 0 && mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, sizeof digest, given, length) == 0;
    } else if (length == 64) {
        unsigned char encoded[MBEDTLS_ECDSA_MAX_LEN];
        size_t encoded_length = 0;
        valid = mbedtls_ecdsa_raw_to_der(256, given, length, encoded, sizeof encoded, &encoded_length) == 0
             && mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, sizeof digest, encoded, encoded_length) == 0;
    }
    mbedtls_pk_free(&pk);
    return valid;
}

// ---------------------------------------------------------------------------
// Sealed boxes, for SealingKey and SealingPublicKey (stdlib/crypto.qiq):
// data encrypted to a public key, so only the private key can read it,
// safe against quantum computers as well as today's. It's HPKE (RFC 9180)
// in base mode with
//
//   KEM:  X-Wing (draft-connolly-cfrg-xwing-kem, HPKE KEM 0x647a), the
//         hybrid of X25519 and ML-KEM-768 (FIPS 203): as secure as the
//         stronger of the two;
//   KDF:  HKDF-SHA256 (0x0001);
//   AEAD: AES-256-GCM (0x0002);
//
// with an empty info and the version byte as the associated data. What
// seal returns is
//
//   version (1 byte, 1) | X-Wing ciphertext (1120 bytes) | ciphertext | tag (16 bytes)
//
// A private key is X-Wing's 32-byte seed, and a public key its 1216 bytes
// (ML-KEM-768's 1184, then X25519's 32).

#include "mbedtls/ecp.h"
#include "mbedtls/hkdf.h"
#include "mlkem/qiq_mlkem.h"

#define QIQ_XWING_SEED 32
#define QIQ_XWING_PUBLIC (QIQ_MLKEM768_PUBLIC + 32)
#define QIQ_XWING_CIPHERTEXT (QIQ_MLKEM768_CIPHERTEXT + 32)
#define QIQ_BOX_VERSION 1
#define QIQ_BOX_OVERHEAD (1 + QIQ_XWING_CIPHERTEXT + 16)

// X25519(scalar, point) (RFC 7748), into `out`; false for a point Mbed TLS
// rejects (one of small order, whose result would be all zeros).
static bool qiq_x25519(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32]) {
    mbedtls_ecp_group group;
    mbedtls_ecp_point input, result;
    mbedtls_mpi k;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&input);
    mbedtls_ecp_point_init(&result);
    mbedtls_mpi_init(&k);
    unsigned char clamped[32];
    memcpy(clamped, scalar, 32);
    clamped[0] &= 248;
    clamped[31] &= 127;
    clamped[31] |= 64;
    size_t length = 0;
    int error = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_CURVE25519);
    if (error == 0) error = mbedtls_mpi_read_binary_le(&k, clamped, 32);
    // Reading the point ignores its top bit, as RFC 7748 says to.
    if (error == 0) error = mbedtls_ecp_point_read_binary(&group, &input, point, 32);
    if (error == 0) error = mbedtls_ecp_mul(&group, &result, &k, &input, qiq_crypto_random, NULL);
    if (error == 0) error = mbedtls_ecp_point_write_binary(&group, &result, MBEDTLS_ECP_PF_UNCOMPRESSED, &length, out, 32);
    mbedtls_platform_zeroize(clamped, sizeof clamped);
    mbedtls_mpi_free(&k);
    mbedtls_ecp_point_free(&result);
    mbedtls_ecp_point_free(&input);
    mbedtls_ecp_group_free(&group);
    return error == 0 && length == 32;
}

static const unsigned char qiq_x25519_base[32] = {9};

// X-Wing's keys, expanded from the seed: ML-KEM-768's secret key, X25519's
// secret key, and the public key (ML-KEM-768's, then X25519's).
typedef struct {
    unsigned char mlkem_secret[QIQ_MLKEM768_SECRET];
    unsigned char x25519_secret[32];
    unsigned char public_key[QIQ_XWING_PUBLIC];
} QiqXWingKey;

static bool qiq_xwing_expand(QiqXWingKey *key, const unsigned char seed[QIQ_XWING_SEED]) {
    unsigned char expanded[96];
    qiq_shake256(expanded, sizeof expanded, seed, QIQ_XWING_SEED);
    bool ok = qiq_mlkem768_keypair_derand(key->public_key, key->mlkem_secret, expanded) == 0;
    memcpy(key->x25519_secret, expanded + 64, 32);
    ok = ok && qiq_x25519(key->public_key + QIQ_MLKEM768_PUBLIC, key->x25519_secret, qiq_x25519_base);
    mbedtls_platform_zeroize(expanded, sizeof expanded);
    return ok;
}

static void qiq_xwing_key_free(QiqXWingKey *key) {
    mbedtls_platform_zeroize(key, sizeof *key);
}

// SHA3-256(ss_M | ss_X | ct_X | pk_X | XWingLabel).
static void qiq_xwing_combine(unsigned char shared[32], const unsigned char mlkem_shared[32],
                              const unsigned char x25519_shared[32], const unsigned char x25519_ciphertext[32],
                              const unsigned char x25519_public[32]) {
    static const unsigned char label[6] = {0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c};
    unsigned char input[32 * 4 + sizeof label];
    memcpy(input, mlkem_shared, 32);
    memcpy(input + 32, x25519_shared, 32);
    memcpy(input + 64, x25519_ciphertext, 32);
    memcpy(input + 96, x25519_public, 32);
    memcpy(input + 128, label, sizeof label);
    qiq_sha3_256(shared, input, sizeof input);
    mbedtls_platform_zeroize(input, sizeof input);
}

// X-Wing's EncapsulateDerand: the shared secret and ciphertext for
// `public_key`, from 64 random bytes. False if the key isn't valid.
static bool qiq_xwing_encapsulate(unsigned char shared[32], unsigned char ciphertext[QIQ_XWING_CIPHERTEXT],
                                  const unsigned char public_key[QIQ_XWING_PUBLIC], const unsigned char seed[64]) {
    const unsigned char *x25519_public = public_key + QIQ_MLKEM768_PUBLIC;
    unsigned char *x25519_ciphertext = ciphertext + QIQ_MLKEM768_CIPHERTEXT;
    unsigned char mlkem_shared[32], x25519_shared[32];
    bool ok = qiq_mlkem768_enc_derand(ciphertext, mlkem_shared, public_key, seed) == 0
           && qiq_x25519(x25519_ciphertext, seed + 32, qiq_x25519_base)
           && qiq_x25519(x25519_shared, seed + 32, x25519_public);
    if (ok) qiq_xwing_combine(shared, mlkem_shared, x25519_shared, x25519_ciphertext, x25519_public);
    mbedtls_platform_zeroize(mlkem_shared, sizeof mlkem_shared);
    mbedtls_platform_zeroize(x25519_shared, sizeof x25519_shared);
    return ok;
}

// X-Wing's Decapsulate. False only for an X25519 part Mbed TLS rejects: a
// changed ML-KEM part gives a different secret, which the AEAD then
// rejects.
static bool qiq_xwing_decapsulate(unsigned char shared[32], const unsigned char ciphertext[QIQ_XWING_CIPHERTEXT],
                                  const QiqXWingKey *key) {
    const unsigned char *x25519_ciphertext = ciphertext + QIQ_MLKEM768_CIPHERTEXT;
    unsigned char mlkem_shared[32], x25519_shared[32];
    bool ok = qiq_mlkem768_dec(mlkem_shared, ciphertext, key->mlkem_secret) == 0
           && qiq_x25519(x25519_shared, key->x25519_secret, x25519_ciphertext);
    if (ok) qiq_xwing_combine(shared, mlkem_shared, x25519_shared, x25519_ciphertext, key->public_key + QIQ_MLKEM768_PUBLIC);
    mbedtls_platform_zeroize(mlkem_shared, sizeof mlkem_shared);
    mbedtls_platform_zeroize(x25519_shared, sizeof x25519_shared);
    return ok;
}

// HPKE's suite: KEM X-Wing, KDF HKDF-SHA256, AEAD AES-256-GCM.
static const unsigned char qiq_hpke_suite[10] = {'H', 'P', 'K', 'E', 0x64, 0x7a, 0x00, 0x01, 0x00, 0x02};

// LabeledExtract(salt, label, ikm), into `out` (32 bytes).
static int qiq_hpke_extract(unsigned char out[32], const unsigned char *salt, size_t salt_length, const char *label,
                            const unsigned char *ikm, size_t ikm_length) {
    unsigned char input[7 + sizeof qiq_hpke_suite + 32 + 32];
    size_t label_length = strlen(label), length = 0;
    memcpy(input, "HPKE-v1", 7);
    length += 7;
    memcpy(input + length, qiq_hpke_suite, sizeof qiq_hpke_suite);
    length += sizeof qiq_hpke_suite;
    memcpy(input + length, label, label_length);
    length += label_length;
    if (ikm_length > 0) memcpy(input + length, ikm, ikm_length);
    length += ikm_length;
    int error = mbedtls_hkdf_extract(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), salt, salt_length, input, length, out);
    mbedtls_platform_zeroize(input, sizeof input);
    return error;
}

// LabeledExpand(prk, label, info, length), into `out`.
static int qiq_hpke_expand(unsigned char *out, size_t out_length, const unsigned char prk[32], const char *label,
                           const unsigned char *info, size_t info_length) {
    unsigned char input[2 + 7 + sizeof qiq_hpke_suite + 32 + 65];
    size_t label_length = strlen(label), length = 0;
    input[length++] = (unsigned char)(out_length >> 8);
    input[length++] = (unsigned char)out_length;
    memcpy(input + length, "HPKE-v1", 7);
    length += 7;
    memcpy(input + length, qiq_hpke_suite, sizeof qiq_hpke_suite);
    length += sizeof qiq_hpke_suite;
    memcpy(input + length, label, label_length);
    length += label_length;
    memcpy(input + length, info, info_length);
    length += info_length;
    return mbedtls_hkdf_expand(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), prk, 32, input, length, out, out_length);
}

// HPKE's KeyScheduleS/R in base mode, with an empty info: the AEAD's key
// and its nonce for the first (and only) message.
static bool qiq_hpke_key_schedule(unsigned char key[32], unsigned char nonce[12], const unsigned char shared[32]) {
    unsigned char context[1 + 32 + 32], secret[32];
    context[0] = 0x00;   // mode_base
    int error = qiq_hpke_extract(context + 1, NULL, 0, "psk_id_hash", NULL, 0);
    if (error == 0) error = qiq_hpke_extract(context + 33, NULL, 0, "info_hash", NULL, 0);
    if (error == 0) error = qiq_hpke_extract(secret, shared, 32, "secret", NULL, 0);
    if (error == 0) error = qiq_hpke_expand(key, 32, secret, "key", context, sizeof context);
    if (error == 0) error = qiq_hpke_expand(nonce, 12, secret, "base_nonce", context, sizeof context);
    mbedtls_platform_zeroize(secret, sizeof secret);
    return error == 0;
}

static bool qiq_gcm(int mode, const unsigned char key[32], const unsigned char nonce[12], const unsigned char *aad,
                    size_t aad_length, const unsigned char *in, size_t length, unsigned char *out, unsigned char tag[16]) {
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int error = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (error == 0 && mode == MBEDTLS_GCM_ENCRYPT) {
        error = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, length, nonce, 12, aad, aad_length, in, out, 16, tag);
    } else if (error == 0) {
        error = mbedtls_gcm_auth_decrypt(&gcm, length, nonce, 12, aad, aad_length, tag, 16, in, out);
    }
    mbedtls_gcm_free(&gcm);
    return error == 0;
}

static const unsigned char *qiq_box_seed(const char *function, void *seed) {
    if (seed == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the key is null", function);
    if (QIQ_ARRAY_LENGTH(seed) != QIQ_XWING_SEED) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: a sealing key is %d bytes, found %lld", function, QIQ_XWING_SEED,
                   (long long)QIQ_ARRAY_LENGTH(seed));
    }
    return QIQ_ARRAY_DATA(seed);
}

// The public key of the private key `seed`.
QIQ_GUARDED(void *, qiq_stdlib___box_public, NULL, (void *seed), (seed)) {
    const unsigned char *bytes = qiq_box_seed("SealingKey::publicKey", seed);
    QiqXWingKey *key = malloc(sizeof *key);
    if (key == NULL) qiq_fatal("out of memory");
    bool ok = qiq_xwing_expand(key, bytes);
    void *result = NULL;
    if (ok) {
        result = qiq_array_create(QIQ_XWING_PUBLIC, 1, 0);
        memcpy(QIQ_ARRAY_DATA(result), key->public_key, QIQ_XWING_PUBLIC);
    }
    qiq_xwing_key_free(key);
    free(key);
    if (!ok) qiq_throw(QIQ_RUNTIME_EXCEPTION, "SealingKey::publicKey: the key couldn't be made");
    return result;
}

// Whether `public_key` is an X-Wing public key: the right length, an
// ML-KEM-768 key that passes FIPS 203's check, and an X25519 key Mbed TLS
// accepts (not of small order).
QIQ_GUARDED(bool, qiq_stdlib___box_public_valid, false, (void *public_key), (public_key)) {
    if (public_key == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "SealingPublicKey::fromBytes: the key is null");
    if (QIQ_ARRAY_LENGTH(public_key) != QIQ_XWING_PUBLIC) return false;
    const unsigned char *bytes = QIQ_ARRAY_DATA(public_key);
    unsigned char scalar[32] = {1}, out[32];
    return qiq_mlkem768_check_public(bytes) == 0 && qiq_x25519(out, scalar, bytes + QIQ_MLKEM768_PUBLIC);
}

QIQ_GUARDED(void *, qiq_stdlib___box_seal, NULL, (void *public_key, void *data), (public_key, data)) {
    if (public_key == NULL || QIQ_ARRAY_LENGTH(public_key) != QIQ_XWING_PUBLIC) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "seal: this isn't a sealing public key");
    }
    if (data == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "seal: the data is null (declared without a value)");
    size_t length = (size_t)QIQ_ARRAY_LENGTH(data);
    void *sealed = qiq_array_create((int64_t)(length + QIQ_BOX_OVERHEAD), 1, 0);
    unsigned char *out = QIQ_ARRAY_DATA(sealed);
    out[0] = QIQ_BOX_VERSION;
    unsigned char seed[64], shared[32], key[32], nonce[12];
    bool random = qiq_try_random_bytes(seed, sizeof seed);
    bool ok = random && qiq_xwing_encapsulate(shared, out + 1, QIQ_ARRAY_DATA(public_key), seed)
           && qiq_hpke_key_schedule(key, nonce, shared)
           && qiq_gcm(MBEDTLS_GCM_ENCRYPT, key, nonce, out, 1, QIQ_ARRAY_DATA(data), length, out + 1 + QIQ_XWING_CIPHERTEXT,
                      out + 1 + QIQ_XWING_CIPHERTEXT + length);
    mbedtls_platform_zeroize(seed, sizeof seed);
    mbedtls_platform_zeroize(shared, sizeof shared);
    mbedtls_platform_zeroize(key, sizeof key);
    if (!ok) {
        qiq_release(sealed);
        if (!random) qiq_throw(QIQ_RUNTIME_EXCEPTION, "seal: no source of random numbers");
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "seal: this isn't a valid sealing public key");
    }
    return sealed;
}

QIQ_GUARDED(void *, qiq_stdlib___box_open, NULL, (void *seed, void *sealed), (seed, sealed)) {
    const unsigned char *bytes = qiq_box_seed("open", seed);
    if (sealed == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "open: the data is null (declared without a value)");
    size_t length = (size_t)QIQ_ARRAY_LENGTH(sealed);
    const unsigned char *in = QIQ_ARRAY_DATA(sealed);
    if (length < QIQ_BOX_OVERHEAD || in[0] != QIQ_BOX_VERSION) qiq_throw(QIQ_CRYPTO_EXCEPTION, "open: this isn't data from seal");
    size_t plain = length - QIQ_BOX_OVERHEAD;
    void *result = qiq_array_create((int64_t)plain, 1, 0);
    QiqXWingKey *key = malloc(sizeof *key);
    if (key == NULL) qiq_fatal("out of memory");
    unsigned char shared[32], aead_key[32], nonce[12];
    bool expanded = qiq_xwing_expand(key, bytes);
    bool ok = expanded && qiq_xwing_decapsulate(shared, in + 1, key) && qiq_hpke_key_schedule(aead_key, nonce, shared)
           && qiq_gcm(MBEDTLS_GCM_DECRYPT, aead_key, nonce, in, 1, in + 1 + QIQ_XWING_CIPHERTEXT, plain,
                      QIQ_ARRAY_DATA(result), (unsigned char *)in + 1 + QIQ_XWING_CIPHERTEXT + plain);
    qiq_xwing_key_free(key);
    free(key);
    mbedtls_platform_zeroize(shared, sizeof shared);
    mbedtls_platform_zeroize(aead_key, sizeof aead_key);
    if (!ok) {
        qiq_release(result);
        if (!expanded) qiq_throw(QIQ_RUNTIME_EXCEPTION, "open: the key couldn't be used");
        qiq_throw(QIQ_CRYPTO_EXCEPTION, "open: the key is wrong, or the data was changed");
    }
    return result;
}

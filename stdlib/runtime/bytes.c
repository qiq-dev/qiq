// std/bytes: copying runs of bytes, and converting between bytes and
// numbers.
//
// copy_bytes and repeat_bytes are called for every few bytes by
// decompressors, so their common case has no exception guard: only the
// errors, in functions of their own, need one. Both kinds of processor qiq
// builds for are little-endian.
#include <string.h>

#include "qiq_runtime.h"

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "std/bytes needs a little-endian processor");

// Whether [at, at + length) is within `bytes`.
static inline bool qiq_bytes_within(void *bytes, int64_t at, int64_t length) {
    return bytes != NULL && at >= 0 && length >= 0 && at <= QIQ_ARRAY_LENGTH(bytes) && length <= QIQ_ARRAY_LENGTH(bytes) - at;
}

static void qiq_check_bytes(const char *caller, void *bytes, int64_t at, int64_t length) {
    if (bytes == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the array is null", caller);
    if (length < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: the length must not be negative, found %lld", caller, (long long)length);
    if (!qiq_bytes_within(bytes, at, length)) {
        qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "%s: %lld bytes from %lld are outside an array of length %lld", caller,
                   (long long)length, (long long)at, (long long)QIQ_ARRAY_LENGTH(bytes));
    }
}

__attribute__((noinline, cold)) void qiq_copy_bytes_failed(void *from, int64_t start, void *to, int64_t at, int64_t length);
QIQ_GUARDED_VOID(qiq_copy_bytes_failed, (void *from, int64_t start, void *to, int64_t at, int64_t length), (from, start, to, at, length)) {
    qiq_check_bytes("copy_bytes", from, start, length);
    qiq_check_bytes("copy_bytes", to, at, length);
}

// memmove, without a call for the short lengths decompressors mostly copy:
// everything is read before anything is written.
static inline void qiq_move_bytes(uint8_t *to, const uint8_t *from, size_t length) {
    if (length > 32) {
        memmove(to, from, length);
    } else if (length >= 16) {
        uint64_t a[2], b[2];
        memcpy(a, from, 16);
        memcpy(b, from + length - 16, 16);
        memcpy(to, a, 16);
        memcpy(to + length - 16, b, 16);
    } else if (length >= 8) {
        uint64_t a, b;
        memcpy(&a, from, 8);
        memcpy(&b, from + length - 8, 8);
        memcpy(to, &a, 8);
        memcpy(to + length - 8, &b, 8);
    } else if (length >= 4) {
        uint32_t a, b;
        memcpy(&a, from, 4);
        memcpy(&b, from + length - 4, 4);
        memcpy(to, &a, 4);
        memcpy(to + length - 4, &b, 4);
    } else if (length > 0) {
        uint8_t a = from[0], b = from[length / 2], c = from[length - 1];
        to[0] = a;
        to[length / 2] = b;
        to[length - 1] = c;
    }
}

void qiq_stdlib_copy_bytes(void *from, int64_t start, void *to, int64_t at, int64_t length) {
    if (__builtin_expect(!qiq_bytes_within(from, start, length) || !qiq_bytes_within(to, at, length), 0)) {
        qiq_copy_bytes_failed(from, start, to, at, length);
        return;
    }
    qiq_move_bytes((uint8_t *)QIQ_ARRAY_DATA(to) + at, (const uint8_t *)QIQ_ARRAY_DATA(from) + start, (size_t)length);
}

__attribute__((noinline, cold)) void qiq_repeat_bytes_failed(void *bytes, int64_t at, int64_t distance, int64_t length);
QIQ_GUARDED_VOID(qiq_repeat_bytes_failed, (void *bytes, int64_t at, int64_t distance, int64_t length), (bytes, at, distance, length)) {
    qiq_check_bytes("repeat_bytes", bytes, at, length);
    if (distance < 1) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "repeat_bytes: the distance must be at least 1, found %lld", (long long)distance);
    qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "repeat_bytes: there aren't %lld bytes before %lld", (long long)distance, (long long)at);
}

void qiq_stdlib_repeat_bytes(void *bytes, int64_t at, int64_t distance, int64_t length) {
    if (__builtin_expect(!qiq_bytes_within(bytes, at, length) || distance < 1 || distance > at, 0)) {
        qiq_repeat_bytes_failed(bytes, at, distance, length);
        return;
    }
    uint8_t *to = (uint8_t *)QIQ_ARRAY_DATA(bytes) + at;
    const uint8_t *from = to - distance;
    if (distance >= length) {
        qiq_move_bytes(to, from, (size_t)length);
        return;
    }
    // Each time round there's twice as much to copy from.
    int64_t done = 0;
    while (done < length) {
        int64_t part = distance + done < length - done ? distance + done : length - done;
        qiq_move_bytes(to + done, from, (size_t)part);
        done += part;
    }
}

// The bytes `count` numbers of `width` take; throws unless they're there.
static const uint8_t *qiq_number_bytes(const char *caller, void *bytes, int64_t at, int64_t count, int64_t width, bool real) {
    if (width != 8 && width != 4 && (real || (width != 2 && width != 1))) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: the width must be %s, found %lld", caller, real ? "4 or 8" : "1, 2, 4, or 8", (long long)width);
    }
    if (bytes == NULL) return NULL;
    if (count < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: the count must not be negative, found %lld", caller, (long long)count);
    if (at < 0 || at > QIQ_ARRAY_LENGTH(bytes) || count > (QIQ_ARRAY_LENGTH(bytes) - at) / width) {
        qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "%s: %lld numbers of %lld bytes from %lld are outside an array of length %lld", caller,
                   (long long)count, (long long)width, (long long)at, (long long)QIQ_ARRAY_LENGTH(bytes));
    }
    return (const uint8_t *)QIQ_ARRAY_DATA(bytes) + at;
}

// Loops for one width: `Type` has it, and SWAP turns its bytes round.
#define QIQ_READ_NUMBERS(Type, SWAP, Result, out, in, count, swapped, convert) \
    for (int64_t index = 0; index < (count); index++) {                        \
        Type value;                                                            \
        memcpy(&value, (in) + index * (int64_t)sizeof value, sizeof value);    \
        if (swapped) value = SWAP(value);                                      \
        ((Result *)(out))[index] = convert(value);                             \
    }

#define QIQ_SAME(value) (value)
#define QIQ_SIGNED_8(value) ((int8_t)(value))
#define QIQ_SIGNED_16(value) ((int16_t)(value))
#define QIQ_SIGNED_32(value) ((int32_t)(value))

static inline double qiq_float_of(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

QIQ_GUARDED(void *, qiq_stdlib_bytes_to_ints, NULL,
            (void *bytes, int64_t at, int64_t count, int64_t width, bool is_signed, bool big),
            (bytes, at, count, width, is_signed, big)) {
    const uint8_t *in = qiq_number_bytes("bytes_to_ints", bytes, at, count, width, false);
    if (in == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "bytes_to_ints: the array is null");
    void *array = qiq_array_create(count, 8, 0);
    int64_t *out = QIQ_ARRAY_DATA(array);
    if (width == 8) {
        if (big) QIQ_READ_NUMBERS(uint64_t, __builtin_bswap64, int64_t, out, in, count, true, QIQ_SAME)
        else memcpy(out, in, (size_t)count * 8);
    } else if (width == 4) {
        if (is_signed) QIQ_READ_NUMBERS(uint32_t, __builtin_bswap32, int64_t, out, in, count, big, QIQ_SIGNED_32)
        else QIQ_READ_NUMBERS(uint32_t, __builtin_bswap32, int64_t, out, in, count, big, QIQ_SAME)
    } else if (width == 2) {
        if (is_signed) QIQ_READ_NUMBERS(uint16_t, __builtin_bswap16, int64_t, out, in, count, big, QIQ_SIGNED_16)
        else QIQ_READ_NUMBERS(uint16_t, __builtin_bswap16, int64_t, out, in, count, big, QIQ_SAME)
    } else if (is_signed) {
        QIQ_READ_NUMBERS(uint8_t, QIQ_SAME, int64_t, out, in, count, false, QIQ_SIGNED_8)
    } else {
        QIQ_READ_NUMBERS(uint8_t, QIQ_SAME, int64_t, out, in, count, false, QIQ_SAME)
    }
    return array;
}

QIQ_GUARDED(void *, qiq_stdlib_bytes_to_doubles, NULL, (void *bytes, int64_t at, int64_t count, int64_t width, bool big),
            (bytes, at, count, width, big)) {
    const uint8_t *in = qiq_number_bytes("bytes_to_doubles", bytes, at, count, width, true);
    if (in == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "bytes_to_doubles: the array is null");
    void *array = qiq_array_create(count, 8, 0);
    void *out = QIQ_ARRAY_DATA(array);
    if (width == 8) {
        // As bits, which are the double's.
        if (big) QIQ_READ_NUMBERS(uint64_t, __builtin_bswap64, uint64_t, out, in, count, true, QIQ_SAME)
        else memcpy(out, in, (size_t)count * 8);
    } else {
        QIQ_READ_NUMBERS(uint32_t, __builtin_bswap32, double, out, in, count, big, qiq_float_of)
    }
    return array;
}

// The new array for `values`' bytes.
static void *qiq_bytes_for(const char *caller, void *values, int64_t width, bool real) {
    qiq_number_bytes(caller, NULL, 0, 0, width, real);
    if (values == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the array is null", caller);
    if (QIQ_ARRAY_LENGTH(values) > INT64_MAX / 16) qiq_fatal("array is too large");
    return qiq_array_create(QIQ_ARRAY_LENGTH(values) * width, 1, 0);
}

QIQ_GUARDED(void *, qiq_stdlib_ints_to_bytes, NULL, (void *values, int64_t width, bool big), (values, width, big)) {
    if (values != NULL && (width == 1 || width == 2 || width == 4)) {
        // Checked before the result is made, which a throw would leak.
        int64_t least = -((int64_t)1 << (width * 8 - 1)), most = ((int64_t)1 << (width * 8)) - 1;
        const int64_t *in = QIQ_ARRAY_DATA(values);
        for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(values); index++) {
            if (in[index] < least || in[index] > most) {
                qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "ints_to_bytes: %lld, at index %lld, doesn't fit in %lld byte%s",
                           (long long)in[index], (long long)index, (long long)width, width == 1 ? "" : "s");
            }
        }
    }
    void *array = qiq_bytes_for("ints_to_bytes", values, width, false);
    int64_t count = QIQ_ARRAY_LENGTH(values);
    const int64_t *in = QIQ_ARRAY_DATA(values);
    uint8_t *out = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < count; index++) {
        uint64_t value = (uint64_t)in[index];
        if (width == 1) {
            out[index] = (uint8_t)value;
        } else if (width == 2) {
            uint16_t part = big ? __builtin_bswap16((uint16_t)value) : (uint16_t)value;
            memcpy(out + index * 2, &part, 2);
        } else if (width == 4) {
            uint32_t part = big ? __builtin_bswap32((uint32_t)value) : (uint32_t)value;
            memcpy(out + index * 4, &part, 4);
        } else {
            if (big) value = __builtin_bswap64(value);
            memcpy(out + index * 8, &value, 8);
        }
    }
    return array;
}

QIQ_GUARDED(void *, qiq_stdlib_doubles_to_bytes, NULL, (void *values, int64_t width, bool big), (values, width, big)) {
    void *array = qiq_bytes_for("doubles_to_bytes", values, width, true);
    int64_t count = QIQ_ARRAY_LENGTH(values);
    const double *in = QIQ_ARRAY_DATA(values);
    uint8_t *out = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < count; index++) {
        if (width == 8) {
            uint64_t bits;
            memcpy(&bits, &in[index], 8);
            if (big) bits = __builtin_bswap64(bits);
            memcpy(out + index * 8, &bits, 8);
        } else {
            float narrow = (float)in[index];
            uint32_t bits;
            memcpy(&bits, &narrow, 4);
            if (big) bits = __builtin_bswap32(bits);
            memcpy(out + index * 4, &bits, 4);
        }
    }
    return array;
}

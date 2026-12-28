// Arrays. An array is a pointer to {int64 length; void *data; int64 capacity}
// followed by room for the elements it was created with (see
// QIQ_ARRAY_LENGTH and friends in qiq_runtime.h). `data` points to that room
// until the array grows past it; then the elements move to a separately
// allocated buffer that doubles as needed. The array's address never
// changes, so every variable that refers to it sees the same elements.
//
// Element sizes are 1 (bool, byte) or 8 (everything else). Indexes run from
// 0 to length - 1 with no gaps: removing an element shifts the later ones
// down, as with Python lists.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qiq_runtime.h"

// The Unicode code point of a char (a one-character UTF-8 string).
static int64_t qiq_code_point(const char *text) {
    const unsigned char *bytes = (const unsigned char *)text;
    if (bytes[0] < 0x80) return bytes[0];
    if ((bytes[0] & 0xe0) == 0xc0) return ((bytes[0] & 0x1f) << 6) | (bytes[1] & 0x3f);
    if ((bytes[0] & 0xf0) == 0xe0) return ((bytes[0] & 0x0f) << 12) | ((bytes[1] & 0x3f) << 6) | (bytes[2] & 0x3f);
    return ((int64_t)(bytes[0] & 0x07) << 18) | ((bytes[1] & 0x3f) << 12) | ((bytes[2] & 0x3f) << 6) | (bytes[3] & 0x3f);
}

void *qiq_array_create(int64_t count, int64_t element_size, int references) {
    if (count > (INT64_MAX - QIQ_ARRAY_INLINE - 64) / (element_size > 0 ? element_size : 1)) {
        qiq_fatal("array is too large");
    }
    // `references` is 1 when elements are references, plus
    // QIQ_CONTENTS_MAY_CYCLE.
    void *array = qiq_allocate((size_t)(QIQ_ARRAY_INLINE + count * element_size), QIQ_KIND_ARRAY,
                               (uint32_t)references & (QIQ_ELEMENTS_ARE_REFERENCES | QIQ_ELEMENTS_ARE_STRUCTS | QIQ_CONTENTS_MAY_CYCLE));
    if ((uint32_t)references & QIQ_ELEMENTS_ARE_STRUCTS) QIQ_HEADER(array)->hash = (uint32_t)references >> QIQ_STRUCT_ID_SHIFT;
    QIQ_ARRAY_LENGTH(array) = count;
    QIQ_ARRAY_DATA(array) = QIQ_ARRAY_INLINE_DATA(array);
    QIQ_ARRAY_CAPACITY(array) = count;
    return array;
}

void qiq_struct_elements_retain(const char *mask, void *data, int64_t count) {
    size_t slots = strlen(mask);
    uint64_t *element = data;
    for (int64_t index = 0; index < count; index++, element += slots) {
        for (size_t slot = 0; slot < slots; slot++) {
            if (mask[slot] != '0') qiq_retain((void *)(uintptr_t)element[slot]);
        }
    }
}

void qiq_struct_elements_release(const char *mask, void *data, int64_t count) {
    size_t slots = strlen(mask);
    uint64_t *element = data;
    for (int64_t index = 0; index < count; index++, element += slots) {
        for (size_t slot = 0; slot < slots; slot++) {
            if (mask[slot] != '0') qiq_release((void *)(uintptr_t)element[slot]);
        }
    }
}

// The flags to make another array of `array`'s elements with, as the
// compiler gives them to qiq_array_new.
static int32_t qiq_array_flags_of(void *array) {
    uint32_t flags = QIQ_HEADER(array)->flags;
    int32_t result = (int32_t)(flags & (QIQ_ELEMENTS_ARE_REFERENCES | QIQ_ELEMENTS_ARE_STRUCTS)) | (QIQ_MAYBE_CYCLIC(array) ? QIQ_CONTENTS_MAY_CYCLE : 0);
    if (flags & QIQ_ELEMENTS_ARE_STRUCTS) result |= (int32_t)(QIQ_HEADER(array)->hash << QIQ_STRUCT_ID_SHIFT);
    return result;
}

// Frees the buffer of an array that has grown (memory.c frees the rest).
void qiq_array_free_storage(void *array) {
    if (QIQ_ARRAY_DATA(array) != QIQ_ARRAY_INLINE_DATA(array)) qiq_storage_free(QIQ_ARRAY_DATA(array));
}

// `new type[count]` and array literals.
QIQ_GUARDED(void *, qiq_array_new, NULL, (int64_t count, int64_t element_size, int32_t references),
            (count, element_size, references)) {
    if (count < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "array size must not be negative, found %lld", (long long)count);
    return qiq_array_create(count, element_size, references);
}

static void *qiq_require_array(void *array) {
    if (array == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "array is null");
    return array;
}

// The array a variadic parameter gets from single values followed by a
// spread, `f(a, b, ...tail)`: `head` elements at the start for the compiled
// code to store the values in, then the elements of `tail` (with a reference
// to each, when they're references). One allocation; `tail` is unchanged.
QIQ_GUARDED(void *, qiq_array_with_tail, NULL, (int64_t head, void *tail, int64_t element_size, int32_t references),
            (head, tail, element_size, references)) {
    if (tail == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "the array spread with '...' is null");
    int64_t count = QIQ_ARRAY_LENGTH(tail);
    void *array = qiq_array_create(head + count, element_size, references);
    char *data = QIQ_ARRAY_DATA(array);
    memcpy(data + head * element_size, QIQ_ARRAY_DATA(tail), (size_t)(count * element_size));
    if ((uint32_t)references & QIQ_ELEMENTS_ARE_STRUCTS) {
        qiq_struct_elements_retain(QIQ_ARRAY_STRUCT_MASK(array), data + head * element_size, count);
    }
    if ((uint32_t)references & QIQ_ELEMENTS_ARE_REFERENCES) {
        void **elements = (void **)data;
        for (int64_t index = head; index < head + count; index++) {
            if (elements[index] != NULL) qiq_retain(elements[index]);
        }
    }
    return array;
}

// Length of an array, for foreach.
__attribute__((noinline, cold)) int64_t qiq_array_length_checked(void *array);
QIQ_GUARDED(int64_t, qiq_array_length_checked, 0, (void *array), (array)) {
    return QIQ_ARRAY_LENGTH(qiq_require_array(array));
}

// The common case of qiq_array_length_checked, without its exception guard, which
// only the errors need.
int64_t qiq_array_length(void *array) {
    if (__builtin_expect(array != NULL, 1)) return QIQ_ARRAY_LENGTH(array);
    return qiq_array_length_checked(array);
}

// Bounds check before reading or writing `array[index]`.
QIQ_GUARDED_VOID(qiq_array_check_index, (void *array, int64_t index), (array, index)) {
    int64_t length = QIQ_ARRAY_LENGTH(qiq_require_array(array));
    if (index < 0 || index >= length) {
        qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "index %lld is out of range for an array of length %lld",
                   (long long)index, (long long)length);
    }
}

// len() of an array.
__attribute__((noinline, cold)) int64_t qiq_len_array_checked(void *array);
QIQ_GUARDED(int64_t, qiq_len_array_checked, 0, (void *array), (array)) {
    if (array == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "len() of a null array");
    return QIQ_ARRAY_LENGTH(array);
}

// The common case of qiq_len_array_checked, without its exception guard, which
// only the errors need.
int64_t qiq_len_array(void *array) {
    if (__builtin_expect(array != NULL, 1)) return QIQ_ARRAY_LENGTH(array);
    return qiq_len_array_checked(array);
}

// ---------------------------------------------------------------------------
// Growing and shrinking. Values passed in are references the array takes
// over; values returned are references the caller takes over.

static uint64_t qiq_load(const void *data, int64_t index, int64_t size) {
    return size == 1 ? ((const uint8_t *)data)[index] : ((const uint64_t *)data)[index];
}

static void qiq_store(void *data, int64_t index, int64_t size, uint64_t value) {
    if (size == 1) {
        ((uint8_t *)data)[index] = (uint8_t)value;
    } else {
        ((uint64_t *)data)[index] = value;
    }
}

// Makes room for `needed` elements, doubling the capacity.
static void qiq_reserve(void *array, int64_t needed, int64_t size) {
    int64_t capacity = QIQ_ARRAY_CAPACITY(array);
    if (needed <= capacity) return;
    int64_t grown = capacity < 4 ? 4 : capacity;
    while (grown < needed) {
        if (grown > INT64_MAX / 2 / size) qiq_fatal("array is too large");
        grown *= 2;
    }
    void *data = QIQ_ARRAY_DATA(array);
    void *buffer;
    // Small buffers come from memory.c's lists, like values.
    if (data == QIQ_ARRAY_INLINE_DATA(array)) {
        buffer = qiq_storage_new((size_t)(grown * size));
        memcpy(buffer, data, (size_t)(QIQ_ARRAY_LENGTH(array) * size));
    } else {
        buffer = qiq_storage_grow(data, (size_t)(QIQ_ARRAY_LENGTH(array) * size), (size_t)(grown * size));
    }
    QIQ_ARRAY_DATA(array) = buffer;
    QIQ_ARRAY_CAPACITY(array) = grown;
}

// array_push(array, value), and `array[] = value`: adds to the end. An
// array with room is the common case, inlined into compiled code (the
// runtime is linked in before optimizing, as with qiq_retain); growing it,
// or a null array, goes to the guarded slow path.
__attribute__((noinline, cold)) void qiq_array_push_slow(void *array, int64_t size, uint64_t value);
QIQ_GUARDED_VOID(qiq_array_push_slow, (void *array, int64_t size, uint64_t value), (array, size, value)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    qiq_reserve(array, length + 1, size);
    qiq_store(QIQ_ARRAY_DATA(array), length, size, value);
    QIQ_ARRAY_LENGTH(array) = length + 1;
}

__attribute__((always_inline)) void qiq_array_push(void *array, int64_t size, uint64_t value) {
    if (__builtin_expect(array != NULL, 1)) {
        int64_t length = QIQ_ARRAY_LENGTH(array);
        if (__builtin_expect(length < QIQ_ARRAY_CAPACITY(array), 1)) {
            qiq_store(QIQ_ARRAY_DATA(array), length, size, value);
            QIQ_ARRAY_LENGTH(array) = length + 1;
            return;
        }
    }
    qiq_array_push_slow(array, size, value);
}

// array_pop(array): removes and returns the last element.
QIQ_GUARDED(uint64_t, qiq_array_pop, 0, (void *array, int64_t size), (array, size)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (length == 0) qiq_throw(QIQ_OUT_OF_RANGE_EXCEPTION, "array_pop: the array is empty");
    QIQ_ARRAY_LENGTH(array) = length - 1;
    return qiq_load(QIQ_ARRAY_DATA(array), length - 1, size);
}

// array_shift(array): removes and returns the first element; the rest move
// down one place.
QIQ_GUARDED(uint64_t, qiq_array_shift, 0, (void *array, int64_t size), (array, size)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (length == 0) qiq_throw(QIQ_OUT_OF_RANGE_EXCEPTION, "array_shift: the array is empty");
    char *data = QIQ_ARRAY_DATA(array);
    uint64_t first = qiq_load(data, 0, size);
    memmove(data, data + size, (size_t)((length - 1) * size));
    QIQ_ARRAY_LENGTH(array) = length - 1;
    return first;
}

// Inserts at `index` (0 to length), moving later elements up: array_unshift.
QIQ_GUARDED_VOID(qiq_array_insert, (void *array, int64_t size, int64_t index, uint64_t value), (array, size, index, value)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (index < 0 || index > length) {
        qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "index %lld is out of range for inserting into an array of length %lld",
                   (long long)index, (long long)length);
    }
    qiq_reserve(array, length + 1, size);
    char *data = QIQ_ARRAY_DATA(array);
    memmove(data + (index + 1) * size, data + index * size, (size_t)((length - index) * size));
    qiq_store(data, index, size, value);
    QIQ_ARRAY_LENGTH(array) = length + 1;
}

// For arrays of structs, whose elements are more than one slot: the same
// operations, moving elements by address. qiq_array_append_slot and
// qiq_array_insert_slot make room for an element and return where it goes;
// qiq_array_pop_into and qiq_array_shift_into copy the removed one to `out`.
QIQ_GUARDED(void *, qiq_array_append_slot, NULL, (void *array, int64_t size), (array, size)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    qiq_reserve(array, length + 1, size);
    QIQ_ARRAY_LENGTH(array) = length + 1;
    return (char *)QIQ_ARRAY_DATA(array) + length * size;
}

QIQ_GUARDED(void *, qiq_array_insert_slot, NULL, (void *array, int64_t size, int64_t index), (array, size, index)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (index < 0 || index > length) {
        qiq_throwf(QIQ_OUT_OF_RANGE_EXCEPTION, "index %lld is out of range for inserting into an array of length %lld",
                   (long long)index, (long long)length);
    }
    qiq_reserve(array, length + 1, size);
    char *data = QIQ_ARRAY_DATA(array);
    memmove(data + (index + 1) * size, data + index * size, (size_t)((length - index) * size));
    QIQ_ARRAY_LENGTH(array) = length + 1;
    return data + index * size;
}

QIQ_GUARDED_VOID(qiq_array_pop_into, (void *array, int64_t size, void *out), (array, size, out)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (length == 0) qiq_throw(QIQ_OUT_OF_RANGE_EXCEPTION, "array_pop: the array is empty");
    QIQ_ARRAY_LENGTH(array) = length - 1;
    memcpy(out, (char *)QIQ_ARRAY_DATA(array) + (length - 1) * size, (size_t)size);
}

QIQ_GUARDED_VOID(qiq_array_shift_into, (void *array, int64_t size, void *out), (array, size, out)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (length == 0) qiq_throw(QIQ_OUT_OF_RANGE_EXCEPTION, "array_shift: the array is empty");
    char *data = QIQ_ARRAY_DATA(array);
    memcpy(out, data, (size_t)size);
    memmove(data, data + size, (size_t)((length - 1) * size));
    QIQ_ARRAY_LENGTH(array) = length - 1;
}

// array_splice(array, offset, length, replacement), as in PHP: removes
// `length` elements from `offset` (all the rest when `has_length` is false),
// puts the elements of `replacement` (which may be null) in their place, and
// returns the removed elements as a new array. A negative offset counts from
// the end; a negative length leaves that many elements at the end.
QIQ_GUARDED(void *, qiq_array_splice, NULL,
            (void *array, int64_t size, int64_t offset, int64_t count, bool has_length, void *replacement),
            (array, size, offset, count, has_length, replacement)) {
    qiq_require_array(array);
    int64_t length = QIQ_ARRAY_LENGTH(array);
    if (offset < 0) offset = offset + length < 0 ? 0 : offset + length;
    if (offset > length) offset = length;
    if (!has_length) count = length - offset;
    if (count < 0) count = length - offset + count < 0 ? 0 : length - offset + count;
    if (count > length - offset) count = length - offset;

    uint32_t flags = QIQ_HEADER(array)->flags;
    char *data = QIQ_ARRAY_DATA(array);
    // The removed elements move to the new array, with their references.
    void *removed = qiq_array_create(count, size, qiq_array_flags_of(array));
    memcpy(QIQ_ARRAY_DATA(removed), data + offset * size, (size_t)(count * size));

    // Copy the replacement first: it may be this same array.
    int64_t added = replacement == NULL ? 0 : QIQ_ARRAY_LENGTH(replacement);
    char *incoming = NULL;
    if (added > 0) {
        incoming = malloc((size_t)(added * size));
        if (incoming == NULL) qiq_fatal("out of memory");
        memcpy(incoming, QIQ_ARRAY_DATA(replacement), (size_t)(added * size));
        if (flags & QIQ_ELEMENTS_ARE_STRUCTS) qiq_struct_elements_retain(QIQ_ARRAY_STRUCT_MASK(array), incoming, added);
        if (flags & QIQ_ELEMENTS_ARE_REFERENCES) {
            for (int64_t index = 0; index < added; index++) qiq_retain((void *)(uintptr_t)qiq_load(incoming, index, size));
        }
    }
    int64_t new_length = length - count + added;
    qiq_reserve(array, new_length, size);
    data = QIQ_ARRAY_DATA(array);
    memmove(data + (offset + added) * size, data + (offset + count) * size, (size_t)((length - offset - count) * size));
    if (added > 0) memcpy(data + offset * size, incoming, (size_t)(added * size));
    free(incoming);
    QIQ_ARRAY_LENGTH(array) = new_length;
    return removed;
}

// ---------------------------------------------------------------------------
// range(start, end, step), as in PHP 8.3: the end is included, the direction
// comes from start and end, and the step must be non-zero, no bigger than the
// span, and (for an increasing range) positive.

#define QIQ_RANGE_MAX_ELEMENTS (INT64_C(1) << 31)

// The number of ints from `start` to `end`, and the signed step between
// them. `foreach (range(...) as ...)` uses this to count without an array.
QIQ_GUARDED(int64_t, qiq_range_plan, 0, (int64_t start, int64_t end, int64_t step, bool has_step, int64_t *out_step),
            (start, end, step, has_step, out_step)) {
    if (!has_step) step = 1;
    if (step == 0) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step cannot be 0");
    if (start == end) {
        *out_step = 1;
        return 1;
    }
    bool increasing = start < end;
    if (increasing && step < 0) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step must be greater than 0 for increasing ranges");
    }
    uint64_t span = increasing ? (uint64_t)end - (uint64_t)start : (uint64_t)start - (uint64_t)end;
    uint64_t magnitude = step < 0 ? (uint64_t)0 - (uint64_t)step : (uint64_t)step;
    if (magnitude > span) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step must be less than the range spanned by start and end");
    }
    uint64_t count = span / magnitude + 1;
    if (count > (uint64_t)INT64_MAX) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the range is too large");
    *out_step = increasing ? (int64_t)magnitude : (int64_t)((uint64_t)0 - magnitude);
    return (int64_t)count;
}

static void qiq_check_range_size(int64_t count) {
    if (count > QIQ_RANGE_MAX_ELEMENTS) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION,
                   "range(): %lld elements are too many for an array; use foreach (range(...) as i), which doesn't build one",
                   (long long)count);
    }
}

QIQ_GUARDED(void *, qiq_range_int, NULL, (int64_t start, int64_t end, int64_t step, bool has_step),
            (start, end, step, has_step)) {
    int64_t signed_step;
    int64_t count = qiq_range_plan_impl(start, end, step, has_step, &signed_step);
    qiq_check_range_size(count);
    void *array = qiq_array_create(count, 8, 0);
    int64_t *data = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < count; index++) {
        data[index] = (int64_t)((uint64_t)start + (uint64_t)index * (uint64_t)signed_step);
    }
    return array;
}

// range(count): 0 up to count - 1, or no elements when count <= 0.
QIQ_GUARDED(void *, qiq_range_count, NULL, (int64_t count), (count)) {
    if (count < 0) count = 0;
    qiq_check_range_size(count);
    void *array = qiq_array_create(count, 8, 0);
    int64_t *data = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < count; index++) data[index] = index;
    return array;
}

// Doubles: element i is start + i * step, stopping at the end, as in PHP.
QIQ_GUARDED(void *, qiq_range_double, NULL, (double start, double end, double step, bool has_step),
            (start, end, step, has_step)) {
    if (!has_step) step = 1.0;
    if (!isfinite(start) || !isfinite(end)) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): start and end must be finite numbers");
    if (!isfinite(step)) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step must be a finite number");
    if (step == 0.0) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step cannot be 0");
    if (start == end) {
        void *array = qiq_array_create(1, 8, 0);
        ((double *)QIQ_ARRAY_DATA(array))[0] = start;
        return array;
    }
    bool increasing = start < end;
    if (increasing && step < 0) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step must be greater than 0 for increasing ranges");
    }
    double magnitude = fabs(step);
    double span = increasing ? end - start : start - end;
    if (magnitude > span) {
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the step must be less than the range spanned by start and end");
    }
    double estimate = floor(span / magnitude + 1.0 + 0.5);
    if (estimate > (double)QIQ_RANGE_MAX_ELEMENTS) qiq_check_range_size(QIQ_RANGE_MAX_ELEMENTS + 1);
    int64_t limit = (int64_t)estimate;
    void *array = qiq_array_create(limit, 8, 0);
    double *data = QIQ_ARRAY_DATA(array);
    int64_t count = 0;
    for (; count < limit; count++) {
        // The first element is `start` itself (so -0.0 stays -0.0, as in PHP).
        double element = count == 0 ? start : increasing ? start + (double)count * magnitude : start - (double)count * magnitude;
        if (increasing ? element > end : element < end) break;
        data[count] = element;
    }
    QIQ_ARRAY_LENGTH(array) = count;
    return array;
}

// Chars: by Unicode code point, so range('a', 'e') and range('α', 'ε') work.
QIQ_GUARDED(void *, qiq_range_char, NULL, (const char *start, const char *end, int64_t step, bool has_step),
            (start, end, step, has_step)) {
    if (start == NULL || end == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "range(): a char is null");
    int64_t first = qiq_code_point(start);
    int64_t last = qiq_code_point(end);
    int64_t signed_step;
    int64_t count = qiq_range_plan_impl(first, last, step, has_step, &signed_step);
    qiq_check_range_size(count);
    void *array = qiq_array_create(count, 8, QIQ_ELEMENTS_ARE_REFERENCES);
    char **data = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < count; index++) {
        int64_t code = first + index * signed_step;
        if (code >= 0xd800 && code <= 0xdfff) {
            qiq_release(array);
            qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "range(): the range includes U+D800 to U+DFFF, which aren't characters");
        }
        char bytes[4];
        size_t length = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (length == 1) {
            bytes[0] = (char)code;
        } else {
            int64_t rest = code;
            for (size_t byte = length - 1; byte > 0; byte--) {
                bytes[byte] = (char)(0x80 | (rest & 0x3f));
                rest >>= 6;
            }
            bytes[0] = (char)((length == 2 ? 0xc0 : length == 3 ? 0xe0 : 0xf0) | rest);
        }
        data[index] = qiq_string_from(bytes, length);
    }
    return array;
}

// ---------------------------------------------------------------------------
// sort, rsort, usort, in_array, array_search, array_slice, array_reverse,
// array_unique, and array_sum. Each returns a new array (or a value),
// leaving its argument as it was. `size` is the element size (1 for bools
// and bytes, 8 otherwise) and `flags` the array's (references, cycles), as
// the compiler passes them to qiq_array_new.

// From map.c, for array_unique.
void *qiq_map_new(uint32_t key_type, int32_t value_references);
void qiq_map_set(void *map, uint64_t key, uint64_t value);
bool qiq_map_has(void *map, uint64_t key);

// A new array of `count` elements of `array`, from `indexes` (or all of them
// in order when NULL), holding references of its own.
static void *qiq_array_pick(void *array, int64_t size, int32_t flags, const int64_t *indexes, int64_t count) {
    void *result = qiq_array_create(count, size, flags);
    const char *data = QIQ_ARRAY_DATA(array);
    if (size > 8 || (flags & QIQ_ELEMENTS_ARE_STRUCTS)) {
        // Structs, copied whole.
        for (int64_t index = 0; index < count; index++) {
            memcpy((char *)QIQ_ARRAY_DATA(result) + index * size, data + (indexes ? indexes[index] : index) * size, (size_t)size);
        }
        if (flags & QIQ_ELEMENTS_ARE_STRUCTS) qiq_struct_elements_retain(QIQ_ARRAY_STRUCT_MASK(result), QIQ_ARRAY_DATA(result), count);
        return result;
    }
    for (int64_t index = 0; index < count; index++) {
        uint64_t value = qiq_load(data, indexes ? indexes[index] : index, size);
        if ((flags & QIQ_ELEMENTS_ARE_REFERENCES) && value != 0) qiq_retain((void *)(uintptr_t)value);
        qiq_store(QIQ_ARRAY_DATA(result), index, size, value);
    }
    return result;
}

// What qiq_array_sort compares: an element kind for sort and rsort.
typedef struct {
    const char *data;
    int64_t size;
    int kind;            // 0 int, 1 double, 2 string or char, 3 byte; 10 + one of
                         // those for its nullable form; QIQ_SORT_STRUCTS + a
                         // struct's class id, or QIQ_SORT_BOXED_STRUCTS + it
                         // for `?Point`s
    bool descending;
    char descriptor[32];  // for structs: "S<class id>;" or "B<class id>;"
} QiqSortOrder;

enum { QIQ_SORT_STRUCTS = 1 << 20, QIQ_SORT_BOXED_STRUCTS = 2 << 20 };

extern const char *const qiq_class_values[];

static int qiq_compare_fields(const char *fields, const uint64_t *left, const uint64_t *right);

// Set when a comparison met a NaN double, which has no order: the
// comparison stops there (as Rust's derived PartialOrd gives None), and
// qiq_struct_compare reports it. Cleared before each comparison of structs.
static _Thread_local bool qiq_compare_unordered;

// <0, 0, or >0 for two payloads of the type `descriptor` describes (see
// print.c): numbers, bools, bytes, strings, chars, their ? forms (null
// first), and structs, by their fields in order. The compiler allows sort
// only on these. Returns where the descriptor's type ends in `end`.
static int qiq_compare_payloads(const char *descriptor, uint64_t x, uint64_t y, const char **end) {
    switch (*descriptor) {
    case 'N':
        *end = descriptor + 2;
        if (x == 0 || y == 0) return (x != 0) - (y != 0);
        return qiq_compare_payloads(descriptor + 1, QIQ_BOX_VALUE(x), QIQ_BOX_VALUE(y), end);
    case 'S':
    case 'B': {
        *end = QIQ_STRUCT_DESCRIPTOR_END(descriptor);
        if (*descriptor == 'B' && (x == 0 || y == 0)) return (x != 0) - (y != 0);
        const char *values = qiq_class_values[QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)];
        return qiq_compare_fields(strchr(values, '|') + 1, (const uint64_t *)(uintptr_t)x, (const uint64_t *)(uintptr_t)y);
    }
    case 'd': {
        *end = descriptor + 1;
        double p, q;
        memcpy(&p, &x, sizeof p);
        memcpy(&q, &y, sizeof q);
        if (p != p || q != q) qiq_compare_unordered = true;
        return p < q ? -1 : p > q;
    }
    case 'i':
        *end = descriptor + 1;
        return (int64_t)x < (int64_t)y ? -1 : (int64_t)x > (int64_t)y;
    case 's':
    case 'c':
        // A ?string field: null first.
        *end = descriptor + 1;
        if (x == 0 || y == 0) return (x != 0) - (y != 0);
        return strcmp((const char *)(uintptr_t)x, (const char *)(uintptr_t)y);
    default:
        *end = descriptor + 1;
        return x < y ? -1 : x > y;
    }
}

// A struct's fields, "(<types>)", compared in order: the first that differs
// decides. A struct field is inline, in slots of its own.
static int qiq_compare_fields(const char *fields, const uint64_t *left, const uint64_t *right) {
    size_t slot = 0;
    for (const char *field = fields + 1; *field != ')';) {
        const char *next;
        int result;
        if (*field == 'S') {
            result = qiq_compare_payloads(field, (uint64_t)(uintptr_t)&left[slot], (uint64_t)(uintptr_t)&right[slot], &next);
            slot += QIQ_STRUCT_SLOTS(QIQ_STRUCT_DESCRIPTOR_CLASS(field));
        } else {
            result = qiq_compare_payloads(field, left[slot], right[slot], &next);
            slot++;
        }
        if (result != 0 || qiq_compare_unordered) return result;
        field = next;
    }
    return 0;
}

// `<`, `<=`, `>`, and `>=` on two structs of the type `descriptor` describes
// ("S<class id>;"), given as their slots' addresses: -1, 0, or 1, by their
// fields first to last, as sort orders them; or 2 when a NaN field decides,
// so that each of the four is false, as for a NaN double.
int32_t qiq_struct_compare(const char *descriptor, void *left, void *right) {
    const char *end;
    qiq_compare_unordered = false;
    int result = qiq_compare_payloads(descriptor, (uint64_t)(uintptr_t)left, (uint64_t)(uintptr_t)right, &end);
    if (qiq_compare_unordered) return 2;
    return result < 0 ? -1 : result > 0;
}

// <0, 0, or >0 for elements `left` and `right` (indexes into the data).
static int qiq_sort_compare(QiqSortOrder *order, int64_t left, int64_t right) {
    int result;
    if (order->kind >= QIQ_SORT_STRUCTS) {
        // Structs, where they are, or `?Point`s, the boxes holding them.
        bool boxed = order->kind >= QIQ_SORT_BOXED_STRUCTS;
        uint64_t x = boxed ? qiq_load(order->data, left, 8) : (uint64_t)(uintptr_t)(order->data + left * order->size);
        uint64_t y = boxed ? qiq_load(order->data, right, 8) : (uint64_t)(uintptr_t)(order->data + right * order->size);
        const char *end;
        qiq_compare_unordered = false;
        result = qiq_compare_payloads(order->descriptor, x, y, &end);
        return order->descending ? -result : result;
    }
    {
        uint64_t x = qiq_load(order->data, left, order->size), y = qiq_load(order->data, right, order->size);
        int kind = order->kind;
        if (kind >= 10) {
            // Nullable scalars: null before any value; values by their scalar.
            if (x == 0 || y == 0) {
                result = (x != 0) - (y != 0);
                return order->descending ? -result : result;
            }
            x = QIQ_BOX_VALUE(x);
            y = QIQ_BOX_VALUE(y);
            kind -= 10;
        }
        switch (kind) {
        case 0:
            result = (int64_t)x < (int64_t)y ? -1 : (int64_t)x > (int64_t)y;
            break;
        case 1: {
            double p, q;
            memcpy(&p, &x, sizeof p);
            memcpy(&q, &y, sizeof q);
            result = p < q ? -1 : p > q;
            break;
        }
        case 2:
            result = strcmp((const char *)(uintptr_t)(x ? x : (uint64_t)(uintptr_t)""), (const char *)(uintptr_t)(y ? y : (uint64_t)(uintptr_t)""));
            break;
        default:
            result = x < y ? -1 : x > y;
        }
    }
    return order->descending ? -result : result;
}

// A stable merge sort of the indexes `items[0..count)`, using `scratch`.
static void qiq_merge_sort(QiqSortOrder *order, int64_t *items, int64_t *scratch, int64_t count) {
    if (count < 2) return;
    int64_t half = count / 2;
    qiq_merge_sort(order, items, scratch, half);
    qiq_merge_sort(order, items + half, scratch, count - half);
    int64_t left = 0, right = half, out = 0;
    while (left < half && right < count) {
        // Equal elements keep their order: the left one first.
        if (qiq_sort_compare(order, items[right], items[left]) < 0) scratch[out++] = items[right++];
        else scratch[out++] = items[left++];
    }
    while (left < half) scratch[out++] = items[left++];
    while (right < count) scratch[out++] = items[right++];
    memcpy(items, scratch, (size_t)count * sizeof *items);
}

static void *qiq_array_sorted(void *array, int64_t size, int32_t flags, QiqSortOrder *order) {
    qiq_require_array(array);
    int64_t count = QIQ_ARRAY_LENGTH(array);
    int64_t *items = malloc((size_t)(count > 0 ? count : 1) * sizeof *items * 2);
    if (items == NULL) qiq_fatal("out of memory sorting an array");
    for (int64_t index = 0; index < count; index++) items[index] = index;
    order->data = QIQ_ARRAY_DATA(array);
    order->size = size;
    qiq_merge_sort(order, items, items + count, count);
    void *result = qiq_array_pick(array, size, flags, items, count);
    free(items);
    return result;
}

// Sorts numbers directly, rather than through indexes: equal numbers can't
// be told apart, so the sort needn't be stable. A merge sort, with insertion
// sort for short runs.
#define QIQ_VALUE_SORT(name, type)                                                                \
    static void name(type *values, type *scratch, int64_t count) {                              \
        if (count <= 24) {                                                                       \
            for (int64_t i = 1; i < count; i++) {                                                \
                type value = values[i];                                                          \
                int64_t j = i;                                                                   \
                while (j > 0 && value < values[j - 1]) {                                         \
                    values[j] = values[j - 1];                                                   \
                    j--;                                                                         \
                }                                                                                \
                values[j] = value;                                                               \
            }                                                                                    \
            return;                                                                              \
        }                                                                                        \
        int64_t half = count / 2;                                                                \
        name(values, scratch, half);                                                             \
        name(values + half, scratch, count - half);                                              \
        if (!(values[half] < values[half - 1])) return;                                          \
        int64_t left = 0, right = half, out = 0;                                                 \
        while (left < half && right < count) {                                                   \
            scratch[out++] = values[right] < values[left] ? values[right++] : values[left++];    \
        }                                                                                        \
        while (left < half) scratch[out++] = values[left++];                                     \
        memcpy(values, scratch, (size_t)out * sizeof(type));                                     \
    }
QIQ_VALUE_SORT(qiq_sort_ints, int64_t)
QIQ_VALUE_SORT(qiq_sort_doubles, double)
QIQ_VALUE_SORT(qiq_sort_bytes, uint8_t)

// sort() of ints and doubles, from QIQ_RADIX_MIN elements: an LSD radix
// sort, a byte at a time, of keys that order as unsigned numbers as the
// values order. An int's key is its bits with the sign bit flipped; a
// double's is its bits with the sign bit set, or all of them flipped when
// it's negative, so -1.0 comes before -0.5. -0.0 has 0.0's key, so the two
// keep their order, as the stable merge sort keeps them, which makes the
// result the merge sort's. A pass whose byte is the same in every key is
// skipped (ints below 2^31 need 4 passes, not 8). Doubles with a NaN, which
// is unordered, and shorter arrays use the merge sort.
enum { QIQ_RADIX_MIN = 256 };

static inline uint64_t qiq_radix_key(uint64_t word, bool doubles) {
    if (!doubles) return word ^ (UINT64_C(1) << 63);
    if (word == (UINT64_C(1) << 63)) word = 0;  // -0.0 as 0.0
    return (word >> 63) ? ~word : word | (UINT64_C(1) << 63);
}

static void qiq_radix_sort(uint64_t *values, uint64_t *scratch, int64_t count, bool doubles) {
    // A histogram of each byte of the keys, all in one pass.
    int64_t (*counts)[256] = calloc(8, sizeof *counts);
    if (counts == NULL) qiq_fatal("out of memory sorting an array");
    for (int64_t i = 0; i < count; i++) {
        uint64_t key = qiq_radix_key(values[i], doubles);
        for (int byte = 0; byte < 8; byte++) counts[byte][(key >> (8 * byte)) & 0xff]++;
    }
    uint64_t first = qiq_radix_key(values[0], doubles);
    uint64_t *from = values, *to = scratch;
    for (int byte = 0; byte < 8; byte++) {
        int shift = 8 * byte;
        if (counts[byte][(first >> shift) & 0xff] == count) continue;  // every key has this byte
        int64_t offsets[256];
        int64_t total = 0;
        for (int digit = 0; digit < 256; digit++) {
            offsets[digit] = total;
            total += counts[byte][digit];
        }
        for (int64_t i = 0; i < count; i++) {
            uint64_t word = from[i];
            to[offsets[(qiq_radix_key(word, doubles) >> shift) & 0xff]++] = word;
        }
        uint64_t *swap = from;
        from = to;
        to = swap;
    }
    if (from != values) memcpy(values, from, (size_t)count * sizeof(uint64_t));
    free(counts);
}

static bool qiq_has_nan(const double *values, int64_t count) {
    for (int64_t i = 0; i < count; i++) {
        if (values[i] != values[i]) return true;
    }
    return false;
}

// sort(array) and rsort(array): ints, doubles, strings and chars (by their
// bytes, so by Unicode code point), or bytes and bools.
QIQ_GUARDED(void *, qiq_array_sort, NULL, (void *array, int64_t size, int32_t flags, int32_t kind, bool descending),
            (array, size, flags, kind, descending)) {
    if (kind == 2 || kind >= 10) {
        QiqSortOrder order = {NULL, size, kind, descending, {0}};
        if (kind >= QIQ_SORT_STRUCTS) {
            bool boxed = kind >= QIQ_SORT_BOXED_STRUCTS;
            snprintf(order.descriptor, sizeof order.descriptor, "%c%d;", boxed ? 'B' : 'S', kind - (boxed ? QIQ_SORT_BOXED_STRUCTS : QIQ_SORT_STRUCTS));
        }
        return qiq_array_sorted(array, size, flags, &order);
    }
    qiq_require_array(array);
    int64_t count = QIQ_ARRAY_LENGTH(array);
    void *result = qiq_array_create(count, size, flags);
    if (count == 0) return result;
    void *values = QIQ_ARRAY_DATA(result);
    memcpy(values, QIQ_ARRAY_DATA(array), (size_t)(count * size));
    void *scratch = malloc((size_t)(count * size));
    if (scratch == NULL) qiq_fatal("out of memory sorting an array");
    if (kind == 0 && count >= QIQ_RADIX_MIN) qiq_radix_sort(values, scratch, count, false);
    else if (kind == 0) qiq_sort_ints(values, scratch, count);
    else if (kind == 1 && count >= QIQ_RADIX_MIN && !qiq_has_nan(values, count)) qiq_radix_sort(values, scratch, count, true);
    else if (kind == 1) qiq_sort_doubles(values, scratch, count);
    else qiq_sort_bytes(values, scratch, count);
    free(scratch);
    if (descending) {
        char *bytes = values;
        for (int64_t i = 0, j = count - 1; i < j; i++, j--) {
            char swap[8];
            memcpy(swap, bytes + i * size, (size_t)size);
            memcpy(bytes + i * size, bytes + j * size, (size_t)size);
            memcpy(bytes + j * size, swap, (size_t)size);
        }
    }
    return result;
}

// usort, inlined into compiled code: each usort call compiles its own copy,
// with its comparison function as a constant, so LLVM can call the
// comparison directly and inline it. The elements are sorted in a copy of
// the array (which holds its own references to them), by a stable merge
// sort on the values themselves.
typedef int64_t (*QiqCompare)(void *closure, const void *left, const void *right);

// A copy of `array` for usort to sort, or NULL (with the exception pending)
// for a null array.
__attribute__((noinline)) void *qiq_array_usort_copy(void *array, int64_t size, int32_t flags);
QIQ_GUARDED(void *, qiq_array_usort_copy, NULL, (void *array, int64_t size, int32_t flags), (array, size, flags)) {
    qiq_require_array(array);
    return qiq_array_pick(array, size, flags, NULL, QIQ_ARRAY_LENGTH(array));
}

// Sorts `values[0..count)` by `compare`, stably; false if it threw (the
// exception is left pending, and the values are some order of the same
// elements). A bottom-up merge sort: runs of four sorted without branching,
// then merges from both ends of each pair of runs at once, two pairs at a
// time, so the comparisons form four independent chains for the CPU to
// overlap instead of one long one.
#define QIQ_USORT(name, type)                                                                              \
    /* Sorts values[0..4) into dst stably, without branching on the comparisons; false if one threw       \
       (dst is then left unwritten). Whatever the comparisons say, dst gets each element once. */          \
    __attribute__((always_inline)) static inline bool name##_four(const type *v, type *dst, QiqCompare compare, \
                                                                  void *closure) {                        \
        bool c1 = compare(closure, &v[1], &v[0]) < 0;                                                      \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return false;                              \
        bool c2 = compare(closure, &v[3], &v[2]) < 0;                                                      \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return false;                              \
        const type *a = &v[c1], *b = &v[!c1], *c = &v[2 + c2], *d = &v[2 + !c2];                           \
        bool c3 = compare(closure, c, a) < 0;                                                              \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return false;                              \
        bool c4 = compare(closure, d, b) < 0;                                                              \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return false;                              \
        const type *min = c3 ? c : a, *max = c4 ? b : d;                                                   \
        const type *unknown_left = c3 ? a : c4 ? c : b;                                                    \
        const type *unknown_right = c4 ? d : c3 ? b : c;                                                   \
        bool c5 = compare(closure, unknown_right, unknown_left) < 0;                                       \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return false;                              \
        type lo = *(c5 ? unknown_right : unknown_left), hi = *(c5 ? unknown_left : unknown_right);         \
        dst[0] = *min;                                                                                     \
        dst[1] = lo;                                                                                       \
        dst[2] = hi;                                                                                       \
        dst[3] = *max;                                                                                     \
        return true;                                                                                       \
    }                                                                                                      \
    /* Merges from[start..middle) and from[middle..end) into to[start..end), stably: equal elements        \
       keep their order, the left one first. false if it threw (to[start..end) is then a copy of           \
       from[start..end)). */                                                                               \
    __attribute__((always_inline)) static inline bool name##_merge(const type *from, type *to, int64_t start, \
                                                                   int64_t middle, int64_t end,           \
                                                                   QiqCompare compare, void *closure) {   \
        int64_t left = start, right = middle, out = start;                                                 \
        if (middle - start == end - middle) {                                                              \
            /* Runs of equal length: merge from both ends at once, the smallest elements from the          \
               front and the largest from the back, two independent chains of comparisons. Every          \
               read stays within the runs, however the comparisons answer. */                              \
            int64_t left_back = middle - 1, right_back = end - 1, out_back = end - 1;                      \
            for (int64_t step = (end - start) / 2; step > 0; step--) {                                     \
                bool take_right = compare(closure, &from[right], &from[left]) < 0;                         \
                if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                        \
                bool take_left = compare(closure, &from[right_back], &from[left_back]) < 0;                \
                if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                        \
                to[out++] = from[take_right ? right : left];                                               \
                right += take_right;                                                                       \
                left += !take_right;                                                                       \
                to[out_back--] = from[take_left ? left_back : right_back];                                 \
                left_back -= take_left;                                                                    \
                right_back -= !take_left;                                                                  \
            }                                                                                              \
            /* With a consistent comparison the two ends meet exactly; otherwise an element may have      \
               been taken twice, so merge again the plain way. */                                          \
            if (__builtin_expect(left == left_back + 1 && right == right_back + 1, 1)) return true;        \
            left = start, right = middle, out = start;                                                     \
        }                                                                                                  \
        while (left < middle && right < end) {                                                             \
            bool take_right = compare(closure, &from[right], &from[left]) < 0;                             \
            if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                            \
            to[out++] = from[take_right ? right : left];                                                   \
            right += take_right;                                                                           \
            left += !take_right;                                                                           \
        }                                                                                                  \
        memcpy(to + out, from + left, (size_t)(middle - left) * sizeof(type));                             \
        out += middle - left;                                                                              \
        memcpy(to + out, from + right, (size_t)(end - right) * sizeof(type));                              \
        return true;                                                                                       \
    threw:                                                                                                 \
        memcpy(to + start, from + start, (size_t)(end - start) * sizeof(type));                            \
        return false;                                                                                      \
    }                                                                                                      \
    /* Whether the runs meeting at `middle` are already in order: 1 if so, 0 if not, -1 if the            \
       comparison threw. */                                                                                \
    __attribute__((always_inline)) static inline int name##_ordered(const type *from, int64_t middle,       \
                                                                    QiqCompare compare, void *closure) {   \
        int64_t compared = compare(closure, &from[middle], &from[middle - 1]);                             \
        if (__builtin_expect(qiq_pending_exception != NULL, 0)) return -1;                                 \
        return compared >= 0;                                                                              \
    }                                                                                                      \
    /* One pair of runs, from[start..middle) and from[middle..end), into to[start..end): copied if        \
       already in order, else merged. False if it threw. */                                                \
    __attribute__((always_inline)) static inline bool name##_pair(const type *from, type *to, int64_t start, \
                                                                  int64_t middle, int64_t end,            \
                                                                  QiqCompare compare, void *closure) {    \
        int ordered = middle == end ? 1 : name##_ordered(from, middle, compare, closure);                  \
        if (ordered < 0) return false;                                                                     \
        if (!ordered) return name##_merge(from, to, start, middle, end, compare, closure);                 \
        memcpy(to + start, from + start, (size_t)(end - start) * sizeof(type));                            \
        return true;                                                                                       \
    }                                                                                                      \
    /* Two neighbouring pairs of runs, all four of length `width`, merged from both ends in one loop:      \
       four independent chains of comparisons. False if it threw (to is then a copy of from there). */     \
    __attribute__((always_inline)) static inline bool name##_merge_two(const type *from, type *to,          \
                                                                       int64_t start, int64_t width,      \
                                                                       QiqCompare compare, void *closure) { \
        const type *l0 = from + start, *r0 = l0 + width, *lb0 = r0 - 1, *rb0 = r0 + width - 1;              \
        const type *l1 = from + start + 2 * width, *r1 = l1 + width, *lb1 = r1 - 1, *rb1 = r1 + width - 1;  \
        /* The four outputs move together, one step each: the front of the first pair is `front`, the     \
           back of the second is `back`, and the other two lie `2 * width` from those. */                  \
        type *front = to + start, *back = to + start + 4 * width - 1;                                      \
        int64_t pair = 2 * width;                                                                          \
        while (back - front >= pair) {                                                                     \
            bool t0 = compare(closure, r0, l0) < 0;                                                        \
            if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                            \
            bool tb0 = compare(closure, rb0, lb0) < 0;                                                     \
            if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                            \
            bool t1 = compare(closure, r1, l1) < 0;                                                        \
            if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                            \
            bool tb1 = compare(closure, rb1, lb1) < 0;                                                     \
            if (__builtin_expect(qiq_pending_exception != NULL, 0)) goto threw;                            \
            front[0] = *(t0 ? r0 : l0);                                                                    \
            back[-pair] = *(tb0 ? lb0 : rb0);                                                              \
            front[pair] = *(t1 ? r1 : l1);                                                                 \
            back[0] = *(tb1 ? lb1 : rb1);                                                                  \
            front++;                                                                                       \
            back--;                                                                                        \
            r0 += t0;                                                                                      \
            l0 += !t0;                                                                                     \
            lb0 -= tb0;                                                                                    \
            rb0 -= !tb0;                                                                                   \
            r1 += t1;                                                                                      \
            l1 += !t1;                                                                                     \
            lb1 -= tb1;                                                                                    \
            rb1 -= !tb1;                                                                                   \
        }                                                                                                  \
        bool ok = true;                                                                                    \
        if (__builtin_expect(l0 != lb0 + 1 || r0 != rb0 + 1, 0))                                           \
            ok = name##_merge(from, to, start, start + width, start + 2 * width, compare, closure);        \
        if (ok && __builtin_expect(l1 != lb1 + 1 || r1 != rb1 + 1, 0))                                     \
            ok = name##_merge(from, to, start + 2 * width, start + 3 * width, start + 4 * width, compare, closure); \
        if (ok) return true;                                                                               \
    threw:                                                                                                 \
        memcpy(to + start, from + start, (size_t)(4 * width) * sizeof(type));                             \
        return false;                                                                                      \
    }                                                                                                      \
    __attribute__((always_inline)) static inline bool name(type *values, int64_t count, QiqCompare compare, \
                                                          void *closure) {                                \
        if (count < 2) return true;                                                                        \
        type *scratch = malloc((size_t)count * sizeof(type));                                              \
        if (scratch == NULL) qiq_fatal("out of memory sorting an array");                                  \
        bool ok = true;                                                                                    \
        /* Runs of four, sorted into scratch; a shorter last run by insertion. */                          \
        int64_t whole = count & ~(int64_t)3;                                                               \
        for (int64_t start = 0; start < whole && ok; start += 4) {                                         \
            ok = name##_four(values + start, scratch + start, compare, closure);                           \
        }                                                                                                  \
        if (!ok) {                                                                                         \
            free(scratch);                                                                                 \
            return false;                                                                                  \
        }                                                                                                  \
        memcpy(scratch + whole, values + whole, (size_t)(count - whole) * sizeof(type));                   \
        for (int64_t i = whole + 1; i < count && ok; i++) {                                                \
            type value = scratch[i];                                                                       \
            int64_t j = i;                                                                                 \
            while (j > whole) {                                                                            \
                int64_t compared = compare(closure, &value, &scratch[j - 1]);                              \
                if (__builtin_expect(qiq_pending_exception != NULL, 0)) {                                  \
                    ok = false;                                                                            \
                    break;                                                                                 \
                }                                                                                          \
                if (compared >= 0) break;                                                                  \
                scratch[j] = scratch[j - 1];                                                               \
                j--;                                                                                       \
            }                                                                                              \
            scratch[j] = value;                                                                            \
        }                                                                                                  \
        type *from = scratch, *to = values;                                                                \
        for (int64_t width = 4; width < count && ok; width *= 2) {                                         \
            int64_t start = 0;                                                                             \
            while (start < count) {                                                                        \
                if (start + 4 * width <= count) {                                                          \
                    /* Four whole runs: both pairs merged in one loop, unless one is already in order     \
                       (as in sorted input). */                                                            \
                    int first = name##_ordered(from, start + width, compare, closure);                     \
                    int second = first < 0 ? -1 : name##_ordered(from, start + 3 * width, compare, closure); \
                    if (second < 0) ok = false;                                                            \
                    else if (!first && !second) ok = name##_merge_two(from, to, start, width, compare, closure); \
                    else ok = name##_pair(from, to, start, start + width, start + 2 * width, compare, closure) && \
                              name##_pair(from, to, start + 2 * width, start + 3 * width, start + 4 * width,  \
                                          compare, closure);                                               \
                    if (!ok) break;                                                                        \
                    start += 4 * width;                                                                    \
                } else {                                                                                   \
                    int64_t middle = start + width < count ? start + width : count;                        \
                    int64_t end = start + 2 * width < count ? start + 2 * width : count;                   \
                    ok = name##_pair(from, to, start, middle, end, compare, closure);                      \
                    if (!ok) break;                                                                        \
                    start = end;                                                                           \
                }                                                                                          \
            }                                                                                              \
            /* After an exception the rest of the pass is copied as it is, so `to` still holds every      \
               element. */                                                                                 \
            if (!ok) memcpy(to + start, from + start, (size_t)(count - start) * sizeof(type));              \
            type *swap = from;                                                                             \
            from = to;                                                                                     \
            to = swap;                                                                                     \
        }                                                                                                  \
        /* `from` holds every element, whether or not the sort finished. */                                \
        if (from != values) memcpy(values, from, (size_t)count * sizeof(type));                            \
        free(scratch);                                                                                     \
        return ok;                                                                                         \
    }
QIQ_USORT(qiq_usort_words, uint64_t)
QIQ_USORT(qiq_usort_bytes, uint8_t)

__attribute__((always_inline)) void *qiq_array_usort_inline(void *array, int64_t size, int32_t flags, QiqCompare compare,
                                                            void *closure) {
    void *result = qiq_array_usort_copy(array, size, flags);
    if (result == NULL) return NULL;
    int64_t count = QIQ_ARRAY_LENGTH(result);
    bool ok;
    if (size > 8) {
        // Structs: their addresses are sorted (the comparison loads through
        // them), then the elements are put in that order.
        char *data = QIQ_ARRAY_DATA(result);
        uint64_t *order = malloc((size_t)(count > 0 ? count : 1) * sizeof *order);
        char *sorted = malloc((size_t)(count > 0 ? count : 1) * (size_t)size);
        if (order == NULL || sorted == NULL) qiq_fatal("out of memory sorting an array");
        for (int64_t index = 0; index < count; index++) order[index] = (uint64_t)(uintptr_t)(data + index * size);
        ok = qiq_usort_words(order, count, compare, closure);
        for (int64_t index = 0; index < count; index++) memcpy(sorted + index * size, (void *)(uintptr_t)order[index], (size_t)size);
        memcpy(data, sorted, (size_t)(count * size));
        free(sorted);
        free(order);
    } else {
        ok = size == 1 ? qiq_usort_bytes(QIQ_ARRAY_DATA(result), count, compare, closure)
                       : qiq_usort_words(QIQ_ARRAY_DATA(result), count, compare, closure);
    }
    if (__builtin_expect(!ok, 0)) {
        qiq_release(result);
        return NULL;
    }
    return result;
}

// in_array and array_search: the index of the first element equal to
// `value` (as == compares, by `descriptor`), or -1.
QIQ_GUARDED(int64_t, qiq_array_index_of, -1, (void *array, int64_t size, const char *descriptor, uint64_t value),
            (array, size, descriptor, value)) {
    qiq_require_array(array);
    const char *data = QIQ_ARRAY_DATA(array);
    for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(array); index++) {
        if (qiq_payload_equal(descriptor, qiq_load(data, index, size), value)) return index;
    }
    return -1;
}

// array_slice(array, offset, length): as PHP's. A negative offset counts
// from the end; without a length (`has_length` false) the slice runs to the
// end, and a negative length stops that many elements before it. Offsets
// past either end are clamped, so the result can be empty.
static void *qiq_array_copy_range(void *array, int64_t size, int32_t flags, int64_t start, int64_t end);

QIQ_GUARDED(void *, qiq_array_slice, NULL, (void *array, int64_t size, int32_t flags, int64_t offset, int64_t length, bool has_length),
            (array, size, flags, offset, length, has_length)) {
    qiq_require_array(array);
    int64_t count = QIQ_ARRAY_LENGTH(array);
    int64_t start = offset < 0 ? count + offset : offset;
    if (start < 0) start = 0;
    if (start > count) start = count;
    int64_t end = !has_length ? count : length < 0 ? count + length : start + (length > count ? count : length);
    if (end > count) end = count;
    if (end < start) end = start;
    return qiq_array_copy_range(array, size, flags, start, end);
}

// A position in a slice, `a[start:end]`: a negative one counts from the
// end, and one outside the array is clamped to it, as in Python.
int64_t qiq_slice_position(int64_t position, int64_t count) {
    if (position < 0) position = position < -count ? 0 : count + position;
    return position > count ? count : position;
}

// `array[start:end]`: the elements from start up to, not including, end.
QIQ_GUARDED(void *, qiq_array_slice_range, NULL, (void *array, int64_t size, int32_t flags, int64_t start, int64_t end),
            (array, size, flags, start, end)) {
    if (array == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "cannot slice a null array");
    int64_t count = QIQ_ARRAY_LENGTH(array);
    start = qiq_slice_position(start, count);
    end = qiq_slice_position(end, count);
    return qiq_array_copy_range(array, size, flags, start, end < start ? start : end);
}

// A new array of the elements from start to end, which are in range.
static void *qiq_array_copy_range(void *array, int64_t size, int32_t flags, int64_t start, int64_t end) {
    void *result = qiq_array_create(end - start, size, flags);
    const char *data = QIQ_ARRAY_DATA(array);
    if (size > 8 || (flags & QIQ_ELEMENTS_ARE_STRUCTS)) {
        // Structs, copied whole.
        memcpy(QIQ_ARRAY_DATA(result), data + start * size, (size_t)((end - start) * size));
        if (flags & QIQ_ELEMENTS_ARE_STRUCTS) qiq_struct_elements_retain(QIQ_ARRAY_STRUCT_MASK(result), QIQ_ARRAY_DATA(result), end - start);
        return result;
    }
    for (int64_t index = start; index < end; index++) {
        uint64_t value = qiq_load(data, index, size);
        if ((flags & QIQ_ELEMENTS_ARE_REFERENCES) && value != 0) qiq_retain((void *)(uintptr_t)value);
        qiq_store(QIQ_ARRAY_DATA(result), index - start, size, value);
    }
    return result;
}

// array_reverse(array): the elements in the opposite order.
QIQ_GUARDED(void *, qiq_array_reverse, NULL, (void *array, int64_t size, int32_t flags), (array, size, flags)) {
    qiq_require_array(array);
    int64_t count = QIQ_ARRAY_LENGTH(array);
    int64_t *indexes = malloc((size_t)(count > 0 ? count : 1) * sizeof *indexes);
    if (indexes == NULL) qiq_fatal("out of memory reversing an array");
    for (int64_t index = 0; index < count; index++) indexes[index] = count - 1 - index;
    void *result = qiq_array_pick(array, size, flags, indexes, count);
    free(indexes);
    return result;
}

// array_unique(array): each value once, where it first appears.
QIQ_GUARDED(void *, qiq_array_unique, NULL, (void *array, int64_t size, int32_t flags, const char *descriptor),
            (array, size, flags, descriptor)) {
    qiq_require_array(array);
    int64_t count = QIQ_ARRAY_LENGTH(array);
    const char *data = QIQ_ARRAY_DATA(array);
    int64_t *kept = malloc((size_t)(count > 0 ? count : 1) * sizeof *kept);
    if (kept == NULL) qiq_fatal("out of memory");
    int64_t kept_count = 0;
    // Values a map can hold as keys are found with one; others compared one by one.
    int key_type = strchr("idbsc", descriptor[0]) && descriptor[1] == '\0' ? (int)(strchr("idbsc", descriptor[0]) - "idbsc") : -1;
    void *seen = key_type >= 0 ? qiq_map_new((uint32_t)key_type, 0) : NULL;
    // Structs are compared where they are.
    bool structs = descriptor[0] == 'S';
    for (int64_t index = 0; index < count; index++) {
        uint64_t value = structs ? (uint64_t)(uintptr_t)(data + index * size) : qiq_load(data, index, size);
        bool duplicate = false;
        if (seen != NULL) {
            if (key_type >= 3 && value == 0) {
                // A null string: compared by hand, as map keys can't be null.
                for (int64_t other = 0; other < kept_count && !duplicate; other++) duplicate = qiq_load(data, kept[other], size) == 0;
            } else {
                duplicate = qiq_map_has(seen, value);
                if (!duplicate) {
                    if (key_type >= 3) qiq_retain((void *)(uintptr_t)value);
                    qiq_map_set(seen, value, 1);
                }
            }
        } else {
            for (int64_t other = 0; other < kept_count && !duplicate; other++) {
                uint64_t earlier = structs ? (uint64_t)(uintptr_t)(data + kept[other] * size) : qiq_load(data, kept[other], size);
                duplicate = qiq_payload_equal(descriptor, earlier, value);
            }
        }
        if (!duplicate) kept[kept_count++] = index;
    }
    if (seen != NULL) qiq_release(seen);
    void *result = qiq_array_pick(array, size, flags, kept, kept_count);
    free(kept);
    return result;
}

// array_sum(array): of ints (wrapping, as + does) or doubles.
QIQ_GUARDED(int64_t, qiq_array_sum_int, 0, (void *array), (array)) {
    qiq_require_array(array);
    const int64_t *data = QIQ_ARRAY_DATA(array);
    uint64_t sum = 0;
    for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(array); index++) sum += (uint64_t)data[index];
    return (int64_t)sum;
}

// array_sum of ?ints or ?doubles: nulls count as nothing.
QIQ_GUARDED(int64_t, qiq_array_sum_nullable_int, 0, (void *array), (array)) {
    qiq_require_array(array);
    void *const *data = QIQ_ARRAY_DATA(array);
    uint64_t sum = 0;
    for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(array); index++) {
        if (data[index] != NULL) sum += QIQ_BOX_VALUE(data[index]);
    }
    return (int64_t)sum;
}

QIQ_GUARDED(double, qiq_array_sum_nullable_double, 0, (void *array), (array)) {
    qiq_require_array(array);
    void *const *data = QIQ_ARRAY_DATA(array);
    double sum = 0;
    for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(array); index++) {
        if (data[index] != NULL) {
            double value;
            memcpy(&value, (const uint64_t *)data[index] + 1, sizeof value);
            sum += value;
        }
    }
    return sum;
}

QIQ_GUARDED(double, qiq_array_sum_double, 0, (void *array), (array)) {
    qiq_require_array(array);
    const double *data = QIQ_ARRAY_DATA(array);
    double sum = 0;
    for (int64_t index = 0; index < QIQ_ARRAY_LENGTH(array); index++) sum += data[index];
    return sum;
}

// JSON: json_encode and json_decode.
//
// Both work from a type descriptor the compiler passes along with the value:
//   i int   d double   b bool   y byte   s string   c char   n null
//   a<element>   m<key><value>   o<class id>;
// with "V" before a type that can't be null (under the non-null rules):
// json_decode rejects null there, and a missing property of such a type
// that has no default. Map keys, never null, aren't marked.
// and from qiq_class_json, generated per class: "<field count>|" then
// "<name>:<slot>:<descriptor>;" for each public property, in layout order.
//
// json_decode parses straight into the typed value, checking the JSON
// against the descriptor. Errors are returned up the parse (freeing what was
// built) and thrown as JsonException at the top, so bad input doesn't leak.
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qiq_runtime.h"

extern const char *const qiq_class_json[];
// Per class, the function that sets its property defaults in a new object,
// or NULL when it has none; defined by the compiler.
// Stores the defaults of the properties whose slots `seen` doesn't mark, and
// marks them.
extern void (*const qiq_class_defaults[])(void *object, uint8_t *seen);
// DateTime's formatter (time.c), or NULL when the program has no DateTimes;
// defined by the compiler.
extern char *(*const qiq_json_datetime_format)(const char *format, int64_t micros, const char *zone);
extern const char *qiq_class_names[];
// The box classes of ?int, ?double, ?bool, and ?byte, in that order.
extern const int64_t qiq_box_classes[];
// Per class, its enum cases' objects, null-terminated (NULL for others).
extern void *const *const qiq_enum_cases[];

// From map.c and memory.c.
void *qiq_map_new(uint32_t key_type, int32_t value_references);
void qiq_map_set(void *map, uint64_t key, uint64_t value);
bool qiq_map_find(void *map, uint64_t key, uint64_t *value);
void *qiq_object_new(int64_t field_count, int64_t class_id);

#define QIQ_JSON_MAX_DEPTH 512

// ---------------------------------------------------------------------------
// Descriptors

static const char *qiq_skip_descriptor(const char *descriptor) {
    switch (*descriptor) {
    case 'V':
        return qiq_skip_descriptor(descriptor + 1);
    case 'a':
        return qiq_skip_descriptor(descriptor + 1);
    case 'm':
        return qiq_skip_descriptor(qiq_skip_descriptor(descriptor + 1));
    case 'o':
    case 'S':
    case 'B':
        return strchr(descriptor, ';') + 1;
    case 't': {
        // A tuple: "t<class id>;", its values' types, then ')'.
        const char *cursor = strchr(descriptor, ';') + 1;
        while (*cursor != ')') cursor = qiq_skip_descriptor(cursor);
        return cursor + 1;
    }
    case 'N':
        return descriptor + 2;
    default:
        return descriptor + 1;
    }
}

// The first value type of a tuple descriptor ("t<class id>;...)").
static const char *qiq_tuple_elements(const char *descriptor) {
    return strchr(descriptor, ';') + 1;
}

static bool qiq_is_reference_descriptor(char kind) {
    return kind == 's' || kind == 'c' || kind == 'a' || kind == 'm' || kind == 'o' || kind == 'N' || kind == 't' || kind == 'V' || kind == 'B';
}

// Whether values of this type can be part of a cycle: it can hold an object
// (a struct can, when one of its slots can).
static bool qiq_descriptor_may_cycle(const char *descriptor) {
    const char *end = qiq_skip_descriptor(descriptor);
    for (const char *cursor = descriptor; cursor < end; cursor++) {
        if (*cursor == 'o') return true;
        if (*cursor == 'S' || *cursor == 'B') {
            if (strchr(qiq_class_reference_fields[QIQ_STRUCT_DESCRIPTOR_CLASS(cursor)], '2') != NULL) return true;
            cursor = strchr(cursor, ';');
        } else if (*cursor == 't') {
            cursor = strchr(cursor, ';');
        }
    }
    return false;
}

// Map flags for values of this type (see qiq_map_new): a struct is in a
// box, a reference.
static int qiq_contents_flags(const char *descriptor) {
    bool reference = qiq_is_reference_descriptor(*descriptor) || *descriptor == 'S';
    return (reference ? 1 : 0) | (qiq_descriptor_may_cycle(descriptor) ? QIQ_CONTENTS_MAY_CYCLE : 0);
}

// Array flags for elements of this type (see qiq_array_create): structs
// are inline.
static int qiq_element_flags(const char *element) {
    if (*element != 'S') return qiq_contents_flags(element);
    int64_t class_id = QIQ_STRUCT_DESCRIPTOR_CLASS(element);
    const char *mask = qiq_class_reference_fields[class_id];
    if (strspn(mask, "0") == strlen(mask)) return 0;
    return (int)(QIQ_ELEMENTS_ARE_STRUCTS | ((uint32_t)class_id << QIQ_STRUCT_ID_SHIFT)) | (strchr(mask, '2') != NULL ? QIQ_CONTENTS_MAY_CYCLE : 0);
}

// The slots a value of this type takes inline: a struct's, or one.
static size_t qiq_descriptor_slots(const char *descriptor) {
    if (*descriptor == 'V') descriptor++;
    return *descriptor == 'S' ? QIQ_STRUCT_SLOTS(QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)) : 1;
}

static int64_t qiq_element_size(const char *element) {
    return *element == 'b' || *element == 'y' ? 1 : 8 * (int64_t)qiq_descriptor_slots(element);
}

// An array element as a payload: a struct's is its address.
static uint64_t qiq_load_element(const void *data, int64_t index, const char *element) {
    if (*element == 'b' || *element == 'y') return ((const uint8_t *)data)[index];
    if (*element == 'S') return (uint64_t)(uintptr_t)((const uint64_t *)data + index * (int64_t)qiq_descriptor_slots(element));
    return ((const uint64_t *)data)[index];
}

// Moves the struct of class `class_id` json decoding made in `box` to
// `to`, releasing what was there; the emptied box is freed.
static void qiq_move_struct(int64_t class_id, void *to, void *box) {
    size_t bytes = 8 * QIQ_STRUCT_SLOTS(class_id);
    qiq_struct_elements_release(qiq_class_reference_fields[class_id], to, 1);
    memcpy(to, box, bytes);
    memset(box, 0, bytes);
    qiq_release(box);
}

// The type as written in qiq, for error messages.
static void qiq_descriptor_name(const char *descriptor, char *out, size_t size) {
    if (*descriptor == 'V') descriptor++;
    switch (*descriptor) {
    case 'S': snprintf(out, size, "%s", qiq_class_names[QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)]); break;
    case 'B': snprintf(out, size, "?%s", qiq_class_names[QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)]); break;
    case 'i': snprintf(out, size, "int"); break;
    case 'd': snprintf(out, size, "double"); break;
    case 'b': snprintf(out, size, "bool"); break;
    case 'y': snprintf(out, size, "byte"); break;
    case 's': snprintf(out, size, "string"); break;
    case 'c': snprintf(out, size, "char"); break;
    case 'n': snprintf(out, size, "null"); break;
    case 'N': {
        char scalar[16];
        qiq_descriptor_name(descriptor + 1, scalar, sizeof scalar);
        snprintf(out, size, "?%s", scalar);
        break;
    }
    case 'a': {
        char element[128];
        qiq_descriptor_name(descriptor + 1, element, sizeof element);
        snprintf(out, size, "%s[]", element);
        break;
    }
    case 'm': {
        char key[64];
        char value[128];
        const char *value_descriptor = qiq_skip_descriptor(descriptor + 1);
        qiq_descriptor_name(descriptor + 1, key, sizeof key);
        qiq_descriptor_name(value_descriptor, value, sizeof value);
        snprintf(out, size, "map[%s, %s]", key, value);
        break;
    }
    case 't': {
        size_t used = (size_t)snprintf(out, size, "(");
        for (const char *element = qiq_tuple_elements(descriptor); *element != ')' && used < size; element = qiq_skip_descriptor(element)) {
            char name[128];
            qiq_descriptor_name(element, name, sizeof name);
            used += (size_t)snprintf(out + used, size - used, "%s%s", element == qiq_tuple_elements(descriptor) ? "" : ", ", name);
        }
        if (used < size) snprintf(out + used, size - used, ")");
        break;
    }
    default:
        snprintf(out, size, "%s", qiq_class_names[strtol(descriptor + 1, NULL, 10)]);
        break;
    }
}

// Walks a class's public fields: calls `visit` with each name (and its
// length), slot, and descriptor; stops early when it returns false.
typedef bool (*QiqFieldVisitor)(void *context, const char *name, size_t name_length, int64_t slot, const char *descriptor);

static int64_t qiq_class_fields(int64_t class_id, QiqFieldVisitor visit, void *context) {
    const char *cursor = qiq_class_json[class_id];
    int64_t field_count = strtol(cursor, (char **)&cursor, 10);
    cursor++;  // '|'
    // A case of an enum whose cases carry values: "=Name;", its "type".
    if (*cursor == '=') cursor = strchr(cursor, ';') + 1;
    while (visit != NULL && *cursor != '\0') {
        const char *name = cursor;
        const char *colon = strchr(name, ':');
        char *after_slot;
        int64_t slot = strtol(colon + 1, &after_slot, 10);
        const char *descriptor = after_slot + 1;
        if (!visit(context, name, (size_t)(colon - name), slot, descriptor)) break;
        cursor = qiq_skip_descriptor(descriptor) + 1;  // ';'
    }
    return field_count;
}

// A class's public fields, read from qiq_class_json once, the first time
// json_encode or json_decode meets the class.
typedef struct {
    const char *name;
    size_t name_length;
    int64_t slot;
    const char *descriptor;
    bool first_of_name;  // no earlier field has this name
} QiqJsonField;

typedef struct {
    int64_t field_count;  // all fields, public or not
    size_t count;
    QiqJsonField *fields;
    // For a case of an enum whose cases carry values: its name, which
    // json_encode writes as "type"; else NULL.
    const char *type;
    size_t type_length;
} QiqJsonClass;

static QiqJsonClass **qiq_json_classes;
static size_t qiq_json_class_capacity;

static bool qiq_collect_field(void *context, const char *name, size_t name_length, int64_t slot, const char *descriptor) {
    QiqJsonClass *class = context;
    QiqJsonField *grown = realloc(class->fields, (class->count + 1) * sizeof *grown);
    if (grown == NULL) qiq_fatal("out of memory");
    class->fields = grown;
    bool first = true;
    for (size_t index = 0; index < class->count && first; index++) {
        first = !(grown[index].name_length == name_length && memcmp(grown[index].name, name, name_length) == 0);
    }
    grown[class->count++] = (QiqJsonField){name, name_length, slot, descriptor, first};
    return true;
}

static const QiqJsonClass *qiq_json_class(int64_t class_id) {
    size_t index = (size_t)class_id;
    if (index >= qiq_json_class_capacity) {
        size_t capacity = qiq_json_class_capacity ? qiq_json_class_capacity : 64;
        while (capacity <= index) capacity *= 2;
        QiqJsonClass **grown = realloc(qiq_json_classes, capacity * sizeof *grown);
        if (grown == NULL) qiq_fatal("out of memory");
        memset(grown + qiq_json_class_capacity, 0, (capacity - qiq_json_class_capacity) * sizeof *grown);
        qiq_json_classes = grown;
        qiq_json_class_capacity = capacity;
    }
    if (qiq_json_classes[index] == NULL) {
        QiqJsonClass *class = calloc(1, sizeof *class);
        if (class == NULL) qiq_fatal("out of memory");
        const char *json = qiq_class_json[class_id];
        bool special = json[0] == '!';
        class->field_count = qiq_class_fields(class_id, special ? NULL : qiq_collect_field, class);
        const char *tag = special ? NULL : strchr(json, '|') + 1;
        if (tag != NULL && *tag == '=') {
            class->type = tag + 1;
            class->type_length = (size_t)(strchr(tag, ';') - tag - 1);
        }
        qiq_json_classes[index] = class;
    }
    return qiq_json_classes[index];
}

// ---------------------------------------------------------------------------
// Output buffer

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} QiqBuffer;

__attribute__((noinline, cold)) static void qiq_buffer_grow(QiqBuffer *buffer, size_t length) {
    size_t capacity = buffer->capacity ? buffer->capacity : 256;
    while (buffer->length + length + 1 > capacity) capacity *= 2;
    char *grown = realloc(buffer->data, capacity);
    if (grown == NULL) qiq_fatal("out of memory");
    buffer->data = grown;
    buffer->capacity = capacity;
}

// Inlined everywhere, so an append of a constant length (a comma, a quote,
// a brace) is a store rather than a call to memcpy. Left to the compiler,
// whether it gets that depends on how big its callers are.
__attribute__((always_inline)) static inline void qiq_buffer_add(QiqBuffer *buffer, const char *bytes, size_t length) {
    if (buffer->length + length + 1 > buffer->capacity) qiq_buffer_grow(buffer, length);
    memcpy(buffer->data + buffer->length, bytes, length);
    buffer->length += length;
}

__attribute__((always_inline)) static inline void qiq_buffer_text(QiqBuffer *buffer, const char *text) {
    qiq_buffer_add(buffer, text, strlen(text));
}

// ---------------------------------------------------------------------------
// json_encode

typedef struct {
    QiqBuffer out;
    bool pretty;
    int depth;
    const char *error;
    char detail[200];  // an error that names something, which error points to
    // For std/async's parallel, not JSON text: see "Between processes".
    bool wire;
} QiqEncoder;

static void qiq_encode_value(QiqEncoder *encoder, const char *descriptor, uint64_t payload);
static void qiq_encode_string(QiqBuffer *out, const char *text);

// std/time's values, as ISO 8601 text: a DateTime as
// "2026-11-22T10:30:00+01:00" (with the microseconds when it has any), a
// Duration as "PT1H30M" (or "P2DT3H", "-PT0.5S").
static void qiq_encode_time_value(QiqEncoder *encoder, const char *json, const int64_t *slots) {
    char *end;
    if (json[1] == 'S') {
        // A value written as one of its strings (a Url).
        qiq_encode_string(&encoder->out, (const char *)(uintptr_t)slots[strtol(json + 2, NULL, 10)]);
        return;
    }
    if (json[1] == 'E') {
        // A backed enum, written as its value: "!ES<slot>" or "!EI<slot>".
        int64_t value = slots[strtol(json + 3, NULL, 10)];
        if (json[2] == 'S') {
            qiq_encode_string(&encoder->out, (const char *)(uintptr_t)value);
        } else {
            char number[24];
            qiq_format_int(number, value);
            qiq_buffer_text(&encoder->out, number);
        }
        return;
    }
    if (json[1] == 'N') {
        encoder->error = "a pure enum can't be written as JSON: only a backed enum (enum Name: string, or enum Name: int) has a value to write";
        return;
    }
    if (json[1] == 'T') {
        int64_t micros = slots[strtol(json + 2, &end, 10)];
        const char *zone = (const char *)(uintptr_t)slots[strtol(end + 1, NULL, 10)];
        if (qiq_json_datetime_format == NULL) {
            encoder->error = "internal error: DateTime's formatter isn't linked in";
            return;
        }
        int64_t micro = micros % 1000000;
        char *text = qiq_json_datetime_format(micro != 0 ? "Y-m-d\\TH:i:s.uP" : "Y-m-d\\TH:i:sP", micros, zone);
        if (text == NULL) {
            encoder->error = "a DateTime couldn't be written";
            return;
        }
        qiq_encode_string(&encoder->out, text);
        qiq_release(text);
        return;
    }
    int64_t micros = slots[strtol(json + 2, NULL, 10)];
    char text[96];
    size_t length = 0;
    uint64_t left = micros < 0 ? (uint64_t)-(micros + 1) + 1 : (uint64_t)micros;
    if (micros < 0) text[length++] = '-';
    text[length++] = 'P';
    uint64_t days = left / 86400000000ULL, rest = left % 86400000000ULL;
    if (days > 0) length += (size_t)snprintf(text + length, sizeof text - length, "%lluD", (unsigned long long)days);
    if (rest > 0 || days == 0) {
        text[length++] = 'T';
        uint64_t hours = rest / 3600000000ULL, minutes = rest / 60000000ULL % 60, seconds = rest / 1000000ULL % 60, fraction = rest % 1000000ULL;
        if (hours > 0) length += (size_t)snprintf(text + length, sizeof text - length, "%lluH", (unsigned long long)hours);
        if (minutes > 0) length += (size_t)snprintf(text + length, sizeof text - length, "%lluM", (unsigned long long)minutes);
        if (seconds > 0 || fraction > 0 || (hours == 0 && minutes == 0)) {
            length += (size_t)snprintf(text + length, sizeof text - length, "%llu", (unsigned long long)seconds);
            if (fraction > 0) {
                char digits[8];
                snprintf(digits, sizeof digits, "%06llu", (unsigned long long)fraction);
                for (int last = 5; last > 0 && digits[last] == '0'; last--) digits[last] = '\0';
                length += (size_t)snprintf(text + length, sizeof text - length, ".%s", digits);
            }
            text[length++] = 'S';
        }
    }
    text[length] = '\0';
    qiq_encode_string(&encoder->out, text);
}

static void qiq_encode_newline(QiqEncoder *encoder) {
    if (!encoder->pretty) return;
    qiq_buffer_add(&encoder->out, "\n", 1);
    for (int level = 0; level < encoder->depth; level++) qiq_buffer_add(&encoder->out, "    ", 4);
}

static void qiq_encode_string(QiqBuffer *out, const char *text) {
    qiq_buffer_add(out, "\"", 1);
    const unsigned char *cursor = (const unsigned char *)text;
    const unsigned char *run = cursor;
    for (;; cursor++) {
        while (*cursor >= 0x20 && *cursor != '"' && *cursor != '\\') cursor++;
        if (*cursor == '\0') break;
        const char *escape = NULL;
        char unicode[8];
        switch (*cursor) {
        case '"': escape = "\\\""; break;
        case '\\': escape = "\\\\"; break;
        case '\b': escape = "\\b"; break;
        case '\f': escape = "\\f"; break;
        case '\n': escape = "\\n"; break;
        case '\r': escape = "\\r"; break;
        case '\t': escape = "\\t"; break;
        default:
            if (*cursor < 0x20) {
                snprintf(unicode, sizeof unicode, "\\u%04x", *cursor);
                escape = unicode;
            }
        }
        if (escape == NULL) continue;
        qiq_buffer_add(out, (const char *)run, (size_t)(cursor - run));
        qiq_buffer_text(out, escape);
        run = cursor + 1;
    }
    qiq_buffer_add(out, (const char *)run, (size_t)(cursor - run));
    qiq_buffer_add(out, "\"", 1);
}

// The shortest text that reads back as the same double, written as PHP's
// json_encode writes it: plain notation unless the exponent is below -4 or
// above 17 ("1.0e+20"), and no ".0" on whole numbers.
static void qiq_format_double(char *out, size_t size, double value) {
    static const double powers[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8};
    double magnitude = fabs(value);
    char *dst = out;
    if (signbit(value)) *dst++ = '-';
    // Most doubles in JSON have few digits: the fewest decimals k for which
    // n / 10^k, with n an integer below 10^15, is `value` again. Such n is
    // unique, so it's what the general case would find too.
    if (magnitude == 0.0 || (magnitude >= 1e-3 && magnitude < 1e15)) {
        for (int decimals = 0; decimals <= 8; decimals++) {
            double scaled = magnitude * powers[decimals];
            if (scaled >= 1e15) break;
            double whole = nearbyint(scaled);
            if (whole / powers[decimals] != magnitude) continue;
            char digits[24];
            int count = 0;
            uint64_t number = (uint64_t)whole;
            do {
                digits[count++] = (char)('0' + number % 10);
                number /= 10;
            } while (number != 0);
            // digits holds n backwards; at least decimals + 1 digits.
            while (count <= decimals) digits[count++] = '0';
            for (int index = count - 1; index >= decimals; index--) *dst++ = digits[index];
            if (decimals > 0) {
                *dst++ = '.';
                for (int index = decimals - 1; index >= 0; index--) *dst++ = digits[index];
            }
            *dst = '\0';
            return;
        }
    }
    // The fewest significant digits that read back. A normal double has
    // nearly 16 digits of precision, so if it has a representation of 15 or
    // fewer, rounding to 15 digits gives it, padded with zeros: try 15, then
    // 16 and 17. Subnormals have less precision, so they search from 1.
    char scientific[40];
    int precision = magnitude < DBL_MIN ? 1 : 15;
    for (; precision < 17; precision++) {
        snprintf(scientific, sizeof scientific, "%.*e", precision - 1, magnitude);
        if (strtod(scientific, NULL) == magnitude) break;
    }
    if (precision == 17) snprintf(scientific, sizeof scientific, "%.*e", precision - 1, magnitude);
    char digits[24];
    size_t count = 0;
    const char *cursor = scientific;
    for (; *cursor != 'e'; cursor++) {
        if (*cursor >= '0' && *cursor <= '9') digits[count++] = *cursor;
    }
    while (count > 1 && digits[count - 1] == '0') count--;
    int decimal_point = value == 0.0 ? 1 : atoi(cursor + 1) + 1;
    char *end = out + size - 1;
    if (decimal_point < 0 ? decimal_point < -3 : decimal_point > 17) {
        int exponent = decimal_point - 1;
        *dst++ = digits[0];
        *dst++ = '.';
        if (count == 1) *dst++ = '0';
        for (size_t index = 1; index < count; index++) *dst++ = digits[index];
        snprintf(dst, (size_t)(end - dst) + 1, "e%c%d", exponent < 0 ? '-' : '+', exponent < 0 ? -exponent : exponent);
        return;
    }
    if (decimal_point <= 0) {
        *dst++ = '0';
        *dst++ = '.';
        for (int index = decimal_point; index < 0; index++) *dst++ = '0';
        for (size_t index = 0; index < count; index++) *dst++ = digits[index];
    } else {
        for (int index = 0; index < decimal_point; index++) *dst++ = (size_t)index < count ? digits[index] : '0';
        if ((size_t)decimal_point < count) {
            *dst++ = '.';
            for (size_t index = (size_t)decimal_point; index < count; index++) *dst++ = digits[index];
        }
    }
    *dst = '\0';
}

static bool qiq_encode_open(QiqEncoder *encoder) {
    if (++encoder->depth > QIQ_JSON_MAX_DEPTH) {
        encoder->error = "maximum nesting depth of 512 exceeded (is there a reference cycle?)";
        return false;
    }
    return true;
}

typedef struct {
    QiqEncoder *encoder;
    const int64_t *slots;
    bool first;
} QiqObjectEncoding;

static bool qiq_encode_field(void *context, const char *name, size_t name_length, int64_t slot, const char *descriptor) {
    QiqObjectEncoding *object = context;
    QiqEncoder *encoder = object->encoder;
    // A string, char, object, or tuple that can't be null ("V") and has no
    // value is a late property that was never set: there's nothing to write,
    // and null would make JSON this class can't be decoded from. (Arrays and
    // maps that can't be null have no value when they're empty.)
    if (descriptor[0] == 'V' && (descriptor[1] == 's' || descriptor[1] == 'c' || descriptor[1] == 'o' || descriptor[1] == 't')
        && object->slots[slot] == 0) {
        snprintf(encoder->detail, sizeof encoder->detail, "property '%.*s' is late and was never set", (int)name_length, name);
        encoder->error = encoder->detail;
        return false;
    }
    if (!object->first) qiq_buffer_add(&encoder->out, ",", 1);
    object->first = false;
    qiq_encode_newline(encoder);
    qiq_buffer_add(&encoder->out, "\"", 1);
    qiq_buffer_add(&encoder->out, name, name_length);
    qiq_buffer_text(&encoder->out, encoder->pretty ? "\": " : "\":");
    // A struct is inline: its payload is where it is.
    const char *kind = descriptor[0] == 'V' ? descriptor + 1 : descriptor;
    qiq_encode_value(encoder, descriptor, *kind == 'S' ? (uint64_t)(uintptr_t)&object->slots[slot] : (uint64_t)object->slots[slot]);
    return encoder->error == NULL;
}

// ---------------------------------------------------------------------------
// Between processes. What a worker process sends its parent is the JSON that
// json_encode would write, so that it means the same, except that it's in
// memory only and has these, which are much quicker to write and read:
//   QIQ_WIRE_ARRAY, a byte for the type of the elements (their descriptor),
//     their number, and how many bytes follow (both int64): an array of ints,
//     doubles, bools, or bytes, as they are in memory; or of strings or
//     chars, as each one's length (uint32) and then all of their text.
//   QIQ_WIRE_DOUBLE and its 8 bytes, so any double, also INF and NAN.
// Neither byte can start a value in JSON.
#define QIQ_WIRE_ARRAY '\x01'
#define QIQ_WIRE_DOUBLE '\x02'
#define QIQ_WIRE_ARRAY_HEADER 18

// False for an array that has to be written as JSON.
static bool qiq_encode_wire_array(QiqEncoder *encoder, const char *element, void *array) {
    if (*element == 'V') element++;
    char kind = *element;
    if (strchr("idbysc", kind) == NULL) return false;
    int64_t count = QIQ_ARRAY_LENGTH(array);
    const void *data = QIQ_ARRAY_DATA(array);
    size_t size = (size_t)count * (kind == 'b' || kind == 'y' ? 1 : 8);
    bool text = kind == 's' || kind == 'c';
    if (text) {
        size = (size_t)count * 4;
        for (int64_t index = 0; index < count; index++) {
            const char *value = ((const char *const *)data)[index];
            size_t length = value == NULL ? UINT32_MAX : strlen(value);
            if (length >= UINT32_MAX) return false;
            size += length;
        }
    }
    QiqBuffer *out = &encoder->out;
    if (out->length + QIQ_WIRE_ARRAY_HEADER + size + 1 > out->capacity) qiq_buffer_grow(out, QIQ_WIRE_ARRAY_HEADER + size);
    char *to = out->data + out->length;
    int64_t bytes = (int64_t)size;
    to[0] = QIQ_WIRE_ARRAY;
    to[1] = kind;
    memcpy(to + 2, &count, 8);
    memcpy(to + 10, &bytes, 8);
    to += QIQ_WIRE_ARRAY_HEADER;
    if (text) {
        char *next = to + count * 4;
        for (int64_t index = 0; index < count; index++) {
            const char *value = ((const char *const *)data)[index];
            size_t length = strlen(value);
            uint32_t stored = (uint32_t)length;
            memcpy(to + index * 4, &stored, 4);
            memcpy(next, value, length);
            next += length;
        }
    } else {
        memcpy(to, data, size);
    }
    out->length += QIQ_WIRE_ARRAY_HEADER + size;
    return true;
}

static void qiq_encode_value(QiqEncoder *encoder, const char *descriptor, uint64_t payload) {
    if (encoder->error != NULL) return;
    if (*descriptor == 'V') descriptor++;
    char number[64];
    switch (*descriptor) {
    case 'i':
        qiq_format_int(number, (int64_t)payload);
        qiq_buffer_text(&encoder->out, number);
        return;
    case 'y':
        snprintf(number, sizeof number, "%u", (unsigned)(payload & 0xff));
        qiq_buffer_text(&encoder->out, number);
        return;
    case 'b':
        qiq_buffer_text(&encoder->out, payload ? "true" : "false");
        return;
    case 'd': {
        double value;
        memcpy(&value, &payload, sizeof value);
        if (encoder->wire) {
            number[0] = QIQ_WIRE_DOUBLE;
            memcpy(number + 1, &payload, sizeof payload);
            qiq_buffer_add(&encoder->out, number, 1 + sizeof payload);
            return;
        }
        if (!isfinite(value)) {
            encoder->error = "INF and NAN can't be encoded as JSON";
            return;
        }
        qiq_format_double(number, sizeof number, value);
        qiq_buffer_text(&encoder->out, number);
        return;
    }
    case 'n':
        qiq_buffer_text(&encoder->out, "null");
        return;
    case 'N':
        // A nullable scalar: null, or the scalar in its box.
        if (payload == 0) qiq_buffer_text(&encoder->out, "null");
        else qiq_encode_value(encoder, descriptor + 1, QIQ_BOX_VALUE(payload));
        return;
    default:
        break;
    }
    if (payload == 0) {
        qiq_buffer_text(&encoder->out, "null");
        return;
    }
    switch (*descriptor) {
    case 's':
    case 'c':
        qiq_encode_string(&encoder->out, (const char *)(uintptr_t)payload);
        return;
    case 't': {
        // A tuple, as an array of its values (an object's fields).
        const uint64_t *fields = (const uint64_t *)(uintptr_t)payload;
        if (!qiq_encode_open(encoder)) return;
        qiq_buffer_add(&encoder->out, "[", 1);
        size_t slot = 0;
        for (const char *element = qiq_tuple_elements(descriptor); *element != ')' && encoder->error == NULL; element = qiq_skip_descriptor(element)) {
            if (slot > 0) qiq_buffer_add(&encoder->out, ",", 1);
            qiq_encode_newline(encoder);
            const char *kind = element[0] == 'V' ? element + 1 : element;
            qiq_encode_value(encoder, element, *kind == 'S' ? (uint64_t)(uintptr_t)&fields[slot] : fields[slot]);
            slot += qiq_descriptor_slots(element);
        }
        encoder->depth--;
        qiq_encode_newline(encoder);
        qiq_buffer_add(&encoder->out, "]", 1);
        return;
    }
    case 'a': {
        void *array = (void *)(uintptr_t)payload;
        int64_t length = QIQ_ARRAY_LENGTH(array);
        if (length == 0) {
            qiq_buffer_text(&encoder->out, "[]");
            return;
        }
        if (encoder->wire && encoder->depth < QIQ_JSON_MAX_DEPTH && qiq_encode_wire_array(encoder, descriptor + 1, array)) return;
        if (!qiq_encode_open(encoder)) return;
        qiq_buffer_add(&encoder->out, "[", 1);
        for (int64_t index = 0; index < length && encoder->error == NULL; index++) {
            if (index > 0) qiq_buffer_add(&encoder->out, ",", 1);
            qiq_encode_newline(encoder);
            qiq_encode_value(encoder, descriptor + 1, qiq_load_element(QIQ_ARRAY_DATA(array), index, descriptor + 1));
        }
        encoder->depth--;
        qiq_encode_newline(encoder);
        qiq_buffer_add(&encoder->out, "]", 1);
        return;
    }
    case 'm': {
        void *map = (void *)(uintptr_t)payload;
        size_t count = qiq_map_size(map);
        if (count == 0) {
            qiq_buffer_text(&encoder->out, "{}");
            return;
        }
        if (!qiq_encode_open(encoder)) return;
        // Entries in insertion order, as PHP writes them.
        uint64_t *keys = malloc(count * sizeof *keys);
        uint64_t *values = malloc(count * sizeof *values);
        if (keys == NULL || values == NULL) qiq_fatal("out of memory");
        qiq_map_collect(map, keys, values);
        const char *key_descriptor = descriptor + 1;
        const char *value_descriptor = qiq_skip_descriptor(key_descriptor);
        qiq_buffer_add(&encoder->out, "{", 1);
        for (size_t index = 0; index < count && encoder->error == NULL; index++) {
            if (index > 0) qiq_buffer_add(&encoder->out, ",", 1);
            qiq_encode_newline(encoder);
            uint64_t key = keys[index];
            // Keys are strings in JSON: numbers and bools are written as text.
            switch (*key_descriptor) {
            case 's':
            case 'c':
                qiq_encode_string(&encoder->out, (const char *)(uintptr_t)key);
                break;
            case 'i': {
                int length = qiq_format_int(number + 1, (int64_t)key);
                number[0] = '"';
                number[length + 1] = '"';
                number[length + 2] = '\0';
                qiq_buffer_text(&encoder->out, number);
                break;
            }
            case 'd': {
                double value;
                memcpy(&value, &key, sizeof value);
                if (!isfinite(value)) {
                    if (!encoder->wire) {
                        encoder->error = "INF and NAN can't be encoded as JSON";
                        break;
                    }
                    qiq_buffer_text(&encoder->out, isnan(value) ? "\"nan\"" : value > 0 ? "\"inf\"" : "\"-inf\"");
                    break;
                }
                number[0] = '"';
                qiq_format_double(number + 1, sizeof number - 2, value);
                strcat(number, "\"");
                qiq_buffer_text(&encoder->out, number);
                break;
            }
            default:
                qiq_buffer_text(&encoder->out, key ? "\"true\"" : "\"false\"");
                break;
            }
            qiq_buffer_text(&encoder->out, encoder->pretty ? ": " : ":");
            qiq_encode_value(encoder, value_descriptor, values[index]);
        }
        free(keys);
        free(values);
        encoder->depth--;
        qiq_encode_newline(encoder);
        qiq_buffer_add(&encoder->out, "}", 1);
        return;
    }
    default: {
        // An object: its own class's public properties. A struct: its
        // class's, the class its descriptor names.
        const int64_t *slots = (const int64_t *)(uintptr_t)payload;
        // A `?Point`'s box is an object of the struct's class.
        int64_t class_id = *descriptor == 'S' || *descriptor == 'B' ? QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor) : QIQ_CLASS_ID(slots);
        const char *json = qiq_class_json[class_id];
        if (json[0] == '!') {
            qiq_encode_time_value(encoder, json, slots);
            return;
        }
        if (!qiq_encode_open(encoder)) return;
        QiqObjectEncoding object = {encoder, slots, true};
        size_t start = encoder->out.length;
        qiq_buffer_add(&encoder->out, "{", 1);
        const QiqJsonClass *class = qiq_json_class(class_id);
        // A case of an enum whose cases carry values: "type", its name,
        // first (see qiq_decode_case).
        if (class->type != NULL) {
            object.first = false;
            qiq_encode_newline(encoder);
            qiq_buffer_text(&encoder->out, encoder->pretty ? "\"type\": \"" : "\"type\":\"");
            qiq_buffer_add(&encoder->out, class->type, class->type_length);
            qiq_buffer_add(&encoder->out, "\"", 1);
        }
        for (size_t index = 0; index < class->count; index++) {
            const QiqJsonField *field = &class->fields[index];
            if (!qiq_encode_field(&object, field->name, field->name_length, field->slot, field->descriptor)) break;
        }
        encoder->depth--;
        if (object.first) {
            encoder->out.length = start;
            qiq_buffer_text(&encoder->out, "{}");
            return;
        }
        qiq_encode_newline(encoder);
        qiq_buffer_add(&encoder->out, "}", 1);
        return;
    }
    }
}

QIQ_GUARDED(char *, qiq_json_encode, NULL, (const char *descriptor, uint64_t payload, bool pretty),
            (descriptor, payload, pretty)) {
    QiqEncoder encoder = {.pretty = pretty};
    qiq_encode_value(&encoder, descriptor, payload);
    if (encoder.error != NULL) {
        free(encoder.out.data);
        qiq_throw(QIQ_JSON_EXCEPTION, encoder.error);
    }
    char *text = qiq_string_from(encoder.out.data, encoder.out.length);
    free(encoder.out.data);
    return text;
}

// In a worker process: sends the value to the parent, and ends the process.
QIQ_GUARDED_VOID(qiq_wire_send, (const char *descriptor, uint64_t payload), (descriptor, payload)) {
    QiqEncoder encoder = {.wire = true};
    // Process.c's sign of a result, not an exception.
    qiq_buffer_text(&encoder.out, "v");
    qiq_encode_value(&encoder, descriptor, payload);
    if (encoder.error != NULL) {
        free(encoder.out.data);
        qiq_throw(QIQ_JSON_EXCEPTION, encoder.error);
    }
    qiq_worker_finish(encoder.out.data, encoder.out.length);
}

// ---------------------------------------------------------------------------
// json_decode

// One step of the path to a value: a key (not NUL-terminated) or, when key
// is NULL, an index.
typedef struct {
    const char *key;
    size_t key_length;
    int64_t index;
} QiqPathPart;

// Objects and arrays nest at most QIQ_JSON_MAX_DEPTH deep, each adding one
// part, and one more is pushed before the depth is checked.
#define QIQ_JSON_PATH_PARTS (QIQ_JSON_MAX_DEPTH + 2)

typedef struct {
    const char *text;
    const char *cursor;
    int depth;
    bool failed;
    bool syntax;   // the error is a syntax error
    bool wire;     // from a worker process: see "Between processes"
    bool require_all;  // json_decode's requireAll: see qiq_decode_object
    char error[512];
    // Where the parse is, as the keys and indexes leading to it; written out
    // as text ("$.orders[3].id") only for an error.
    QiqPathPart *path;
    size_t path_length;
} QiqDecoder;

static void qiq_decoder_start(QiqDecoder *decoder, const char *text, QiqPathPart *path) {
    decoder->text = text;
    decoder->cursor = text;
    decoder->depth = 0;
    decoder->failed = false;
    decoder->syntax = false;
    decoder->wire = false;
    decoder->require_all = false;
    decoder->error[0] = '\0';
    decoder->path = path;
    decoder->path_length = 0;
}

static void qiq_skip_space(QiqDecoder *decoder) {
    while (*decoder->cursor == ' ' || *decoder->cursor == '\t' || *decoder->cursor == '\n' || *decoder->cursor == '\r') {
        decoder->cursor++;
    }
}

static void qiq_syntax_error(QiqDecoder *decoder, const char *expected) {
    if (decoder->failed) return;
    decoder->failed = true;
    decoder->syntax = true;
    int line = 1;
    int column = 1;
    for (const char *cursor = decoder->text; cursor < decoder->cursor; cursor++) {
        if (*cursor == '\n') {
            line++;
            column = 1;
        } else if ((*cursor & 0xc0) != 0x80) {
            column++;
        }
    }
    if (*decoder->cursor == '\0') {
        snprintf(decoder->error, sizeof decoder->error, "syntax error at line %d, column %d: unexpected end of JSON, expected %s",
                 line, column, expected);
    } else {
        snprintf(decoder->error, sizeof decoder->error, "syntax error at line %d, column %d: expected %s", line, column, expected);
    }
}

static void qiq_path_error(QiqDecoder *decoder, const char *message) {
    if (decoder->failed) return;
    decoder->failed = true;
    // The path as text, at most 511 bytes: a part that doesn't fit is left
    // out.
    char path[512];
    size_t length = 0;
    for (size_t index = 0; index < decoder->path_length; index++) {
        const QiqPathPart *part = &decoder->path[index];
        int written;
        if (part->key == NULL) {
            written = snprintf(path + length, sizeof path - length, "[%lld]", (long long)part->index);
        } else {
            const char *key = part->key;
            size_t key_length = part->key_length;
            bool plain = key_length > 0 && ((*key >= 'a' && *key <= 'z') || (*key >= 'A' && *key <= 'Z') || *key == '_');
            for (size_t at = 0; at < key_length && plain; at++) {
                char c = key[at];
                plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            }
            written = snprintf(path + length, sizeof path - length, plain ? ".%.*s" : "[\"%.*s\"]", (int)key_length, key);
        }
        if (written > 0 && length + (size_t)written < sizeof path) length += (size_t)written;
    }
    snprintf(decoder->error, sizeof decoder->error, "$%.*s: %s", (int)length, path, message);
}

// The kind of JSON value starting at the cursor, for type errors.
static const char *qiq_json_kind(char first) {
    switch (first) {
    case '{': return "an object";
    case '[': return "an array";
    case '"': return "a string";
    case 't':
    case 'f': return "a bool";
    case 'n': return "null";
    default: return "a number";
    }
}

static void qiq_type_error(QiqDecoder *decoder, const char *descriptor, const char *found) {
    char expected[256];
    char message[400];
    qiq_descriptor_name(descriptor, expected, sizeof expected);
    snprintf(message, sizeof message, "expected %s, found %s", expected, found);
    qiq_path_error(decoder, message);
}

// Push a step onto the path; each returns the length to restore after.
static size_t qiq_path_push_index(QiqDecoder *decoder, int64_t index) {
    size_t saved = decoder->path_length;
    if (saved < QIQ_JSON_PATH_PARTS) decoder->path[decoder->path_length++] = (QiqPathPart){NULL, 0, index};
    return saved;
}

// The key must stay readable until the path is restored.
static size_t qiq_path_push_key(QiqDecoder *decoder, const char *key, size_t key_length) {
    size_t saved = decoder->path_length;
    if (saved < QIQ_JSON_PATH_PARTS) decoder->path[decoder->path_length++] = (QiqPathPart){key, key_length, 0};
    return saved;
}

static bool qiq_match_literal(QiqDecoder *decoder, const char *literal) {
    size_t length = strlen(literal);
    if (strncmp(decoder->cursor, literal, length) != 0) {
        qiq_syntax_error(decoder, "a JSON value");
        return false;
    }
    decoder->cursor += length;
    return true;
}

static void qiq_add_utf8(QiqBuffer *buffer, uint32_t code) {
    char bytes[4];
    size_t length = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    if (length == 1) {
        bytes[0] = (char)code;
    } else {
        for (size_t index = length - 1; index > 0; index--) {
            bytes[index] = (char)(0x80 | (code & 0x3f));
            code >>= 6;
        }
        bytes[0] = (char)((length == 2 ? 0xc0 : length == 3 ? 0xe0 : 0xf0) | code);
    }
    qiq_buffer_add(buffer, bytes, length);
}

static int qiq_hex4(const char *cursor) {
    int value = 0;
    for (int index = 0; index < 4; index++) {
        char c = cursor[index];
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return -1;
        value = value * 16 + digit;
    }
    return value;
}

// Parses a JSON string at the cursor into `out` (NUL-terminated, malloc'd
// buffer the caller frees). Returns false on a syntax error.
static bool qiq_parse_string(QiqDecoder *decoder, QiqBuffer *out) {
    decoder->cursor++;  // opening quote
    for (;;) {
        unsigned char c = (unsigned char)*decoder->cursor;
        if (c == '"') {
            decoder->cursor++;
            qiq_buffer_add(out, "", 0);  // makes sure there is room for the NUL
            out->data[out->length] = '\0';
            return true;
        }
        if (c == '\0') {
            qiq_syntax_error(decoder, "'\"' to end the string");
            return false;
        }
        if (c < 0x20) {
            qiq_syntax_error(decoder, "an escape such as \\n instead of a control character in a string");
            return false;
        }
        if (c != '\\') {
            const char *run = decoder->cursor;
            while ((unsigned char)*decoder->cursor >= 0x20 && *decoder->cursor != '"' && *decoder->cursor != '\\') decoder->cursor++;
            qiq_buffer_add(out, run, (size_t)(decoder->cursor - run));
            continue;
        }
        decoder->cursor++;
        char escape = *decoder->cursor;
        const char *simple = NULL;
        switch (escape) {
        case '"': simple = "\""; break;
        case '\\': simple = "\\"; break;
        case '/': simple = "/"; break;
        case 'b': simple = "\b"; break;
        case 'f': simple = "\f"; break;
        case 'n': simple = "\n"; break;
        case 'r': simple = "\r"; break;
        case 't': simple = "\t"; break;
        case 'u': {
            int code = qiq_hex4(decoder->cursor + 1);
            if (code < 0) {
                decoder->cursor++;
                qiq_syntax_error(decoder, "four hex digits after \\u");
                return false;
            }
            decoder->cursor += 5;
            uint32_t value = (uint32_t)code;
            if (value >= 0xd800 && value <= 0xdbff) {
                int low = decoder->cursor[0] == '\\' && decoder->cursor[1] == 'u' ? qiq_hex4(decoder->cursor + 2) : -1;
                if (low < 0xdc00 || low > 0xdfff) {
                    qiq_syntax_error(decoder, "a low surrogate (\\udc00 to \\udfff) after a high surrogate");
                    return false;
                }
                decoder->cursor += 6;
                value = 0x10000 + ((value - 0xd800) << 10) + ((uint32_t)low - 0xdc00);
            } else if (value >= 0xdc00 && value <= 0xdfff) {
                qiq_syntax_error(decoder, "a high surrogate before a low surrogate");
                return false;
            }
            if (value == 0) {
                qiq_path_error(decoder, "strings can't contain \\u0000");
                return false;
            }
            qiq_add_utf8(out, value);
            continue;
        }
        default:
            qiq_syntax_error(decoder, "a valid escape (\\\" \\\\ \\/ \\b \\f \\n \\r \\t \\uXXXX)");
            return false;
        }
        qiq_buffer_add(out, simple, 1);
        decoder->cursor++;
    }
}

// Parses a JSON string at the cursor into `*text` and `*length`: the JSON's
// own bytes when the string has no escapes, else `out`'s (the caller frees
// out.data). Returns false on a syntax error.
static bool qiq_parse_string_view(QiqDecoder *decoder, QiqBuffer *out, const char **text, size_t *length) {
    const char *start = decoder->cursor + 1;
    const unsigned char *c = (const unsigned char *)start;
    while (*c >= 0x20 && *c != '"' && *c != '\\') c++;
    if (*c == '"') {
        *text = start;
        *length = (size_t)((const char *)c - start);
        decoder->cursor = (const char *)c + 1;
        return true;
    }
    if (!qiq_parse_string(decoder, out)) return false;
    *text = out->data;
    *length = out->length;
    return true;
}

static const double qiq_powers_of_ten[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                           1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

// A number token qiq_scan_number accepted, as a double, when it has at most
// 15 digits and its power of ten is within 10^22 either way: then the digits
// and the power are both exact doubles, and the one multiplication or
// division between them rounds correctly, as strtod does. Returns false for
// other numbers.
static bool qiq_fast_double(const char *token, size_t length, double *out) {
    const char *c = token;
    const char *end = token + length;
    bool negative = *c == '-';
    if (negative) c++;
    uint64_t digits = 0;
    int count = 0;
    int exponent = 0;
    for (; c < end && *c >= '0' && *c <= '9'; c++, count++) digits = digits * 10 + (uint64_t)(*c - '0');
    if (c < end && *c == '.') {
        for (c++; c < end && *c >= '0' && *c <= '9'; c++, count++, exponent--) digits = digits * 10 + (uint64_t)(*c - '0');
    }
    if (count > 15) return false;
    if (c < end) {
        // 'e' or 'E', an optional sign, then digits.
        c++;
        bool below = *c == '-';
        if (*c == '+' || *c == '-') c++;
        if (end - c > 3) return false;
        int power = 0;
        for (; c < end; c++) power = power * 10 + (*c - '0');
        exponent += below ? -power : power;
    }
    if (exponent < -22 || exponent > 22) return false;
    double value = (double)digits;
    value = exponent < 0 ? value / qiq_powers_of_ten[-exponent] : value * qiq_powers_of_ten[exponent];
    *out = negative ? -value : value;
    return true;
}

// Reads a number token; `*integer` says whether it has no fraction or
// exponent. Returns its length, or 0 after a syntax error.
static size_t qiq_scan_number(QiqDecoder *decoder, bool *integer) {
    const char *start = decoder->cursor;
    const char *c = start;
    *integer = true;
    if (*c == '-') c++;
    if (*c == '0') {
        c++;
    } else if (*c >= '1' && *c <= '9') {
        while (*c >= '0' && *c <= '9') c++;
    } else {
        decoder->cursor = c;
        qiq_syntax_error(decoder, "a digit");
        return 0;
    }
    if (*c == '.') {
        *integer = false;
        c++;
        if (!(*c >= '0' && *c <= '9')) {
            decoder->cursor = c;
            qiq_syntax_error(decoder, "a digit after the decimal point");
            return 0;
        }
        while (*c >= '0' && *c <= '9') c++;
    }
    if (*c == 'e' || *c == 'E') {
        *integer = false;
        c++;
        if (*c == '+' || *c == '-') c++;
        if (!(*c >= '0' && *c <= '9')) {
            decoder->cursor = c;
            qiq_syntax_error(decoder, "a digit in the exponent");
            return 0;
        }
        while (*c >= '0' && *c <= '9') c++;
    }
    return (size_t)(c - start);
}

static bool qiq_skip_value(QiqDecoder *decoder);
static bool qiq_decode_value(QiqDecoder *decoder, const char *descriptor, uint64_t *out);

// Skips a value of any type (for object keys the class doesn't have),
// checking its syntax.
static bool qiq_skip_value(QiqDecoder *decoder) {
    qiq_skip_space(decoder);
    char first = *decoder->cursor;
    if (decoder->wire && first == QIQ_WIRE_DOUBLE) {
        decoder->cursor += 9;
        return true;
    }
    if (decoder->wire && first == QIQ_WIRE_ARRAY) {
        int64_t bytes;
        memcpy(&bytes, decoder->cursor + 10, 8);
        decoder->cursor += QIQ_WIRE_ARRAY_HEADER + bytes;
        return true;
    }
    if (first == '"') {
        QiqBuffer text = {0};
        bool ok = qiq_parse_string(decoder, &text);
        free(text.data);
        return ok;
    }
    if (first == 't') return qiq_match_literal(decoder, "true");
    if (first == 'f') return qiq_match_literal(decoder, "false");
    if (first == 'n') return qiq_match_literal(decoder, "null");
    if (first == '-' || (first >= '0' && first <= '9')) {
        bool integer;
        size_t length = qiq_scan_number(decoder, &integer);
        decoder->cursor += length;
        return length > 0;
    }
    if (first != '[' && first != '{') {
        qiq_syntax_error(decoder, "a JSON value");
        return false;
    }
    if (++decoder->depth > QIQ_JSON_MAX_DEPTH) {
        qiq_path_error(decoder, "maximum nesting depth of 512 exceeded");
        return false;
    }
    char close = first == '[' ? ']' : '}';
    decoder->cursor++;
    qiq_skip_space(decoder);
    if (*decoder->cursor == close) {
        decoder->cursor++;
        decoder->depth--;
        return true;
    }
    for (;;) {
        if (close == '}') {
            qiq_skip_space(decoder);
            if (*decoder->cursor != '"') {
                qiq_syntax_error(decoder, "a string key");
                return false;
            }
            if (!qiq_skip_value(decoder)) return false;
            qiq_skip_space(decoder);
            if (*decoder->cursor != ':') {
                qiq_syntax_error(decoder, "':' after the key");
                return false;
            }
            decoder->cursor++;
        }
        if (!qiq_skip_value(decoder)) return false;
        qiq_skip_space(decoder);
        if (*decoder->cursor == ',') {
            decoder->cursor++;
            continue;
        }
        if (*decoder->cursor == close) {
            decoder->cursor++;
            decoder->depth--;
            return true;
        }
        qiq_syntax_error(decoder, close == ']' ? "',' or ']'" : "',' or '}'");
        return false;
    }
}

// What qiq_encode_wire_array wrote.
static bool qiq_decode_wire_array(QiqDecoder *decoder, const char *descriptor, uint64_t *out) {
    const char *element = descriptor[0] == 'a' ? descriptor + 1 : "?";
    if (*element == 'V') element++;
    const char *from = decoder->cursor;
    if (*element != from[1]) {
        qiq_type_error(decoder, descriptor, "another type of array");
        return false;
    }
    int64_t count;
    int64_t bytes;
    memcpy(&count, from + 2, 8);
    memcpy(&bytes, from + 10, 8);
    from += QIQ_WIRE_ARRAY_HEADER;
    decoder->cursor = from + bytes;
    void *array = qiq_array_create(count, qiq_element_size(element), qiq_element_flags(element));
    if (*element == 's' || *element == 'c') {
        char **items = QIQ_ARRAY_DATA(array);
        const char *text = from + count * 4;
        for (int64_t index = 0; index < count; index++) {
            uint32_t length;
            memcpy(&length, from + index * 4, 4);
            items[index] = qiq_string_from(text, length);
            text += length;
        }
    } else {
        memcpy(QIQ_ARRAY_DATA(array), from, (size_t)bytes);
    }
    *out = (uint64_t)(uintptr_t)array;
    return true;
}

static bool qiq_decode_array(QiqDecoder *decoder, const char *descriptor, uint64_t *out) {
    const char *element = descriptor + 1;
    decoder->cursor++;  // '['
    uint64_t *items = NULL;
    size_t count = 0;
    size_t capacity = 0;
    bool ok = true;
    qiq_skip_space(decoder);
    if (*decoder->cursor == ']') {
        decoder->cursor++;
    } else {
        for (;;) {
            if (count == capacity) {
                capacity = capacity ? capacity * 2 : 8;
                uint64_t *grown = realloc(items, capacity * sizeof *items);
                if (grown == NULL) qiq_fatal("out of memory");
                items = grown;
            }
            size_t saved = qiq_path_push_index(decoder, (int64_t)count);
            ok = qiq_decode_value(decoder, element, &items[count]);
            decoder->path_length = saved;
            if (!ok) break;
            count++;
            qiq_skip_space(decoder);
            if (*decoder->cursor == ',') {
                decoder->cursor++;
                continue;
            }
            if (*decoder->cursor == ']') {
                decoder->cursor++;
                break;
            }
            qiq_syntax_error(decoder, "',' or ']'");
            ok = false;
            break;
        }
    }
    if (!ok) {
        // Structs are in boxes until they're moved into the array.
        if (qiq_is_reference_descriptor(*element) || *element == 'S') {
            for (size_t index = 0; index < count; index++) qiq_release((void *)(uintptr_t)items[index]);
        }
        free(items);
        return false;
    }
    int64_t size = qiq_element_size(element);
    void *array = qiq_array_create((int64_t)count, size, qiq_element_flags(element));
    for (size_t index = 0; index < count; index++) {
        if (*element == 'S') {
            qiq_move_struct(QIQ_STRUCT_DESCRIPTOR_CLASS(element), (char *)QIQ_ARRAY_DATA(array) + index * size, (void *)(uintptr_t)items[index]);
        } else if (size == 1) {
            ((uint8_t *)QIQ_ARRAY_DATA(array))[index] = (uint8_t)items[index];
        } else {
            ((uint64_t *)QIQ_ARRAY_DATA(array))[index] = items[index];
        }
    }
    free(items);
    *out = (uint64_t)(uintptr_t)array;
    return true;
}

// A JSON object key as a map key of the map's key type.
static bool qiq_decode_key(QiqDecoder *decoder, char kind, const char *text, uint64_t *out) {
    char message[300];
    switch (kind) {
    case 's':
        *out = (uint64_t)(uintptr_t)qiq_string_from(text, strlen(text));
        return true;
    case 'c': {
        size_t width = 0;
        if (*text != '\0') {
            unsigned char first = (unsigned char)*text;
            width = first < 0x80 ? 1 : (first & 0xe0) == 0xc0 ? 2 : (first & 0xf0) == 0xe0 ? 3 : 4;
        }
        if (width == 0 || text[width] != '\0') break;
        *out = (uint64_t)(uintptr_t)qiq_string_from(text, width);
        return true;
    }
    case 'i': {
        bool integer;
        QiqDecoder scan;
        qiq_decoder_start(&scan, text, decoder->path);
        size_t length = *text == '\0' ? 0 : qiq_scan_number(&scan, &integer);
        if (length == 0 || text[length] != '\0' || !integer) break;
        errno = 0;
        long long value = strtoll(text, NULL, 10);
        if (errno == ERANGE) break;
        *out = (uint64_t)(int64_t)value;
        return true;
    }
    case 'd': {
        char *end;
        double value = strtod(text, &end);
        if (*text == '\0' || *end != '\0' || (!isfinite(value) && !decoder->wire)) break;
        memcpy(out, &value, sizeof value);
        return true;
    }
    case 'b':
        if (strcmp(text, "true") == 0 || strcmp(text, "false") == 0) {
            *out = text[0] == 't';
            return true;
        }
        break;
    default:
        break;
    }
    char expected[32];
    char key_descriptor[2] = {kind, '\0'};
    qiq_descriptor_name(key_descriptor, expected, sizeof expected);
    snprintf(message, sizeof message, "key \"%.200s\" is not a valid %s", text, expected);
    qiq_path_error(decoder, message);
    return false;
}

// A JSON array of exactly as many values as the tuple has, as a tuple.
static bool qiq_decode_tuple(QiqDecoder *decoder, const char *descriptor, uint64_t *out) {
    int64_t class_id = strtol(descriptor + 1, NULL, 10);
    int64_t count = 0;
    int64_t slots = 0;
    for (const char *element = qiq_tuple_elements(descriptor); *element != ')'; element = qiq_skip_descriptor(element)) {
        count++;
        slots += (int64_t)qiq_descriptor_slots(element);
    }
    int64_t *tuple = qiq_object_new(slots, class_id);
    int64_t slot = 0;
    decoder->cursor++;  // '['
    bool ok = true;
    int64_t index = 0;
    const char *element = qiq_tuple_elements(descriptor);
    qiq_skip_space(decoder);
    if (*decoder->cursor == ']') {
        decoder->cursor++;
    } else {
        for (;;) {
            if (index == count) {
                index++;
                break;
            }
            size_t saved = qiq_path_push_index(decoder, index);
            uint64_t value;
            ok = qiq_decode_value(decoder, element, &value);
            decoder->path_length = saved;
            if (!ok) break;
            const char *kind = element[0] == 'V' ? element + 1 : element;
            if (*kind == 'S') qiq_move_struct(QIQ_STRUCT_DESCRIPTOR_CLASS(kind), &tuple[slot], (void *)(uintptr_t)value);
            else tuple[slot] = (int64_t)value;
            slot += (int64_t)qiq_descriptor_slots(element);
            index++;
            element = qiq_skip_descriptor(element);
            qiq_skip_space(decoder);
            if (*decoder->cursor == ',') {
                decoder->cursor++;
                continue;
            }
            if (*decoder->cursor == ']') {
                decoder->cursor++;
                break;
            }
            qiq_syntax_error(decoder, "',' or ']'");
            ok = false;
            break;
        }
    }
    if (ok && index != count) {
        char name[256];
        char message[400];
        qiq_descriptor_name(descriptor, name, sizeof name);
        snprintf(message, sizeof message, "expected an array of %lld values for a %s, found %s", (long long)count, name, index > count ? "more" : "fewer");
        qiq_path_error(decoder, message);
        ok = false;
    }
    if (!ok) {
        // Values not set yet are 0, which releasing skips.
        qiq_release(tuple);
        return false;
    }
    *out = (uint64_t)(uintptr_t)tuple;
    return true;
}

static bool qiq_decode_object(QiqDecoder *decoder, const char *descriptor, uint64_t *out) {
    bool is_map = *descriptor == 'm';
    const char *key_descriptor = descriptor + 1;
    const char *value_descriptor = is_map ? qiq_skip_descriptor(key_descriptor) : NULL;
    void *container;
    int64_t class_id = 0;
    const QiqJsonClass *class = NULL;
    // Keys usually come in the class's order: the field after the last one
    // is tried first.
    size_t next_field = 0;
    // For a class with defaults: a nonzero byte for each slot the JSON set.
    uint8_t seen_here[64];
    uint8_t *seen = NULL;
    if (is_map) {
        static const char key_tags[] = {['i'] = 0, ['d'] = 1, ['b'] = 2, ['s'] = 3, ['c'] = 4};
        container = qiq_map_new((uint32_t)key_tags[(unsigned char)*key_descriptor], qiq_contents_flags(value_descriptor));
    } else {
        class_id = strtol(descriptor + 1, NULL, 10);
        class = qiq_json_class(class_id);
        container = qiq_object_new(class->field_count, class_id);
        // The properties' defaults are stored once the object is read, for
        // the properties the JSON didn't give (see seen), so a default the
        // JSON replaces, such as an empty array, isn't made for nothing. A
        // struct property, which can't be null, must be given.
        seen = (size_t)class->field_count <= sizeof seen_here ? seen_here : calloc((size_t)class->field_count, 1);
        if (seen == NULL) qiq_fatal("out of memory");
        memset(seen, 0, (size_t)class->field_count);
    }
    decoder->cursor++;  // '{'
    qiq_skip_space(decoder);
    bool ok = true;
    if (*decoder->cursor == '}') {
        decoder->cursor++;
    } else {
        for (;;) {
            qiq_skip_space(decoder);
            if (*decoder->cursor != '"') {
                qiq_syntax_error(decoder, "a string key");
                ok = false;
                break;
            }
            // A map's key is converted from NUL-terminated text; an object's
            // is compared where it is.
            QiqBuffer key = {0};
            const char *key_text;
            size_t key_length;
            bool parsed = is_map ? qiq_parse_string(decoder, &key) : qiq_parse_string_view(decoder, &key, &key_text, &key_length);
            if (!parsed) {
                free(key.data);
                ok = false;
                break;
            }
            if (is_map) {
                key_text = key.data;
                key_length = key.length;
            }
            qiq_skip_space(decoder);
            if (*decoder->cursor != ':') {
                free(key.data);
                qiq_syntax_error(decoder, "':' after the key");
                ok = false;
                break;
            }
            decoder->cursor++;
            size_t saved = qiq_path_push_key(decoder, key_text, key_length);
            if (is_map) {
                uint64_t map_key;
                uint64_t value;
                ok = qiq_decode_key(decoder, *key_descriptor, key.data, &map_key);
                if (ok) {
                    ok = qiq_decode_value(decoder, value_descriptor, &value);
                    if (ok) {
                        // The map takes both references; a repeated key keeps the last value.
                        qiq_map_set(container, map_key, value);
                    } else if (qiq_is_reference_descriptor(*key_descriptor)) {
                        qiq_release((void *)(uintptr_t)map_key);
                    }
                }
            } else {
                // The first field with this name.
                const QiqJsonField *field = NULL;
                if (next_field < class->count) {
                    const QiqJsonField *guess = &class->fields[next_field];
                    if (guess->first_of_name && guess->name_length == key_length && memcmp(guess->name, key_text, key_length) == 0) field = guess;
                }
                for (size_t index = 0; field == NULL && index < class->count; index++) {
                    const QiqJsonField *candidate = &class->fields[index];
                    if (candidate->name_length == key_length && memcmp(candidate->name, key_text, key_length) == 0) field = candidate;
                }
                if (field == NULL) {
                    // Keys the class doesn't have are ignored.
                    ok = qiq_skip_value(decoder);
                } else {
                    next_field = (size_t)(field - class->fields) + 1;
                    uint64_t value;
                    ok = qiq_decode_value(decoder, field->descriptor, &value);
                    if (ok) {
                        int64_t *slots = container;
                        const char *kind = field->descriptor[0] == 'V' ? field->descriptor + 1 : field->descriptor;
                        if (*kind == 'S') {
                            qiq_move_struct(QIQ_STRUCT_DESCRIPTOR_CLASS(kind), &slots[field->slot], (void *)(uintptr_t)value);
                        } else {
                            void *old = qiq_is_reference_descriptor(*field->descriptor) ? (void *)(intptr_t)slots[field->slot] : NULL;
                            slots[field->slot] = (int64_t)value;
                            qiq_release(old);
                        }
                        if (seen != NULL) seen[field->slot] = 1;
                    }
                }
            }
            decoder->path_length = saved;
            free(key.data);
            if (!ok) break;
            qiq_skip_space(decoder);
            if (*decoder->cursor == ',') {
                decoder->cursor++;
                continue;
            }
            if (*decoder->cursor == '}') {
                decoder->cursor++;
                break;
            }
            qiq_syntax_error(decoder, "',' or '}'");
            ok = false;
            break;
        }
    }
    if (ok && seen != NULL && qiq_class_defaults[class_id] != NULL) qiq_class_defaults[class_id](container, seen);
    // A property that can't be null, missing, with no default to keep. (A
    // struct property's default, filled in above, marks its slot as seen.) With
    // requireAll, any that can't be null: an int doesn't become 0.
    for (size_t index = 0; ok && !is_map && index < class->count; index++) {
        const QiqJsonField *field = &class->fields[index];
        const char *kind = field->descriptor[0] == 'V' ? field->descriptor + 1 : field->descriptor;
        bool nullable = *field->descriptor != 'V' && *kind != 'S' && qiq_is_reference_descriptor(*field->descriptor);
        bool missing = *kind == 'S' ? !seen[field->slot]
            : decoder->require_all ? !seen[field->slot] && !nullable
            : *field->descriptor == 'V' && ((int64_t *)container)[field->slot] == 0;
        if (missing && field->first_of_name) {
            char expected[256];
            char message[400];
            qiq_descriptor_name(field->descriptor, expected, sizeof expected);
            if (decoder->require_all) snprintf(message, sizeof message, "missing \"%.*s\"", (int)field->name_length, field->name);
            else snprintf(message, sizeof message, "missing \"%.*s\", which has no default, and %s %s can't be null",
                     (int)field->name_length, field->name, strchr("aeiouAEIO", expected[0]) ? "an" : "a", expected);
            qiq_path_error(decoder, message);
            ok = false;
        }
    }
    if (seen != NULL && seen != seen_here) free(seen);
    if (!ok) {
        qiq_release(container);
        return false;
    }
    *out = (uint64_t)(uintptr_t)container;
    return true;
}

// An enum whose cases carry values, "!U" in qiq_class_json, then each case's
// "Name:<class id>;": an object whose "type" names its case (json_encode
// writes it first), decoded as that case's class, whose own JSON description
// ignores the "type" key.
static bool qiq_decode_case(QiqDecoder *decoder, int64_t enum_id, const char *cases, uint64_t *out) {
    char message[400];
    if (*decoder->cursor != '{') {
        snprintf(message, sizeof message, "expected an object with a \"type\" for enum %s", qiq_class_names[enum_id]);
        qiq_path_error(decoder, message);
        return false;
    }
    // Looks ahead for "type", then decodes the object from its start.
    const char *start = decoder->cursor;
    decoder->cursor++;
    QiqBuffer type = {0};
    const char *type_text = NULL;
    size_t type_length = 0;
    bool ok = true;
    qiq_skip_space(decoder);
    while (ok && *decoder->cursor != '}') {
        QiqBuffer key = {0};
        const char *key_text;
        size_t key_length;
        if (*decoder->cursor != '"') {
            qiq_syntax_error(decoder, "a string key");
            ok = false;
            break;
        }
        ok = qiq_parse_string_view(decoder, &key, &key_text, &key_length);
        if (ok) {
            qiq_skip_space(decoder);
            if (*decoder->cursor != ':') {
                qiq_syntax_error(decoder, "':' after the key");
                ok = false;
            } else {
                decoder->cursor++;
                qiq_skip_space(decoder);
                bool is_type = key_length == 4 && memcmp(key_text, "type", 4) == 0 && type_text == NULL;
                if (is_type && *decoder->cursor == '"') {
                    ok = qiq_parse_string_view(decoder, &type, &type_text, &type_length);
                } else {
                    ok = qiq_skip_value(decoder);
                }
            }
        }
        free(key.data);
        if (!ok) break;
        qiq_skip_space(decoder);
        if (*decoder->cursor == ',') {
            decoder->cursor++;
            qiq_skip_space(decoder);
        } else if (*decoder->cursor != '}') {
            qiq_syntax_error(decoder, "',' or '}'");
            ok = false;
        }
    }
    int64_t case_id = -1;
    if (ok && type_text != NULL) {
        for (const char *cursor = cases; *cursor != '\0'; cursor = strchr(cursor, ';') + 1) {
            const char *colon = strchr(cursor, ':');
            if ((size_t)(colon - cursor) == type_length && memcmp(cursor, type_text, type_length) == 0) {
                case_id = strtol(colon + 1, NULL, 10);
                break;
            }
        }
    }
    if (ok && case_id < 0) {
        if (type_text == NULL) {
            snprintf(message, sizeof message, "missing \"type\", the case of enum %s", qiq_class_names[enum_id]);
        } else {
            snprintf(message, sizeof message, "\"%.*s\" is not a case of enum %s", (int)(type_length > 100 ? 100 : type_length), type_text, qiq_class_names[enum_id]);
        }
        decoder->cursor = start;
        qiq_path_error(decoder, message);
        ok = false;
    }
    free(type.data);
    if (!ok) return false;
    decoder->cursor = start;
    char descriptor[32];
    snprintf(descriptor, sizeof descriptor, "o%lld;", (long long)case_id);
    return qiq_decode_object(decoder, descriptor, out);
}

static bool qiq_decode_value(QiqDecoder *decoder, const char *descriptor, uint64_t *out) {
    qiq_skip_space(decoder);
    char first = *decoder->cursor;
    *out = 0;
    // A type that can't be null.
    if (*descriptor == 'V') {
        descriptor++;
        if (first == 'n') {
            if (!qiq_match_literal(decoder, "null")) return false;
            qiq_type_error(decoder, descriptor, "null");
            return false;
        }
    }
    char kind = *descriptor;
    // A backed enum: its value, as the case with that value.
    if (kind == 'o' && first != 'n') {
        int64_t class_id = strtol(descriptor + 1, NULL, 10);
        const char *json = qiq_class_json[class_id];
        if (json[0] == '!' && json[1] == 'U') return qiq_decode_case(decoder, class_id, json + 2, out);
        if (json[0] == '!' && json[1] == 'E') {
            bool text = json[2] == 'S';
            int64_t slot = strtol(json + 3, NULL, 10);
            uint64_t value;
            if (!qiq_decode_value(decoder, text ? "s" : "i", &value)) return false;
            for (void *const *cases = qiq_enum_cases[class_id]; *cases != NULL; cases++) {
                int64_t own = ((const int64_t *)*cases)[slot];
                bool same = text ? strcmp((const char *)(uintptr_t)own, (const char *)(uintptr_t)value) == 0 : own == (int64_t)value;
                if (same) {
                    if (text) qiq_release((void *)(uintptr_t)value);
                    *out = (uint64_t)(uintptr_t)*cases;
                    return true;
                }
            }
            char message[256];
            if (text) {
                snprintf(message, sizeof message, "\"%.100s\" is not a valid value for enum %s", (const char *)(uintptr_t)value, qiq_class_names[class_id]);
                qiq_release((void *)(uintptr_t)value);
            } else {
                snprintf(message, sizeof message, "%lld is not a valid value for enum %s", (long long)value, qiq_class_names[class_id]);
            }
            qiq_path_error(decoder, message);
            return false;
        }
    }
    if (kind == 'N' && first != 'n') {
        // A nullable scalar that isn't null: the scalar, in a new box.
        uint64_t scalar;
        if (!qiq_decode_value(decoder, descriptor + 1, &scalar)) return false;
        int64_t *box = qiq_object_new(1, qiq_box_classes[strchr("idby", descriptor[1]) - "idby"]);
        box[0] = (int64_t)scalar;
        *out = (uint64_t)(uintptr_t)box;
        return true;
    }
    if (decoder->wire && first == QIQ_WIRE_DOUBLE) {
        if (kind != 'd') {
            qiq_type_error(decoder, descriptor, "a number");
            return false;
        }
        memcpy(out, decoder->cursor + 1, sizeof *out);
        decoder->cursor += 9;
        return true;
    }
    if (decoder->wire && first == QIQ_WIRE_ARRAY) return qiq_decode_wire_array(decoder, descriptor, out);
    if (first == '\0') {
        qiq_syntax_error(decoder, "a JSON value");
        return false;
    }
    if (first == 'n') {
        if (!qiq_match_literal(decoder, "null")) return false;
        if (qiq_is_reference_descriptor(kind)) return true;
        qiq_type_error(decoder, descriptor, "null");
        return false;
    }
    if (first == 't' || first == 'f') {
        if (!qiq_match_literal(decoder, first == 't' ? "true" : "false")) return false;
        if (kind == 'b') {
            *out = first == 't';
            return true;
        }
        qiq_type_error(decoder, descriptor, "a bool");
        return false;
    }
    if (first == '"') {
        if (kind != 's' && kind != 'c') {
            qiq_type_error(decoder, descriptor, "a string");
            return false;
        }
        QiqBuffer buffer = {0};
        const char *bytes;
        size_t length;
        if (!qiq_parse_string_view(decoder, &buffer, &bytes, &length)) {
            free(buffer.data);
            return false;
        }
        if (kind == 'c') {
            size_t width = 0;
            if (length > 0) {
                unsigned char lead = (unsigned char)*bytes;
                width = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2 : (lead & 0xf0) == 0xe0 ? 3 : 4;
            }
            if (width == 0 || width != length) {
                free(buffer.data);
                qiq_path_error(decoder, "expected char, found a string that isn't one character");
                return false;
            }
        }
        *out = (uint64_t)(uintptr_t)qiq_string_from(bytes, length);
        free(buffer.data);
        return true;
    }
    if (first == '-' || (first >= '0' && first <= '9')) {
        bool integer;
        size_t length = qiq_scan_number(decoder, &integer);
        if (length == 0) return false;
        const char *number = decoder->cursor;
        decoder->cursor += length;
        char token[64];
        bool fits = length < sizeof token;
        if (kind == 'd') {
            double value;
            if (!qiq_fast_double(number, length, &value)) {
                if (fits) {
                    memcpy(token, number, length);
                    token[length] = '\0';
                }
                value = fits ? strtod(token, NULL) : 0.0;
                if (!fits || !isfinite(value)) {
                    qiq_path_error(decoder, "number is outside the double range");
                    return false;
                }
            }
            memcpy(out, &value, sizeof value);
            return true;
        }
        if (kind == 'i' || kind == 'y') {
            if (!integer) {
                qiq_type_error(decoder, descriptor, "a number with a fraction or exponent");
                return false;
            }
            long long value = 0;
            bool overflow = false;
            if (length <= 18) {
                // At most 18 digits: it fits.
                const char *c = number + (*number == '-');
                for (; c < number + length; c++) value = value * 10 + (*c - '0');
                if (*number == '-') value = -value;
            } else {
                if (fits) {
                    memcpy(token, number, length);
                    token[length] = '\0';
                }
                errno = 0;
                value = fits ? strtoll(token, NULL, 10) : 0;
                overflow = !fits || errno == ERANGE;
            }
            if (overflow || (kind == 'y' && (value < 0 || value > 255))) {
                qiq_path_error(decoder, kind == 'y' ? "number is outside the byte range (0 to 255)" : "number is outside the int range");
                return false;
            }
            *out = (uint64_t)(int64_t)value;
            return true;
        }
        qiq_type_error(decoder, descriptor, "a number");
        return false;
    }
    if (first != '[' && first != '{') {
        qiq_syntax_error(decoder, "a JSON value");
        return false;
    }
    bool matches = first == '[' ? (kind == 'a' || kind == 't') : (kind == 'm' || kind == 'o' || kind == 'S' || kind == 'B');
    if (!matches) {
        qiq_type_error(decoder, descriptor, qiq_json_kind(first));
        return false;
    }
    if (++decoder->depth > QIQ_JSON_MAX_DEPTH) {
        qiq_path_error(decoder, "maximum nesting depth of 512 exceeded");
        return false;
    }
    bool ok = kind == 't'    ? qiq_decode_tuple(decoder, descriptor, out)
              : first == '[' ? qiq_decode_array(decoder, descriptor, out)
                             : qiq_decode_object(decoder, descriptor, out);
    decoder->depth--;
    return ok;
}

// Returns the decoded value as a payload; references hold one reference.
// `require_all` is json_decode's requireAll: a property the JSON doesn't give
// is an error, unless it has a default or can be null.
QIQ_GUARDED(uint64_t, qiq_json_decode, 0, (const char *text, const char *descriptor, bool require_all), (text, descriptor, require_all)) {
    if (text == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "json_decode: the text is null");
    QiqPathPart path[QIQ_JSON_PATH_PARTS];
    QiqDecoder decoder;
    qiq_decoder_start(&decoder, text, path);
    decoder.require_all = require_all;
    uint64_t value = 0;
    bool ok = qiq_decode_value(&decoder, descriptor, &value);
    if (ok) {
        qiq_skip_space(&decoder);
        if (*decoder.cursor != '\0') {
            qiq_syntax_error(&decoder, "the end of the JSON");
            if (qiq_is_reference_descriptor(*descriptor)) qiq_release((void *)(uintptr_t)value);
            ok = false;
        }
    }
    if (!ok && !decoder.syntax) {
        // A type error: if the text isn't valid JSON at all, say that instead.
        QiqDecoder check;
        qiq_decoder_start(&check, text, path);
        if (qiq_skip_value(&check)) {
            qiq_skip_space(&check);
            if (*check.cursor != '\0') qiq_syntax_error(&check, "the end of the JSON");
        }
        if (check.failed && check.syntax) memcpy(decoder.error, check.error, sizeof decoder.error);
    }
    if (!ok) qiq_throw(QIQ_JSON_EXCEPTION, decoder.error);
    return value;
}

// ---------------------------------------------------------------------------
// form_decode: an object from a form's text fields, for std/net/http/server.

// Says what's wrong with field `name`, in form_decode's `errors`.
static void qiq_form_error(void *errors, const QiqJsonField *field, const char *message) {
    char *name = qiq_string_from(field->name, field->name_length);
    qiq_map_set(errors, (uint64_t)(uintptr_t)name, (uint64_t)(uintptr_t)qiq_string_from(message, strlen(message)));
}

static bool qiq_form_is(const char *text, size_t length, const char *word) {
    return strlen(word) == length && strncasecmp(text, word, length) == 0;
}

// `text` (a qiq string) as a value of type `kind` (i, d, b, s, or o for an
// enum), into `out`, owned. Returns what's wrong with it, or NULL. Around
// all but a string, spaces are ignored.
static const char *qiq_form_value(const char *kind, const char *text, uint64_t *out) {
    if (*kind == 's') {
        qiq_retain((void *)(uintptr_t)text);
        *out = (uint64_t)(uintptr_t)text;
        return NULL;
    }
    const char *start = text + strspn(text, " \t\r\n");
    size_t length = strlen(start);
    while (length > 0 && strchr(" \t\r\n", start[length - 1])) length--;
    const char *json = *kind == 'o' ? qiq_class_json[strtol(kind + 1, NULL, 10)] : "";
    bool integer = *kind == 'i' || (json[0] == '!' && json[1] == 'E' && json[2] == 'I');
    long long number = 0;
    const char *wrong = NULL;
    if (integer) {
        size_t sign = length > 0 && (*start == '-' || *start == '+');
        errno = 0;
        number = strtoll(start, NULL, 10);
        if (length == sign || strspn(start + sign, "0123456789") < length - sign) wrong = "must be a whole number";
        else if (errno == ERANGE) wrong = number < 0 ? "is too small" : "is too large";
    }
    if (*kind == 'i') {
        *out = (uint64_t)number;
        return wrong;
    }
    if (*kind == 'd') {
        // strtod alone would take "inf", "nan", and "0x1F".
        char *end;
        double value = strtod(start, &end);
        if (length == 0 || strspn(start, "0123456789+-.eE") < length || end != start + length) return "must be a number";
        if (!isfinite(value)) return value < 0 ? "is too small" : "is too large";
        memcpy(out, &value, sizeof *out);
        return NULL;
    }
    if (*kind == 'b') {
        // "on" is what a checkbox without a value of its own sends.
        static const char *const yes[] = {"on", "true", "1", "yes"};
        static const char *const no[] = {"", "off", "false", "0", "no"};
        for (size_t index = 0; index < 4; index++) {
            if (qiq_form_is(start, length, yes[index])) return *out = 1, NULL;
        }
        for (size_t index = 0; index < 5; index++) {
            if (qiq_form_is(start, length, no[index])) return *out = 0, NULL;
        }
        return "must be true or false";
    }
    // An enum: the case with this value, or name if its cases have none.
    int64_t slot = strtol(json + 3, NULL, 10);
    for (void *const *cases = qiq_enum_cases[strtol(kind + 1, NULL, 10)]; wrong == NULL && *cases != NULL; cases++) {
        int64_t own = ((const int64_t *)*cases)[slot];
        if (integer ? own == number : strcmp((const char *)(uintptr_t)own, text) == 0) {
            // Cases live as long as the program does.
            *out = (uint64_t)(uintptr_t)*cases;
            return NULL;
        }
    }
    return "isn't one of the choices";
}

// The values of a field, `texts` (an array of qiq strings, or NULL for a
// field that wasn't sent), as an array of `element`, a descriptor, into
// `out`. Returns what's wrong with the first that doesn't fit, or NULL.
static const char *qiq_form_list(const char *element, void *texts, uint64_t *out) {
    const char *kind = *element == 'V' ? element + 1 : element;
    int64_t count = texts == NULL ? 0 : QIQ_ARRAY_LENGTH(texts);
    int64_t size = qiq_element_size(kind);
    void *array = qiq_array_create(count, size, qiq_element_flags(element));
    for (int64_t index = 0; index < count; index++) {
        uint64_t value = 0;
        const char *wrong = qiq_form_value(kind, ((const char *const *)QIQ_ARRAY_DATA(texts))[index], &value);
        if (wrong != NULL) {
            qiq_release(array);
            return wrong;
        }
        if (size == 1) ((uint8_t *)QIQ_ARRAY_DATA(array))[index] = (uint8_t)value;
        else ((uint64_t *)QIQ_ARRAY_DATA(array))[index] = value;
    }
    *out = (uint64_t)(uintptr_t)array;
    return NULL;
}

// qiq_form_decode(fields, errors, descriptor, lists): an object of the class
// in `descriptor`, whose public properties (ints, doubles, bools, strings,
// enums, and arrays of them: see form_class in src/compiler.rs) are set from
// the map `fields` by name. Its values are strings, or with `lists`, arrays
// of them. Or NULL, if any didn't fit, having said why in the map `errors`.
QIQ_GUARDED(uint64_t, qiq_form_decode, 0, (void *fields, void *errors, const char *descriptor, bool lists), (fields, errors, descriptor, lists)) {
    if (fields == NULL || errors == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "form_decode: a map is null");
    while (*descriptor != '\0' && !(*descriptor >= '0' && *descriptor <= '9')) descriptor++;
    int64_t class_id = strtol(descriptor, NULL, 10);
    const QiqJsonClass *class = qiq_json_class(class_id);
    int64_t *slots = qiq_object_new(class->field_count, class_id);
    uint8_t *seen = calloc((size_t)class->field_count, 1);
    if (seen == NULL) qiq_fatal("out of memory");
    bool ok = true;
    for (size_t index = 0; index < class->count; index++) {
        const QiqJsonField *field = &class->fields[index];
        if (!field->first_of_name) continue;
        const char *kind = field->descriptor;
        // Strings and enums are marked when they can't be null, and ints,
        // doubles, and bools when they can.
        bool boxed = *kind == 'N';
        bool nullable = boxed || *kind == 's' || *kind == 'o';
        if (boxed || *kind == 'V') kind++;
        char *name = qiq_string_from(field->name, field->name_length);
        uint64_t found = 0;
        bool given = qiq_map_find(fields, (uint64_t)(uintptr_t)name, &found);
        qiq_release(name);
        void *texts = lists && given ? (void *)(uintptr_t)found : NULL;
        if (*kind == 'a') {
            // Without any, it's empty even if it has a default: that's what
            // checkboxes that aren't checked, or a select with nothing
            // chosen, send.
            uint64_t list = 0;
            const char *wrong = qiq_form_list(kind + 1, texts, &list);
            seen[field->slot] = 1;
            if (wrong != NULL) {
                qiq_form_error(errors, field, wrong);
                ok = false;
            }
            slots[field->slot] = (int64_t)list;
            continue;
        }
        if (lists) {
            given = texts != NULL && QIQ_ARRAY_LENGTH(texts) > 0;
            if (given) found = ((const uint64_t *)QIQ_ARRAY_DATA(texts))[0];
        }
        if (!given) {
            // A checkbox that isn't checked isn't sent. Otherwise, it's the
            // property's default or null (see below).
            if (*kind == 'b' && !nullable) seen[field->slot] = 1;
            continue;
        }
        const char *text = (const char *)(uintptr_t)found;
        seen[field->slot] = 1;
        bool blank = text[strspn(text, " \t\r\n")] == '\0';
        // A field left empty. One of only spaces is text, for a string.
        if (nullable && (*kind == 's' ? *text == '\0' : blank)) continue;
        uint64_t value = 0;
        const char *wrong = qiq_form_value(kind, text, &value);
        if (wrong != NULL) {
            qiq_form_error(errors, field, blank ? "is required" : wrong);
            ok = false;
            continue;
        }
        if (boxed) {
            int64_t *box = qiq_object_new(1, qiq_box_classes[strchr("idby", *kind) - "idby"]);
            box[0] = (int64_t)value;
            value = (uint64_t)(uintptr_t)box;
        }
        slots[field->slot] = (int64_t)value;
    }
    // The defaults of the properties that weren't given, which marks them.
    if (qiq_class_defaults[class_id] != NULL) qiq_class_defaults[class_id](slots, seen);
    for (size_t index = 0; index < class->count; index++) {
        const QiqJsonField *field = &class->fields[index];
        bool nullable = strchr("Nso", *field->descriptor) != NULL;
        if (field->first_of_name && !seen[field->slot] && !nullable) {
            qiq_form_error(errors, field, "is required");
            ok = false;
        }
    }
    free(seen);
    if (ok) return (uint64_t)(uintptr_t)slots;
    qiq_release(slots);
    return 0;
}

// The value that a worker process sent with qiq_wire_send, once
// __process_result has waited for it.
QIQ_GUARDED(uint64_t, qiq_wire_receive, 0, (int64_t handle, const char *descriptor), (handle, descriptor)) {
    char *received = qiq_worker_take(handle);
    QiqPathPart path[QIQ_JSON_PATH_PARTS];
    QiqDecoder decoder;
    qiq_decoder_start(&decoder, received + 1, path);
    decoder.wire = true;
    uint64_t value = 0;
    bool ok = qiq_decode_value(&decoder, descriptor, &value);
    free(received);
    if (!ok) qiq_throw(QIQ_JSON_EXCEPTION, decoder.error);
    return value;
}

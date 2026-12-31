// Shared declarations for the qiq C runtime.
#ifndef QIQ_RUNTIME_H
#define QIQ_RUNTIME_H

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Whether the runtime is compiled with AddressSanitizer (tests/sanitize.py):
// memory.c then allocates every block with malloc and frees it at once, and
// fiber.c tells the sanitizer when it switches stacks.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define QIQ_ADDRESS_SANITIZER 1
#endif
#endif

// For a function that reads whole aligned words past the end of a string
// on purpose (they never cross into another page, so that's safe), as
// libc's strlen does: the sanitizer doesn't check its reads.
#ifdef QIQ_ADDRESS_SANITIZER
#define QIQ_READS_PAST_END __attribute__((no_sanitize("address")))
#else
#define QIQ_READS_PAST_END
#endif

// Which exception class a runtime failure raises. The compiler maps each kind
// to a class in stdlib/exceptions.qiq; keep the two lists in the same order.
typedef enum {
    QIQ_RUNTIME_EXCEPTION = 0,
    QIQ_ARITHMETIC_EXCEPTION = 1,
    QIQ_DIVISION_BY_ZERO_EXCEPTION = 2,
    QIQ_KEY_NOT_FOUND_EXCEPTION = 3,
    QIQ_INVALID_UTF8_EXCEPTION = 4,
    QIQ_INVALID_ARGUMENT_EXCEPTION = 5,
    QIQ_IO_EXCEPTION = 6,
    QIQ_FILE_NOT_FOUND_EXCEPTION = 7,
    QIQ_PERMISSION_DENIED_EXCEPTION = 8,
    QIQ_OUT_OF_RANGE_EXCEPTION = 9,
    QIQ_JSON_EXCEPTION = 10,
    QIQ_NETWORK_EXCEPTION = 11,
    QIQ_DATABASE_EXCEPTION = 12,
    QIQ_CONSTRAINT_VIOLATION_EXCEPTION = 13,
    QIQ_UNIQUE_VIOLATION_EXCEPTION = 14,
    QIQ_PROCESS_EXCEPTION = 15,
    QIQ_REGEX_EXCEPTION = 16,
    QIQ_CSV_EXCEPTION = 17,
    // std/async's: a task's wait when the task was cancelled.
    QIQ_CANCELLED_EXCEPTION = 18,
    // std/crypto's: decrypt was given the wrong key or changed data.
    QIQ_CRYPTO_EXCEPTION = 19,
    // A mistake in the program (see exceptions.qiq), such as a late property
    // read before it was set.
    QIQ_LOGIC_EXCEPTION = 20,
} QiqExceptionKind;

// Raises a qiq exception of `kind` and abandons the current runtime call: the
// guarded entry point (see QIQ_GUARDED) returns a placeholder, and compiled
// code sees the pending exception right after the call.
_Noreturn void qiq_throw(QiqExceptionKind kind, const char *message);

// The length (1 to 4) of the UTF-8 character `bytes` starts with, if it's
// valid by RFC 3629, or 0: no overlong forms (such as C0 AF for "/"), no
// UTF-16 surrogates (U+D800 to U+DFFF), nothing above U+10FFFF, and the
// whole character within `available` bytes. Every check of UTF-8 in the
// runtime uses it, so all of them accept the same text. A 0 byte counts as
// a character here; callers that make qiq strings reject it themselves. For
// NUL-terminated text, pass SIZE_MAX: the terminator ends a character early,
// so nothing past it is read.
static inline size_t qiq_utf8_sequence(const unsigned char *bytes, size_t available) {
    unsigned char first = bytes[0];
    if (first < 0x80) return 1;
    size_t width;
    unsigned char low = 0x80, high = 0xbf;   // the second byte's range
    if (first >= 0xc2 && first <= 0xdf) {
        width = 2;
    } else if (first >= 0xe0 && first <= 0xef) {
        width = 3;
        if (first == 0xe0) low = 0xa0;
        else if (first == 0xed) high = 0x9f;
    } else if (first >= 0xf0 && first <= 0xf4) {
        width = 4;
        if (first == 0xf0) low = 0x90;
        else if (first == 0xf4) high = 0x8f;
    } else {
        return 0;
    }
    if (available < width || bytes[1] < low || bytes[1] > high) return 0;
    for (size_t offset = 2; offset < width; offset++) {
        if ((bytes[offset] & 0xc0) != 0x80) return 0;
    }
    return width;
}

// Time zones (tz.c): loaded by name ("Europe/London", "UTC", "+05:30")
// from the system's zoneinfo files or the embedded copy, and kept.
typedef struct QiqZone QiqZone;
// The zone, or NULL for a name that isn't one.
const QiqZone *qiq_zone_find(const char *name);
// The zone's UTC offset in seconds at `when` (seconds since 1970 UTC), with
// whether it's daylight saving time and its abbreviation then ("BST").
int32_t qiq_zone_offset(const QiqZone *zone, int64_t when, bool *dst, const char **abbreviation);
const char *qiq_zone_name_of(const QiqZone *zone);
// The UTC time of a wall clock time in the zone, written as if it were UTC;
// a time that happens twice is the one with offset `prefer`, or else the
// second (QIQ_ZONE_LATER).
#define QIQ_ZONE_LATER INT32_MIN
int64_t qiq_zone_local_to_utc(const QiqZone *zone, int64_t local, int32_t prefer);
// The zone DateTime uses when given none.
const char *qiq_default_zone_name(void);
// date_default_timezone_set's zone, or NULL (time.c).
const char *qiq_time_default_zone(void);

// Records a database error's SQLSTATE and number for the DatabaseException
// about to be raised, whose constructor takes them (core.c).
void qiq_set_database_error(const char *state, int64_t code);

// Like qiq_throw, with a printf-style message.
_Noreturn void qiq_throwf(QiqExceptionKind kind, const char *format, ...);
// Raises the exception matching `error` (an errno value) for `action`, such as
// "open", on the file at `path` (file.c).
_Noreturn void qiq_throw_file_error(int error, const char *action, const char *path);

// Prints an error and exits; for failures no exception can report, such as
// running out of memory.
_Noreturn void qiq_fatal(const char *message);

// Writes `value` in decimal and a NUL to `buffer`, which must hold at least
// QIQ_INT_TEXT_SIZE bytes, and returns the number of digits and sign written.
// Several times faster than musl's snprintf("%lld").
#define QIQ_INT_TEXT_SIZE 21
int qiq_format_int(char *buffer, int64_t value);

// `length` random bytes from the kernel (getrandom, or /dev/urandom);
// throws RuntimeException naming `caller` if there's no source (crypto.c).
void qiq_random_bytes(unsigned char *out, size_t length, const char *caller);

// Whether `length` bytes are UTF-8 text a qiq string can hold: valid, and
// without NUL bytes (crypto.c).
bool qiq_is_utf8_text(const unsigned char *bytes, size_t length);

// ---------------------------------------------------------------------------
// Memory (memory.c). Every value a qiq program can hold a reference to (a
// string, char, array, map, or object) has a header just before the address
// the program uses, so a string is still a plain char pointer. Its last 8
// bytes are the same for every value (QiqCount): the reference count, then
// the kind word, which holds what the value is (an object's class id, or
// QIQ_KIND_STRING, ...), its block's size class, and the cycle collector's
// bits. An object's header is only those 8 bytes; strings, arrays and maps
// have a 16-byte QiqHeader, whose first 8 bytes are a string's hash and the
// flags. Values are reference counted: a new value starts at 1, and the
// last qiq_release frees it, releasing the values it holds. String literals
// and enum cases have static headers and are never freed.

typedef struct {
    int32_t references;   // > 0 while in use; QIQ_STATIC_REFERENCES for literals
    uint32_t kind;        // the kind word (below)
} QiqCount;

typedef struct {
    uint32_t hash;        // a string's hash for maps, once QIQ_HASHED is set
    uint32_t flags;       // QIQ_*_ARE_REFERENCES, QIQ_HASHED
    int32_t references;   // as in QiqCount
    uint32_t kind;
} QiqHeader;
// The compiler lays out string literals' headers as { i64 0, i32 -1, i32 kind },
// and enum cases' as { i32 -1, i32 kind }.
_Static_assert(sizeof(QiqHeader) == 16, "QiqHeader must stay 16 bytes");
_Static_assert(sizeof(QiqCount) == 8, "QiqCount must stay 8 bytes");

// The full header of a string, array or map (not of an object).
#define QIQ_HEADER(value) ((QiqHeader *)((char *)(value) - sizeof(QiqHeader)))
// The count and kind word of any value.
#define QIQ_COUNT(value) ((QiqCount *)((char *)(value) - sizeof(QiqCount)))

// The kind word. Bits 28 to 31 are QIQ_KIND_MAGIC in every value, which a
// freed value's kind (QIQ_KIND_FREED in memory.c) and stray memory fail.
// Bits 0 to 17 say what the value is: an object's class id, or one of the
// three highest numbers, which no class has, for a string, array or map. The
// compiler reads an object's class id there (class_id_load in compiler.rs).
// Bits 18 to 23 are the block's size class; 24 to 27 the cycle collector's.
#define QIQ_KIND_MAGIC 0x70000000u
#define QIQ_IS_VALUE_KIND(kind) (((kind) >> 28) == (QIQ_KIND_MAGIC >> 28))
#define QIQ_CLASS_ID_BITS 18
#define QIQ_CLASS_ID_MASK ((1u << QIQ_CLASS_ID_BITS) - 1u)
#define QIQ_KIND_STRING (QIQ_KIND_MAGIC | QIQ_CLASS_ID_MASK)
#define QIQ_KIND_ARRAY (QIQ_KIND_MAGIC | (QIQ_CLASS_ID_MASK - 1u))
#define QIQ_KIND_MAP (QIQ_KIND_MAGIC | (QIQ_CLASS_ID_MASK - 2u))
// Class ids are below this.
#define QIQ_FIRST_KIND_CODE (QIQ_CLASS_ID_MASK - 2u)
// What a kind word says the value is, without the size class and cycle
// bits: QIQ_KIND_STRING, ... or an object's.
#define QIQ_KIND_OF(kind) ((kind) & (0xf0000000u | QIQ_CLASS_ID_MASK))
#define QIQ_IS_OBJECT_KIND(kind) (((kind) & QIQ_CLASS_ID_MASK) < QIQ_FIRST_KIND_CODE)
#define QIQ_CLASS_ID(object) ((int64_t)(QIQ_COUNT(object)->kind & QIQ_CLASS_ID_MASK))
// The block's size class for memory.c's lists of freed blocks (0 for one
// from malloc).
#define QIQ_CLASS_SHIFT 18
#define QIQ_CLASS_MASK (0x3fu << QIQ_CLASS_SHIFT)
// The cycle collector's state.
#define QIQ_COLOR_MASK (3u << 24)
#define QIQ_BLACK 0u                 // in use (or not yet examined)
#define QIQ_GRAY (1u << 24)          // being examined
#define QIQ_WHITE (2u << 24)         // garbage, unless found to be reachable
#define QIQ_PURPLE (3u << 24)        // a possible root of a garbage cycle
#define QIQ_BUFFERED (1u << 26)      // in the list of possible roots
// The value can be part of a reference cycle: an object with a field that
// can be part of a cycle (the compiler decides, from the whole program), or
// an array (elements) or map (values) whose type can.
// Only these are tracked by the cycle collector.
#define QIQ_MAY_CYCLE (1u << 27)

// A nullable scalar's box: an object whose one field is the scalar.
#define QIQ_BOX_VALUE(box) (((const uint64_t *)(uintptr_t)(box))[0])
#define QIQ_STATIC_REFERENCES (-1)
// A count that reached this stays there: the value is never freed rather
// than freed while still referenced (it takes 2^31 references, 16 GB of
// them, to get there).
#define QIQ_SATURATED_REFERENCES INT32_MAX

// Flags, in a QiqHeader's `flags`.
// Array flag: the elements are references (strings, arrays, objects, ...).
#define QIQ_ELEMENTS_ARE_REFERENCES 1u
// Array flag: the elements are structs holding references. The header's
// `hash` (a string's only) holds the struct's class id, whose
// qiq_class_reference_fields mask says which of each element's 8-byte slots
// are references, as for an object of the class.
#define QIQ_ELEMENTS_ARE_STRUCTS 8u
// The struct class id an array with QIQ_ELEMENTS_ARE_STRUCTS takes from the
// compiler, in `references` above the flags.
#define QIQ_STRUCT_ID_SHIFT 8
extern const char *const qiq_class_reference_fields[];
#define QIQ_ARRAY_STRUCT_MASK(array) (qiq_class_reference_fields[QIQ_HEADER(array)->hash])
// A struct in a type descriptor (print.c, map.c) is 'S', its class id, and
// ';'; its payload is the address of its slots, as many as its mask has
// characters (one at least: an empty struct takes one).
#define QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor) ((int64_t)strtoll((descriptor) + 1, NULL, 10))
#define QIQ_STRUCT_DESCRIPTOR_END(descriptor) (strchr((descriptor), ';') + 1)
#define QIQ_STRUCT_SLOTS(class_id) (strlen(qiq_class_reference_fields[class_id]) > 0 ? strlen(qiq_class_reference_fields[class_id]) : 1)
// Retains or releases the references in `count` struct elements at `data`,
// by `mask` (one character per slot of an element, as above).
void qiq_struct_elements_retain(const char *mask, void *data, int64_t count);
void qiq_struct_elements_release(const char *mask, void *data, int64_t count);
// Map flags.
#define QIQ_KEYS_ARE_REFERENCES 1u
#define QIQ_VALUES_ARE_REFERENCES 2u
// String flag: `hash` holds the string's hash (map.c). Strings are immutable,
// so it stays right; literals, which are read-only, never get one.
#define QIQ_HASHED (1u << 11)
// How qiq_array_create and qiq_map_new are told their contents may be part
// of a cycle (the compiler passes 1 for references, plus this);
// qiq_allocate's `flags` take it too, and put QIQ_MAY_CYCLE in the kind.
#define QIQ_CONTENTS_MAY_CYCLE 4u
// Whether a value's contents may be part of a cycle.
#define QIQ_MAYBE_CYCLIC(value) ((QIQ_COUNT(value)->kind & QIQ_MAY_CYCLE) != 0)

// A zero-filled value of `size` bytes with one reference.
void *qiq_allocate(size_t size, uint32_t kind, uint32_t flags);
// Storage that isn't a value (an array's grown elements), from the same
// lists of small blocks: freed with qiq_storage_free; qiq_storage_grow
// moves `used` bytes of it to a block of `bytes`.
void *qiq_storage_new(size_t bytes);
void qiq_storage_free(void *storage);
void *qiq_storage_grow(void *storage, size_t used, size_t bytes);
// A string of `length` bytes plus a NUL; the caller fills in the bytes.
char *qiq_string_new(size_t length);
// A copy of `length` bytes as a string.
char *qiq_string_from(const char *bytes, size_t length);
// Turns a block from malloc(sizeof(QiqHeader) + length + 1), whose text
// starts after the header, into a string without copying it.
char *qiq_string_adopt(void *block, size_t length);

void qiq_retain(void *value);
void qiq_release(void *value);
// QIQ_DEBUG_MEMORY (memory.c): whether it's set, and a function to empty a
// cache of values before its report counts what's still referenced.
bool qiq_memory_debugging(void);
void qiq_before_memory_report(void (*cleanup)(void));
// Called as a string is freed: strings.c forgets any position it remembers
// in it.
void qiq_string_freed(const void *text);

// Whether two payloads of the type `descriptor` describes are equal, as ==
// compares them (map.c).
bool qiq_payload_equal(const char *descriptor, uint64_t left, uint64_t right);
extern void *qiq_pending_exception;

// Frees a map's entries, releasing keys and values it holds (map.c).
void qiq_map_drop(void *map);
// For the cycle collector: calls `visit` with each non-null value of a map
// whose values may be in a cycle, and frees a garbage map's entries,
// releasing only the keys and values that can't be in a cycle.
void qiq_map_visit_values(void *map, void (*visit)(void *value));
void qiq_map_free_collected(void *map);
// The number of entries, and copies of the keys and values into arrays of
// that length (in table order), for code that walks a whole map.
size_t qiq_map_size(void *map);
void qiq_map_collect(void *map, uint64_t *keys, uint64_t *values);
// The key type tag of a map (0 int, 1 double, 2 bool, 3 string, 4 char).
uint32_t qiq_map_key_type(void *map);

// Finds and frees garbage reference cycles; returns how many values it
// freed. Runs automatically as possible roots accumulate (memory.c).
int64_t qiq_collect_cycles(void);

// Arrays are a pointer to {int64 length; void *data; int64 capacity},
// followed by room for the elements the array was created with; `data`
// points there, or to a separate buffer once the array has grown (array.c).
// A null pointer is an array without a value.
#define QIQ_ARRAY_INLINE 24
#define QIQ_ARRAY_LENGTH(array) (*(int64_t *)(array))
#define QIQ_ARRAY_DATA(array) (*(void **)((char *)(array) + 8))
#define QIQ_ARRAY_CAPACITY(array) (*(int64_t *)((char *)(array) + 16))
#define QIQ_ARRAY_INLINE_DATA(array) ((void *)((char *)(array) + QIQ_ARRAY_INLINE))

// Frees a grown array's separate buffer.
void qiq_array_free_storage(void *array);

// Allocates a zero-filled array of `count` elements of `element_size` bytes,
// whose elements are references when `references` is true. For runtime
// functions that build arrays; `count` must not be negative.
void *qiq_array_create(int64_t count, int64_t element_size, int references);
// A position in a slice (`text[start:end]`, `array[start:end]`): a negative
// one counts from the end, and one outside is clamped to 0..count.
int64_t qiq_slice_position(int64_t position, int64_t count);

jmp_buf *qiq_guard_enter(jmp_buf *environment);
void qiq_guard_leave(jmp_buf *previous);
// For C code that catches a runtime exception with its own guard to clean
// up: passes it on to the guard `previous` (from qiq_guard_enter).
_Noreturn void qiq_rethrow(jmp_buf *previous);
// For C code that caught an exception it handles itself: drops it.
void qiq_discard_exception(void);

// A parallel worker's result, for json.c (process.c): sending it, which ends
// the worker's process, and, in the parent, taking what it sent.
_Noreturn void qiq_worker_finish(const char *payload, size_t length);
char *qiq_worker_take(int64_t handle);

// Connections for runtime files other than net.c (see net.c); they throw
// NetworkException. A timeout of -1 waits as long as it takes.
int64_t qiq_net_connect(const char *host, int64_t port, int64_t timeout_seconds);
int64_t qiq_net_connect_unix(const char *path, int64_t timeout_seconds);
// TLS checked against the certificates in `ca_file`, or the system's (NULL).
void qiq_net_start_tls(int64_t handle, const char *host, const char *ca_file);
void qiq_net_set_timeout_ms(int64_t handle, int timeout_ms);
void qiq_net_send(int64_t handle, const void *data, size_t length);
void qiq_net_receive(int64_t handle, void *out, size_t length);
void qiq_net_close(int64_t handle);
void qiq_net_abandon(int64_t handle);

// Defines a public runtime function `name` that can raise exceptions. Write
// the body after the macro; it becomes `name##_impl`. If the body raises, the
// function returns `fallback`.
//
//   QIQ_GUARDED(int32_t, qiq_int_divide, 0, (int32_t a, int32_t b), (a, b)) {
//       if (b == 0) qiq_throw(QIQ_DIVISION_BY_ZERO_EXCEPTION, "division by zero");
//       return a / b;
//   }
#define QIQ_GUARDED(return_type, name, fallback, parameters, arguments) \
    static return_type name##_impl parameters;                              \
    return_type name parameters {                                           \
        jmp_buf environment;                                                \
        jmp_buf *previous = qiq_guard_enter(&environment);                  \
        if (setjmp(environment)) {                                          \
            qiq_guard_leave(previous);                                      \
            return fallback;                                                \
        }                                                                   \
        return_type result = name##_impl arguments;                         \
        qiq_guard_leave(previous);                                          \
        return result;                                                      \
    }                                                                       \
    static return_type name##_impl parameters

// QIQ_GUARDED for functions returning void.
#define QIQ_GUARDED_VOID(name, parameters, arguments)                       \
    static void name##_impl parameters;                                     \
    void name parameters {                                                  \
        jmp_buf environment;                                                \
        jmp_buf *previous = qiq_guard_enter(&environment);                  \
        if (setjmp(environment)) {                                          \
            qiq_guard_leave(previous);                                      \
            return;                                                         \
        }                                                                   \
        name##_impl arguments;                                              \
        qiq_guard_leave(previous);                                          \
    }                                                                       \
    static void name##_impl parameters

#endif

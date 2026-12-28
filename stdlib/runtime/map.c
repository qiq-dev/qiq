// Maps: hash tables that keep insertion order, laid out like Python's dict.
//
// `entries` holds the entries in the order their keys were first added;
// `index` is an open-addressing hash table of positions in `entries`. A
// removed entry stays in place, marked dead, until the entries are rebuilt
// (when they fill up), so removing keys while iterating is safe and order is
// kept. Keys and values are 64-bit payloads; when they are references (see
// the header's flags) the map holds one reference to each.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qiq_runtime.h"

// Per class, for a case of an enum whose cases carry values: its name, '|',
// and its values' types (as a tuple's); null for other classes. The
// compiler emits it.
extern const char *const qiq_class_values[];

// A string or char key of up to QIQ_SHORT_KEY bytes is copied into its
// entry too, in what would be padding, so a search for it compares the
// probe's bytes (which the caller has just made, so are in the cache) with
// the copy instead of reading the stored string, which in a large map
// usually isn't.
#define QIQ_SHORT_KEY 7

typedef struct {
    uint64_t key;
    uint64_t value;
    uint64_t hash;
    uint8_t live : 1;
    uint8_t short_key : 1;     // short_text holds the key's bytes
    uint8_t short_length : 3;  // how many
    char short_text[QIQ_SHORT_KEY];
} QiqEntry;
_Static_assert(sizeof(QiqEntry) == 32, "QiqEntry must stay 32 bytes");

typedef struct {
    uint32_t key_type;     // 0 int, 1 double, 2 bool, 3 string, 4 char, 5 struct
    uint32_t key_class;    // for struct keys, the struct's class id
    size_t length;         // live entries
    size_t used;           // entries in `entries`, live or dead
    size_t capacity;       // room in `entries`
    QiqEntry *entries;
    uint64_t *index;       // tagged positions in `entries` (see QIQ_SLOT), QIQ_EMPTY_SLOT for an empty slot
    size_t index_capacity; // a power of two, at least twice `capacity`
    uint64_t additions;    // counts keys added, to detect them during foreach
    // Changes when keys are added or removed or the entries are rebuilt:
    // whenever a search's result could change.
    uint64_t shape;
    // The last key searched for, and what the search found (see
    // qiq_lookup), good while `shape` is `recent_shape`. Code often searches
    // for the same key twice in a row: `m[k] = (m[k] ?? 0) + 1`, `m[k] += 1`,
    // or map_key_exists(m, k) then m[k]. A string key is held (a reference
    // the map keeps until it remembers another key, or is freed), so no
    // other string can take its address meanwhile, and the same address
    // means the same key.
    uint64_t recent_key;
    uint64_t recent_hash;
    size_t recent_slot;
    bool recent_found;
    uint64_t recent_shape;
} QiqMap;

// Each index slot holds a 32-bit position and 32 bits of the key's hash (see
// QIQ_SLOT). Without the hash bits, a search read the entry of every slot it
// passed to compare hashes; with them, a search for a key that's missing from
// a large map reads no entries at all most of the time, which made looking
// up 8 million int keys (three in four missing) in a 2-million-key map 40%
// faster, while inserting took the same time. The 32-bit position limits a
// map to QIQ_MAX_ENTRIES entries, live or dead.
#define QIQ_EMPTY_SLOT UINT64_MAX
// An index slot: the entry's position in the low 32 bits, and 32 bits of its
// key's hash above, so that a search skips slots whose hash differs without
// reading their entries (in a large map, each a likely cache miss).
#define QIQ_TAG(hash) ((uint64_t)((uint32_t)(hash) ^ (uint32_t)((hash) >> 32)) << 32)
#define QIQ_SLOT(hash, position) (QIQ_TAG(hash) | (uint64_t)(position))
#define QIQ_POSITION(slot) ((uint32_t)(slot))
#define QIQ_MAX_ENTRIES ((size_t)UINT32_MAX)

static uint64_t qiq_mix(uint64_t value) {
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    value ^= value >> 31;
    return value;
}

// A string key's hash: the 32-bit FNV-1a hash of its bytes, kept in the
// string's header (QIQ_HASHED) so that looking up or inserting the same
// string again doesn't read its bytes. Literals are read-only and are hashed
// each time. Unlike int keys, the hash isn't passed through qiq_mix: FNV's
// small prime puts keys that differ only in their last characters ("item1",
// "item2") in nearby index slots, so looking up such keys one after another
// mostly finds the index in the cache (a third faster with a million keys),
// and the lowest bits are still spread well enough for linear probing.
static uint64_t qiq_hash_string(const char *text) {
    if (text == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "null string used as map key");
    QiqHeader *header = QIQ_HEADER(text);
    if (header->flags & QIQ_HASHED) return header->hash;
    uint32_t hash = UINT32_C(2166136261);
    for (const unsigned char *cursor = (const unsigned char *)text; *cursor != 0; cursor++) {
        hash ^= *cursor;
        hash *= UINT32_C(16777619);
    }
    if (header->references > 0) {
        header->hash = hash;
        header->flags |= QIQ_HASHED;
    }
    return hash;
}

// The helpers below take the key type (QiqMap's key_type) as an argument: the
// fast paths call them with a constant 0 for int keys, which then compile to
// code for ints alone.
#define QIQ_ALWAYS_INLINE static inline __attribute__((always_inline))

QIQ_ALWAYS_INLINE uint64_t qiq_hash_typed(uint32_t type, uint64_t key) {
    switch (type) {
        case 1: {
            union { uint64_t bits; double number; } value = { .bits = key };
            if (isnan(value.number)) qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "NaN cannot be used as a map key");
            if (value.number == 0.0) key = 0;
            return qiq_mix(key);
        }
        case 3:
        case 4:
            return qiq_hash_string((const char *)(uintptr_t)key);
        default:
            return qiq_mix(key);
    }
}

static const char *qiq_skip_value_descriptor(const char *descriptor);
static bool qiq_payloads_equal(const char *descriptor, uint64_t left, uint64_t right);
static uint64_t qiq_hash_fields(int64_t class_id, const uint64_t *fields);

// A field's hash, for struct keys: equal as == says means the same hash, so
// -0.0 hashes as 0.0, and null (0) as 0.
static uint64_t qiq_hash_payload(const char *descriptor, uint64_t payload) {
    switch (*descriptor) {
    case 'd':
        return qiq_hash_typed(1, payload);
    case 's':
    case 'c':
        return payload == 0 ? 0 : qiq_hash_string((const char *)(uintptr_t)payload);
    case 'N':
        return payload == 0 ? 0 : qiq_mix(qiq_hash_payload(descriptor + 1, QIQ_BOX_VALUE(payload)) + 1);
    case 'S':
        return qiq_hash_fields(QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor), (const uint64_t *)(uintptr_t)payload);
    case 'B':
        return payload == 0 ? 0 : qiq_mix(qiq_hash_fields(QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor), (const uint64_t *)(uintptr_t)payload) + 1);
    default:
        return qiq_mix(payload);
    }
}

// A struct key's hash, from its fields (`fields`, its slots). The compiler
// allows only fields that can be hashed: scalars, their ? forms, and structs
// of these.
static uint64_t qiq_hash_fields(int64_t class_id, const uint64_t *fields) {
    uint64_t hash = UINT64_C(0x9e3779b97f4a7c15);
    size_t slot = 0;
    const char *tuple = strchr(qiq_class_values[class_id], '|') + 1;
    for (const char *field = tuple + 1; *field != ')'; field = qiq_skip_value_descriptor(field)) {
        if (*field == 'S') {
            hash = qiq_mix(hash ^ qiq_hash_payload(field, (uint64_t)(uintptr_t)&fields[slot]));
            slot += QIQ_STRUCT_SLOTS(QIQ_STRUCT_DESCRIPTOR_CLASS(field));
        } else {
            hash = qiq_mix(hash ^ qiq_hash_payload(field, fields[slot]));
            slot++;
        }
    }
    return hash;
}

// Whether two struct keys (their slots' addresses) have equal fields.
static bool qiq_struct_keys_equal(int64_t class_id, uint64_t left, uint64_t right) {
    return left == right || qiq_payloads_equal(strchr(qiq_class_values[class_id], '|') + 1, left, right);
}

static uint64_t qiq_hash_key(const QiqMap *map, uint64_t key) {
    if (map->key_type == 5) return qiq_hash_fields(map->key_class, (const uint64_t *)(uintptr_t)key);
    return qiq_hash_typed(map->key_type, key);
}

QIQ_ALWAYS_INLINE int qiq_keys_equal(uint32_t type, uint64_t left, uint64_t right) {
    switch (type) {
        case 1: {
            union { uint64_t bits; double number; } a = { .bits = left };
            union { uint64_t bits; double number; } b = { .bits = right };
            if (isnan(a.number) || isnan(b.number)) return 0;
            return a.number == b.number;
        }
        case 3:
        case 4:
            // (See qiq_entry_has for keys copied into their entries.)
            // Strings are shared, not copied, so a lookup often passes the
            // very string the map holds (a key from an array, map_keys(), or
            // the variable it was inserted with); then there's no need to
            // read the stored key's bytes, which in a large map are often
            // not in the cache.
            return left == right
                || strcmp((const char *)(uintptr_t)left, (const char *)(uintptr_t)right) == 0;
        default:
            return left == right;
    }
}

static QiqMap *qiq_require_map(void *handle, const char *message) {
    if (handle == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, message);
    return (QiqMap *)handle;
}

// Whether `entry` holds `key`: for a short string key, by its copy.
QIQ_ALWAYS_INLINE bool qiq_entry_has(const QiqEntry *entry, uint32_t type, uint64_t key) {
    if ((type == 3 || type == 4) && entry->short_key && entry->key != key) {
        const char *probe = (const char *)(uintptr_t)key;
        size_t length = entry->short_length;
        // As strcmp compares: the copy's bytes, then the probe ends there.
        for (size_t at = 0; at < length; at++) {
            if (probe[at] != entry->short_text[at]) return false;
        }
        return probe[length] == '\0';
    }
    return qiq_keys_equal(type, entry->key, key);
}

// Searches the index for `key`: the slot of its live entry (*found true),
// or the empty slot the search ended at (*found false), where it's added.
QIQ_ALWAYS_INLINE size_t qiq_probe_typed(const QiqMap *map, uint32_t type, uint64_t key, uint64_t hash, bool *found) {
    size_t mask = map->index_capacity - 1;
    for (size_t slot = (size_t)hash & mask;; slot = (slot + 1) & mask) {
        uint64_t tagged = map->index[slot];
        if (tagged == QIQ_EMPTY_SLOT) {
            *found = false;
            return slot;
        }
        if ((tagged & ~(uint64_t)UINT32_MAX) != QIQ_TAG(hash)) continue;
        const QiqEntry *entry = &map->entries[QIQ_POSITION(tagged)];
        if (entry->live && entry->hash == hash
            && (type == 5 ? qiq_struct_keys_equal(map->key_class, entry->key, key) : qiq_entry_has(entry, type, key))) {
            *found = true;
            return slot;
        }
    }
}

static size_t qiq_probe(const QiqMap *map, uint64_t key, uint64_t hash, bool *found) {
    return qiq_probe_typed(map, map->key_type, key, hash, found);
}

// The live entry for `key`, or NULL.
static QiqEntry *qiq_find(QiqMap *map, uint64_t key, uint64_t hash) {
    bool found;
    size_t slot = qiq_probe(map, key, hash, &found);
    return found ? &map->entries[QIQ_POSITION(map->index[slot])] : NULL;
}

// Whether the fast paths below can take `key`: hashing it can't throw, as it
// does for a null string or a NaN double. Struct keys (5) always take the
// slow paths: they're passed as the address of a copy that changes, so the
// recent-lookup cache can't tell them apart by address.
QIQ_ALWAYS_INLINE bool qiq_fast_key(uint32_t type, uint64_t key) {
    switch (type) {
        case 5:
            return false;
        case 1: {
            union { uint64_t bits; double number; } value = { .bits = key };
            return !isnan(value.number);
        }
        case 3:
        case 4:
            return key != 0;
        default:
            return true;
    }
}

// qiq_probe, reusing the last search when it was for the same key and
// nothing has changed since; *hash gets the key's hash. The key must pass
// qiq_fast_key.
QIQ_ALWAYS_INLINE size_t qiq_lookup(QiqMap *map, uint32_t type, uint64_t key, uint64_t *hash, bool *found) {
    if (map->recent_shape == map->shape && map->recent_key == key) {
        *hash = map->recent_hash;
        *found = map->recent_found;
        return map->recent_slot;
    }
    *hash = qiq_hash_typed(type, key);
    size_t slot = qiq_probe_typed(map, type, key, *hash, found);
    if (type == 3 || type == 4) {
        // Hold the new key before letting go of the old, which may be it.
        qiq_retain((void *)(uintptr_t)key);
        qiq_release((void *)(uintptr_t)map->recent_key);
    }
    map->recent_key = key;
    map->recent_hash = *hash;
    map->recent_slot = slot;
    map->recent_found = *found;
    map->recent_shape = map->shape;
    return slot;
}

// qiq_lookup for the fast paths, with int keys (the most common) handled by
// code of their own: false, doing nothing, for a key they can't take (see
// qiq_fast_key). *slot, *hash and *found are as qiq_lookup gives them.
QIQ_ALWAYS_INLINE bool qiq_search(QiqMap *map, uint64_t key, size_t *slot, uint64_t *hash, bool *found) {
    uint32_t type = map->key_type;
    if (type == 0) {
        *slot = qiq_lookup(map, 0, key, hash, found);
        return true;
    }
    if (!qiq_fast_key(type, key)) return false;
    *slot = qiq_lookup(map, type, key, hash, found);
    return true;
}

// Adds a new key at `slot`, the empty index slot its search ended at; the
// entries must have room.
void *qiq_object_new(int64_t field_count, int64_t class_id);

// A struct key, given as its slots' address, copied into a box the map owns
// (holding a reference to each string in it).
static uint64_t qiq_struct_key_box(int64_t class_id, uint64_t key) {
    size_t slots = QIQ_STRUCT_SLOTS(class_id);
    void *copy = qiq_object_new((int64_t)slots, class_id);
    memcpy(copy, (const void *)(uintptr_t)key, slots * 8);
    qiq_struct_elements_retain(qiq_class_reference_fields[class_id], copy, 1);
    return (uint64_t)(uintptr_t)copy;
}

static inline void qiq_add_at(QiqMap *map, size_t slot, uint64_t key, uint64_t value, uint64_t hash) {
    if (map->key_type == 5) key = qiq_struct_key_box(map->key_class, key);
    size_t position = map->used++;
    QiqEntry *entry = &map->entries[position];
    *entry = (QiqEntry){.key = key, .value = value, .hash = hash, .live = true};
    if (map->key_type == 3 || map->key_type == 4) {
        const char *text = (const char *)(uintptr_t)key;
        size_t length = strnlen(text, QIQ_SHORT_KEY + 1);
        if (length <= QIQ_SHORT_KEY) {
            entry->short_key = true;
            entry->short_length = (uint8_t)length;
            memcpy(entry->short_text, text, length);
        }
    }
    map->index[slot] = QIQ_SLOT(hash, position);
    map->length++;
    map->additions++;
    map->shape++;
}

// Rebuilds the entries without dead ones (or with more room) and the index.
static void qiq_rebuild(QiqMap *map, size_t capacity) {
    if (capacity > QIQ_MAX_ENTRIES) {
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "a map can hold at most 4294967295 entries");
    }
    size_t live = 0;
    for (size_t position = 0; position < map->used; position++) {
        if (map->entries[position].live) map->entries[live++] = map->entries[position];
    }
    if (capacity != map->capacity) {
        QiqEntry *grown = realloc(map->entries, capacity * sizeof *grown);
        if (grown == NULL) qiq_fatal("out of memory growing map");
        map->entries = grown;
        map->capacity = capacity;
    }
    map->used = live;
    map->shape++;
    size_t index_capacity = 16;
    while (index_capacity < capacity * 2) index_capacity *= 2;
    if (index_capacity != map->index_capacity) {
        free(map->index);
        map->index = malloc(index_capacity * sizeof *map->index);
        if (map->index == NULL) qiq_fatal("out of memory growing map");
        map->index_capacity = index_capacity;
    }
    memset(map->index, 0xff, index_capacity * sizeof *map->index);  // QIQ_EMPTY_SLOT
    size_t mask = index_capacity - 1;
    for (size_t position = 0; position < live; position++) {
        size_t slot = (size_t)map->entries[position].hash & mask;
        while (map->index[slot] != QIQ_EMPTY_SLOT) slot = (slot + 1) & mask;
        map->index[slot] = QIQ_SLOT(map->entries[position].hash, position);
    }
}

// `value_references` is 1 when values are references, plus QIQ_CONTENTS_MAY_CYCLE
// when they can be part of a cycle. Key types 3 and 4 (string and char) are
// references. For struct keys, `key_type` is 5 plus the struct's class id
// shifted left 8 bits; the map keeps each key in a box of its own (see
// qiq_struct_key_box), and is passed the address of the key's slots, which
// it copies when it adds the key and otherwise only reads.
void *qiq_map_new(uint32_t key_type, int32_t value_references) {
    uint32_t key_class = 0;
    if ((key_type & 0xff) == 5) {
        key_class = key_type >> 8;
        key_type = 5;
    }
    uint32_t flags = (key_type >= 3 ? QIQ_KEYS_ARE_REFERENCES : 0)
        | (value_references & 1 ? QIQ_VALUES_ARE_REFERENCES : 0)
        | ((uint32_t)value_references & QIQ_CONTENTS_MAY_CYCLE);
    QiqMap *map = qiq_allocate(sizeof(QiqMap), QIQ_KIND_MAP, flags);
    map->key_type = key_type;
    map->key_class = key_class;
    map->shape = 1;
    map->capacity = 8;
    map->entries = malloc(map->capacity * sizeof *map->entries);
    if (map->entries == NULL) qiq_fatal("out of memory creating map");
    qiq_rebuild(map, map->capacity);
    return map;
}

// Takes over one reference to `key` (except a struct key, which is copied)
// and `value` when they are references.
// The guarded slow path of qiq_map_set: any key type, growing the entries,
// and a null map.
__attribute__((noinline, cold)) void qiq_map_set_slow(void *handle, uint64_t key, uint64_t value);
QIQ_GUARDED_VOID(qiq_map_set_slow, (void *handle, uint64_t key, uint64_t value), (handle, key, value)) {
    QiqMap *map = qiq_require_map(handle, "cannot insert into an uninitialized map");
    uint32_t flags = QIQ_HEADER(map)->flags;
    uint64_t hash = qiq_hash_key(map, key);
    QiqEntry *entry = qiq_find(map, key, hash);
    if (entry != NULL) {
        // An existing key: keep the stored key, replace the value.
        if ((flags & QIQ_KEYS_ARE_REFERENCES) && map->key_type != 5) qiq_release((void *)(uintptr_t)key);
        uint64_t old = entry->value;
        entry->value = value;
        if (flags & QIQ_VALUES_ARE_REFERENCES) qiq_release((void *)(uintptr_t)old);
        return;
    }
    if (map->used == map->capacity) {
        // Mostly dead entries: compact in place; otherwise grow.
        qiq_rebuild(map, map->length * 2 < map->used ? map->capacity : map->capacity * 2);
    }
    bool found;
    size_t slot = qiq_probe(map, key, hash, &found);
    qiq_add_at(map, slot, key, value, hash);
}

// The operations below are inlined into compiled code (the runtime is
// linked in before optimizing, as with qiq_retain): their common cases can't
// throw. A null string or NaN double key, a null map, a missing key read
// with map[key], and growing the entries call the guarded slow paths.

__attribute__((always_inline)) void qiq_map_set(void *handle, uint64_t key, uint64_t value) {
    QiqMap *map = (QiqMap *)handle;
    uint64_t hash;
    bool found;
    size_t slot;
    if (__builtin_expect(map != NULL && map->used < map->capacity, 1) && qiq_search(map, key, &slot, &hash, &found)) {
        if (found) {
            // An existing key: keep the stored key, replace the value.
            QiqEntry *entry = &map->entries[QIQ_POSITION(map->index[slot])];
            if (map->key_type == 3 || map->key_type == 4) qiq_release((void *)(uintptr_t)key);
            uint64_t old = entry->value;
            entry->value = value;
            if (QIQ_HEADER(map)->flags & QIQ_VALUES_ARE_REFERENCES) qiq_release((void *)(uintptr_t)old);
        } else {
            qiq_add_at(map, slot, key, value, hash);
        }
        return;
    }
    qiq_map_set_slow(handle, key, value);
}

__attribute__((noinline, cold)) uint64_t qiq_map_get_slow(void *handle, uint64_t key);
QIQ_GUARDED(uint64_t, qiq_map_get_slow, 0, (void *handle, uint64_t key), (handle, key)) {
    QiqMap *map = qiq_require_map(handle, "cannot read from an uninitialized map");
    QiqEntry *entry = qiq_find(map, key, qiq_hash_key(map, key));
    if (entry == NULL) qiq_throw(QIQ_KEY_NOT_FOUND_EXCEPTION, "map key not found");
    return entry->value;
}

__attribute__((always_inline)) uint64_t qiq_map_get(void *handle, uint64_t key) {
    QiqMap *map = (QiqMap *)handle;
    uint64_t hash;
    bool found;
    size_t slot;
    if (__builtin_expect(map != NULL, 1) && qiq_search(map, key, &slot, &hash, &found)) {
        if (__builtin_expect(found, 1)) return map->entries[QIQ_POSITION(map->index[slot])].value;
    }
    return qiq_map_get_slow(handle, key);
}

void *qiq_object_new(int64_t field_count, int64_t class_id);

// The box in `slot`, a `?Point` variable known not to be null (see the
// compiler's narrow), copied first when another value shares it, so that
// changing its fields changes this variable's only.
void *qiq_struct_box_unshared(void **slot) {
    void *boxed = *slot;
    if (QIQ_COUNT(boxed)->references > 1) {
        int64_t class_id = QIQ_CLASS_ID(boxed);
        size_t slots = QIQ_STRUCT_SLOTS(class_id);
        void *copy = qiq_object_new((int64_t)slots, class_id);
        memcpy(copy, boxed, slots * 8);
        qiq_struct_elements_retain(qiq_class_reference_fields[class_id], copy, 1);
        *slot = copy;
        qiq_release(boxed);
        boxed = copy;
    }
    return boxed;
}

// For changing a struct value in place, `map[key]->field = ...`: its box
// (see the compiler's encode_stored), first copied when another map shares
// it (map_merge, map_filter), so the change shows in this map only.
QIQ_GUARDED(void *, qiq_map_struct_place, NULL, (void *handle, uint64_t key), (handle, key)) {
    QiqMap *map = qiq_require_map(handle, "cannot read from an uninitialized map");
    QiqEntry *entry = qiq_find(map, key, qiq_hash_key(map, key));
    if (entry == NULL) qiq_throw(QIQ_KEY_NOT_FOUND_EXCEPTION, "map key not found");
    return qiq_struct_box_unshared((void **)&entry->value);
}

// For `map[key] ?? default`: whether the key is present, storing its value.
__attribute__((noinline, cold)) bool qiq_map_find_slow(void *handle, uint64_t key, uint64_t *value);
QIQ_GUARDED(bool, qiq_map_find_slow, false, (void *handle, uint64_t key, uint64_t *value), (handle, key, value)) {
    QiqMap *map = qiq_require_map(handle, "cannot read from an uninitialized map");
    QiqEntry *entry = qiq_find(map, key, qiq_hash_key(map, key));
    if (entry == NULL) return false;
    *value = entry->value;
    return true;
}

__attribute__((always_inline)) bool qiq_map_find(void *handle, uint64_t key, uint64_t *value) {
    QiqMap *map = (QiqMap *)handle;
    uint64_t hash;
    bool found;
    size_t slot;
    if (__builtin_expect(map != NULL, 1) && qiq_search(map, key, &slot, &hash, &found)) {
        if (found) *value = map->entries[QIQ_POSITION(map->index[slot])].value;
        return found;
    }
    return qiq_map_find_slow(handle, key, value);
}

// map_key_exists(map, key)
__attribute__((noinline, cold)) bool qiq_map_has_slow(void *handle, uint64_t key);
QIQ_GUARDED(bool, qiq_map_has_slow, false, (void *handle, uint64_t key), (handle, key)) {
    QiqMap *map = qiq_require_map(handle, "map_key_exists: the map is null");
    return qiq_find(map, key, qiq_hash_key(map, key)) != NULL;
}

__attribute__((always_inline)) bool qiq_map_has(void *handle, uint64_t key) {
    QiqMap *map = (QiqMap *)handle;
    uint64_t hash;
    bool found;
    size_t slot;
    if (__builtin_expect(map != NULL, 1) && qiq_search(map, key, &slot, &hash, &found)) {
        return found;
    }
    return qiq_map_has_slow(handle, key);
}

// Marks an entry dead, releasing its key and value. The index keeps
// pointing at it until the next rebuild, so searches through it still work.
static inline void qiq_remove_entry(QiqMap *map, QiqEntry *entry) {
    uint32_t flags = QIQ_HEADER(map)->flags;
    entry->live = false;
    map->length--;
    map->shape++;
    if (flags & QIQ_KEYS_ARE_REFERENCES) qiq_release((void *)(uintptr_t)entry->key);
    if (flags & QIQ_VALUES_ARE_REFERENCES) qiq_release((void *)(uintptr_t)entry->value);
}

// unset(map[key]): removes the entry if present.
__attribute__((noinline, cold)) void qiq_map_remove_slow(void *handle, uint64_t key);
QIQ_GUARDED_VOID(qiq_map_remove_slow, (void *handle, uint64_t key), (handle, key)) {
    QiqMap *map = qiq_require_map(handle, "unset: the map is null");
    QiqEntry *entry = qiq_find(map, key, qiq_hash_key(map, key));
    if (entry != NULL) qiq_remove_entry(map, entry);
}

__attribute__((always_inline)) void qiq_map_remove(void *handle, uint64_t key) {
    QiqMap *map = (QiqMap *)handle;
    uint64_t hash;
    bool found;
    size_t slot;
    if (__builtin_expect(map != NULL, 1) && qiq_search(map, key, &slot, &hash, &found)) {
        if (found) qiq_remove_entry(map, &map->entries[QIQ_POSITION(map->index[slot])]);
        return;
    }
    qiq_map_remove_slow(handle, key);
}

// len() of a map: the number of entries.
__attribute__((noinline, cold)) int64_t qiq_len_map_checked(void *handle);
QIQ_GUARDED(int64_t, qiq_len_map_checked, 0, (void *handle), (handle)) {
    return (int64_t)qiq_require_map(handle, "len() of a null map")->length;
}

// The common case of qiq_len_map_checked, without its exception guard, which
// only the errors need.
int64_t qiq_len_map(void *handle) {
    if (__builtin_expect(handle != NULL, 1)) return (int64_t)((QiqMap *)handle)->length;
    return qiq_len_map_checked(handle);
}

// ---------------------------------------------------------------------------
// Iteration, for foreach: positions 0 to qiq_map_iteration_end, skipping
// dead entries. Keys added during the loop would move entries when the map
// is rebuilt, so they make the loop throw (as in Python); removing keys and
// changing values are fine.

__attribute__((noinline, cold)) int64_t qiq_map_iteration_end_checked(void *handle);
QIQ_GUARDED(int64_t, qiq_map_iteration_end_checked, 0, (void *handle), (handle)) {
    return (int64_t)qiq_require_map(handle, "cannot iterate an uninitialized map")->used;
}

// The common case of qiq_map_iteration_end_checked, without its exception guard, which
// only the errors need.
int64_t qiq_map_iteration_end(void *handle) {
    if (__builtin_expect(handle != NULL, 1)) return (int64_t)((QiqMap *)handle)->used;
    return qiq_map_iteration_end_checked(handle);
}

uint64_t qiq_map_version(void *handle) {
    return handle == NULL ? 0 : ((QiqMap *)handle)->additions;
}

__attribute__((noinline, cold)) bool qiq_map_entry_live_checked(void *handle, int64_t position, uint64_t version);
QIQ_GUARDED(bool, qiq_map_entry_live_checked, false, (void *handle, int64_t position, uint64_t version),
            (handle, position, version)) {
    QiqMap *map = (QiqMap *)handle;
    if (map->additions != version) {
        qiq_throw(QIQ_LOGIC_EXCEPTION, "a key was added to a map during foreach over it");
    }
    return map->entries[position].live;
}

// The common case of qiq_map_entry_live_checked, without its exception guard, which
// only the errors need.
bool qiq_map_entry_live(void *handle, int64_t position, uint64_t version) {
    QiqMap *map = (QiqMap *)handle;
    if (__builtin_expect(map->additions == version, 1)) return map->entries[position].live;
    return qiq_map_entry_live_checked(handle, position, version);
}

uint64_t qiq_map_key_at(void *handle, int64_t position) {
    return ((QiqMap *)handle)->entries[position].key;
}

uint64_t qiq_map_value_at(void *handle, int64_t position) {
    return ((QiqMap *)handle)->entries[position].value;
}

// ---------------------------------------------------------------------------
// map_keys, map_values, in_map

static void *qiq_map_column(QiqMap *map, bool keys, int64_t element_size, int32_t flags) {
    int64_t index = 0;
    if (flags & QIQ_ELEMENTS_ARE_STRUCTS) {
        // Structs, each copied out of its box. The compiler passes the
        // struct's id even when it holds no references, and then the array
        // doesn't need the flag.
        int64_t class_id = (int64_t)((uint32_t)flags >> QIQ_STRUCT_ID_SHIFT);
        size_t slots = QIQ_STRUCT_SLOTS(class_id);
        if (strpbrk(qiq_class_reference_fields[class_id], "12") == NULL) flags = flags & 4;
        void *array = qiq_array_create((int64_t)map->length, element_size, flags);
        uint64_t *data = QIQ_ARRAY_DATA(array);
        for (size_t position = 0; position < map->used; position++) {
            QiqEntry *entry = &map->entries[position];
            if (!entry->live) continue;
            memcpy(data + (size_t)index++ * slots, (void *)(uintptr_t)(keys ? entry->key : entry->value), slots * 8);
        }
        if (flags & QIQ_ELEMENTS_ARE_STRUCTS) qiq_struct_elements_retain(qiq_class_reference_fields[class_id], data, index);
        return array;
    }
    void *array = qiq_array_create((int64_t)map->length, element_size, flags);
    bool references = flags & 1;
    for (size_t position = 0; position < map->used; position++) {
        QiqEntry *entry = &map->entries[position];
        if (!entry->live) continue;
        uint64_t payload = keys ? entry->key : entry->value;
        if (references) qiq_retain((void *)(uintptr_t)payload);
        if (element_size == 1) {
            ((uint8_t *)QIQ_ARRAY_DATA(array))[index++] = (uint8_t)payload;
        } else {
            ((uint64_t *)QIQ_ARRAY_DATA(array))[index++] = payload;
        }
    }
    return array;
}

// The keys or values in insertion order, as a new array; `flags` are the
// array's (see qiq_array_create).
QIQ_GUARDED(void *, qiq_map_keys, NULL, (void *handle, int64_t element_size, int32_t flags),
            (handle, element_size, flags)) {
    return qiq_map_column(qiq_require_map(handle, "map_keys: the map is null"), true, element_size, flags);
}

QIQ_GUARDED(void *, qiq_map_values, NULL, (void *handle, int64_t element_size, int32_t flags),
            (handle, element_size, flags)) {
    return qiq_map_column(qiq_require_map(handle, "map_values: the map is null"), false, element_size, flags);
}

// ---------------------------------------------------------------------------
// == and != on arrays and maps, which compare contents, and in_map.
//
// Values are described as for json_encode (see json.c): i int, d double,
// b bool, y byte, s string, c char, a<element>, m<key><value>, N<scalar>,
// (<values>) for a tuple. The compiler
// allows == only on types without objects or functions, so a value can't
// contain itself and the comparison always ends.

static const char *qiq_skip_value_descriptor(const char *descriptor) {
    switch (*descriptor) {
    case 'a': return qiq_skip_value_descriptor(descriptor + 1);
    case 'm': return qiq_skip_value_descriptor(qiq_skip_value_descriptor(descriptor + 1));
    case 'N': return descriptor + 2;
    case 'S':
    case 'B': return QIQ_STRUCT_DESCRIPTOR_END(descriptor);
    case '(': {
        const char *cursor = descriptor + 1;
        while (*cursor != ')') cursor = qiq_skip_value_descriptor(cursor);
        return cursor + 1;
    }
    default: return descriptor + 1;
    }
}

static bool qiq_payloads_equal(const char *descriptor, uint64_t left, uint64_t right);

// Same length, and equal elements in order.
static bool qiq_arrays_equal(const char *element, void *left, void *right) {
    int64_t length = QIQ_ARRAY_LENGTH(left);
    if (length != QIQ_ARRAY_LENGTH(right)) return false;
    if (*element == 'b' || *element == 'y') {
        return memcmp(QIQ_ARRAY_DATA(left), QIQ_ARRAY_DATA(right), (size_t)length) == 0;
    }
    const uint64_t *a = QIQ_ARRAY_DATA(left);
    const uint64_t *b = QIQ_ARRAY_DATA(right);
    if (*element == 'i') return memcmp(a, b, (size_t)length * sizeof *a) == 0;
    if (*element == 'S') {
        // Structs, inline: compared where they are.
        size_t slots = QIQ_STRUCT_SLOTS(QIQ_STRUCT_DESCRIPTOR_CLASS(element));
        for (int64_t index = 0; index < length; index++) {
            if (!qiq_payloads_equal(element, (uint64_t)(uintptr_t)(a + index * slots), (uint64_t)(uintptr_t)(b + index * slots))) return false;
        }
        return true;
    }
    for (int64_t index = 0; index < length; index++) {
        if (!qiq_payloads_equal(element, a[index], b[index])) return false;
    }
    return true;
}

// The same keys, each with an equal value; insertion order doesn't matter.
static bool qiq_maps_equal(const char *key, QiqMap *left, QiqMap *right) {
    if (left->length != right->length) return false;
    const char *value = qiq_skip_value_descriptor(key);
    for (size_t position = 0; position < left->used; position++) {
        QiqEntry *entry = &left->entries[position];
        if (!entry->live) continue;
        // Both maps have the same key type, so the stored hash is valid in
        // `right` too.
        QiqEntry *other = qiq_find(right, entry->key, entry->hash);
        if (other == NULL || !qiq_payloads_equal(value, entry->value, other->value)) return false;
    }
    return true;
}

// Two payloads (as stored in arrays of 8-byte elements and in maps) of the
// type `descriptor` describes: numbers and bools by value (so NaN isn't
// equal to itself, and -0.0 equals 0.0), strings and chars by content,
// arrays and maps by contents; null equals only null.
static bool qiq_payloads_equal(const char *descriptor, uint64_t left, uint64_t right) {
    switch (*descriptor) {
    case 'd': {
        double a, b;
        memcpy(&a, &left, sizeof a);
        memcpy(&b, &right, sizeof b);
        return a == b;
    }
    case 's':
    case 'c':
        return left == right
            || (left != 0 && right != 0 && strcmp((const char *)(uintptr_t)left, (const char *)(uintptr_t)right) == 0);
    case 'a':
    case 'm':
        if (left == right) return true;
        if (left == 0 || right == 0) return false;
        return *descriptor == 'a'
            ? qiq_arrays_equal(descriptor + 1, (void *)(uintptr_t)left, (void *)(uintptr_t)right)
            : qiq_maps_equal(descriptor + 1, (QiqMap *)(uintptr_t)left, (QiqMap *)(uintptr_t)right);
    case '(': {
        // Tuples: both null, or equal values in order (an object's fields).
        if (left == right) return true;
        if (left == 0 || right == 0) return false;
        const uint64_t *a = (const uint64_t *)(uintptr_t)left;
        const uint64_t *b = (const uint64_t *)(uintptr_t)right;
        size_t slot = 0;
        for (const char *element = descriptor + 1; *element != ')'; element = qiq_skip_value_descriptor(element)) {
            if (*element == 'S') {
                if (!qiq_payloads_equal(element, (uint64_t)(uintptr_t)&a[slot], (uint64_t)(uintptr_t)&b[slot])) return false;
                slot += QIQ_STRUCT_SLOTS(QIQ_STRUCT_DESCRIPTOR_CLASS(element));
            } else {
                if (!qiq_payloads_equal(element, a[slot], b[slot])) return false;
                slot++;
            }
        }
        return true;
    }
    case 'S':
        // Structs: equal fields (a struct's address is never null).
        return qiq_payloads_equal(strchr(qiq_class_values[QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)], '|') + 1, left, right);
    case 'B':
        // `?Point`s: both null, or boxes holding equal Points.
        if (left == right) return true;
        if (left == 0 || right == 0) return false;
        return qiq_payloads_equal(strchr(qiq_class_values[QIQ_STRUCT_DESCRIPTOR_CLASS(descriptor)], '|') + 1, left, right);
    case 'N':
        // Nullable scalars: both null, or both set to equal scalars.
        if (left == right) return true;
        if (left == 0 || right == 0) return false;
        return qiq_payloads_equal(descriptor + 1, QIQ_BOX_VALUE(left), QIQ_BOX_VALUE(right));
    case 'o': {
        // Objects: the same object, or for a case of an enum whose cases
        // carry values, the same case with equal values.
        if (left == right) return true;
        if (left == 0 || right == 0) return false;
        int64_t class_id = QIQ_CLASS_ID((void *)(uintptr_t)left);
        const char *values = qiq_class_values[class_id];
        if (values == NULL || QIQ_CLASS_ID((void *)(uintptr_t)right) != class_id) return false;
        return qiq_payloads_equal(strchr(values, '|') + 1, left, right);
    }
    default:
        return left == right;
    }
}

// `box == value`, for a nullable scalar (null, or its box) and a scalar of
// the type `descriptor` describes, given as its 64 bits.
bool qiq_nullable_equals(const char *descriptor, void *box, uint64_t bits) {
    return box != NULL && qiq_payloads_equal(descriptor, QIQ_BOX_VALUE(box), bits);
}

// Whether two payloads of the type `descriptor` describes are equal, as ==
// would say, for array.c (in_array, array_search, array_unique).
bool qiq_payload_equal(const char *descriptor, uint64_t left, uint64_t right) {
    return qiq_payloads_equal(descriptor, left, right);
}

// `left == right` for two arrays or two maps of the type `descriptor`
// describes ("a..." or "m...").
bool qiq_values_equal(const char *descriptor, void *left, void *right) {
    return qiq_payloads_equal(descriptor, (uint64_t)(uintptr_t)left, (uint64_t)(uintptr_t)right);
}

// in_map(map, value): whether an entry's value equals `value` as == would
// say (by contents for arrays and maps), or for objects, the same object.
// `descriptor` describes the map's values, as above, or is "o" for objects.
QIQ_GUARDED(bool, qiq_map_contains_value, false, (void *handle, uint64_t value, const char *descriptor), (handle, value, descriptor)) {
    QiqMap *map = qiq_require_map(handle, "in_map: the map is null");
    for (size_t position = 0; position < map->used; position++) {
        QiqEntry *entry = &map->entries[position];
        if (!entry->live) continue;
        if (qiq_payloads_equal(descriptor, entry->value, value)) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Combining maps: map_merge, map_diff_keys, map_intersect_keys, map_diff,
// map_intersect, and map_flip. Each makes a new map, leaving its arguments
// as they were, with its entries in the first map's order. The compiler has
// checked the maps' types.

// A new, empty map of the same type as `map`.
static QiqMap *qiq_map_like(QiqMap *map) {
    uint32_t flags = QIQ_HEADER(map)->flags;
    return qiq_map_new(map->key_type | map->key_class << 8, (flags & QIQ_VALUES_ARE_REFERENCES ? 1 : 0) | (QIQ_MAYBE_CYCLIC(map) ? QIQ_CONTENTS_MAY_CYCLE : 0));
}

// Adds an entry to `map`, which takes references of its own.
static void qiq_map_add(QiqMap *map, uint64_t key, uint64_t value) {
    uint32_t flags = QIQ_HEADER(map)->flags;
    if ((flags & QIQ_KEYS_ARE_REFERENCES) && map->key_type != 5 && key != 0) qiq_retain((void *)(uintptr_t)key);
    if ((flags & QIQ_VALUES_ARE_REFERENCES) && value != 0) qiq_retain((void *)(uintptr_t)value);
    qiq_map_set(map, key, value);
}

// map_merge(a, b): a's entries and then b's; for a key in both, b's value,
// in a's place.
QIQ_GUARDED(void *, qiq_map_merge, NULL, (void *left, void *right), (left, right)) {
    QiqMap *a = qiq_require_map(left, "map_merge: a map is null");
    QiqMap *b = qiq_require_map(right, "map_merge: a map is null");
    QiqMap *result = qiq_map_like(a);
    // Twice, a then b (which can be the same map).
    QiqMap *sources[2] = {a, b};
    for (int source = 0; source < 2; source++) {
        QiqMap *from = sources[source];
        for (size_t position = 0; position < from->used; position++) {
            QiqEntry *entry = &from->entries[position];
            if (entry->live) qiq_map_add(result, entry->key, entry->value);
        }
    }
    return result;
}

// map_diff_keys(a, b) and map_intersect_keys(a, b): a's entries whose key
// isn't in b (`present` false), or is (true). The values aren't compared,
// so b's can be of another type.
QIQ_GUARDED(void *, qiq_map_filter_keys, NULL, (void *left, void *right, bool present), (left, right, present)) {
    const char *message = present ? "map_intersect_keys: a map is null" : "map_diff_keys: a map is null";
    QiqMap *a = qiq_require_map(left, message);
    QiqMap *b = qiq_require_map(right, message);
    QiqMap *result = qiq_map_like(a);
    for (size_t position = 0; position < a->used; position++) {
        QiqEntry *entry = &a->entries[position];
        if (!entry->live) continue;
        bool found = qiq_find(b, entry->key, qiq_hash_key(b, entry->key)) != NULL;
        if (found == present) qiq_map_add(result, entry->key, entry->value);
    }
    return result;
}

// map_diff(a, b) and map_intersect(a, b): a's entries that b doesn't have
// with the same value (`present` false), or does (true). Values compare as
// == does, by the value type `descriptor` describes.
QIQ_GUARDED(void *, qiq_map_filter_entries, NULL, (void *left, void *right, const char *descriptor, bool present),
            (left, right, descriptor, present)) {
    const char *message = present ? "map_intersect: a map is null" : "map_diff: a map is null";
    QiqMap *a = qiq_require_map(left, message);
    QiqMap *b = qiq_require_map(right, message);
    QiqMap *result = qiq_map_like(a);
    for (size_t position = 0; position < a->used; position++) {
        QiqEntry *entry = &a->entries[position];
        if (!entry->live) continue;
        QiqEntry *other = qiq_find(b, entry->key, qiq_hash_key(b, entry->key));
        bool same = other != NULL && qiq_payloads_equal(descriptor, entry->value, other->value);
        if (same == present) qiq_map_add(result, entry->key, entry->value);
    }
    return result;
}

// map_flip(m): m's values as keys, and its keys as their values; a value
// that appears more than once gets the last key it has. `key_type` and
// `value_flags` describe the new map, as for qiq_map_new.
QIQ_GUARDED(void *, qiq_map_flip, NULL, (void *handle, uint32_t key_type, int32_t value_flags), (handle, key_type, value_flags)) {
    QiqMap *map = qiq_require_map(handle, "map_flip: the map is null");
    QiqMap *result = qiq_map_new(key_type, value_flags);
    for (size_t position = 0; position < map->used; position++) {
        QiqEntry *entry = &map->entries[position];
        if (!entry->live) continue;
        if ((key_type == 3 || key_type == 4) && entry->value == 0) {
            qiq_release(result);
            qiq_throwf(QIQ_RUNTIME_EXCEPTION, "map_flip: a value is null, which can't be a key");
        }
        qiq_map_add(result, entry->value, entry->key);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Used by the rest of the runtime.

void qiq_map_drop(void *handle) {
    QiqMap *map = (QiqMap *)handle;
    uint32_t flags = QIQ_HEADER(map)->flags;
    // The key qiq_lookup holds.
    if (flags & QIQ_KEYS_ARE_REFERENCES) qiq_release((void *)(uintptr_t)map->recent_key);
    if (flags & (QIQ_KEYS_ARE_REFERENCES | QIQ_VALUES_ARE_REFERENCES)) {
        for (size_t position = 0; position < map->used; position++) {
            if (!map->entries[position].live) continue;
            if (flags & QIQ_KEYS_ARE_REFERENCES) qiq_release((void *)(uintptr_t)map->entries[position].key);
            if (flags & QIQ_VALUES_ARE_REFERENCES) qiq_release((void *)(uintptr_t)map->entries[position].value);
        }
    }
    free(map->entries);
    free(map->index);
}

void qiq_map_visit_values(void *handle, void (*visit)(void *value)) {
    QiqMap *map = (QiqMap *)handle;
    if (!QIQ_MAYBE_CYCLIC(map)) return;
    for (size_t position = 0; position < map->used; position++) {
        if (map->entries[position].live && map->entries[position].value != 0) {
            visit((void *)(uintptr_t)map->entries[position].value);
        }
    }
}

void qiq_map_free_collected(void *handle) {
    QiqMap *map = (QiqMap *)handle;
    uint32_t flags = QIQ_HEADER(map)->flags;
    if (flags & QIQ_KEYS_ARE_REFERENCES) qiq_release((void *)(uintptr_t)map->recent_key);
    bool values = (flags & QIQ_VALUES_ARE_REFERENCES) && !QIQ_MAYBE_CYCLIC(map);
    for (size_t position = 0; position < map->used; position++) {
        if (!map->entries[position].live) continue;
        if (flags & QIQ_KEYS_ARE_REFERENCES) qiq_release((void *)(uintptr_t)map->entries[position].key);
        if (values) qiq_release((void *)(uintptr_t)map->entries[position].value);
    }
    free(map->entries);
    free(map->index);
}

size_t qiq_map_size(void *handle) {
    return ((QiqMap *)handle)->length;
}

uint32_t qiq_map_key_type(void *handle) {
    return ((QiqMap *)handle)->key_type;
}

// The live keys and values, in insertion order.
void qiq_map_collect(void *handle, uint64_t *keys, uint64_t *values) {
    QiqMap *map = (QiqMap *)handle;
    size_t count = 0;
    for (size_t position = 0; position < map->used; position++) {
        if (!map->entries[position].live) continue;
        keys[count] = map->entries[position].key;
        values[count] = map->entries[position].value;
        count++;
    }
}

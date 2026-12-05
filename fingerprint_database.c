#define _POSIX_C_SOURCE 200809L

#include "fingerprint_database.h"
#include "pcm_core.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FP_HEADER_SIZE 64u
#define FP_DISK_RECORD_SIZE 8u
#define FP_COMMON_FLAG UINT32_C(0x80000000)
#define FP_HASH_MASK ((UINT32_C(1) << FP_HASH_BITS) - 1)
_Static_assert(FP_MAX_POSTINGS_PER_HASH < (1u << (31 - FP_HASH_BITS)), "posting count overlaps common flag");
#define FP_INDEX_SHIFT 10u
#define FP_LARGE_INDEX_SHIFT 6u
#define FP_MAX_REFERENCE_WINDOWS (1 + (FP_MAX_REFERENCE - FP_WINDOW) / FP_HOP)
#define FP_MIN_REFERENCE_WINDOWS (1 + (FP_MIN_REFERENCE - FP_WINDOW) / FP_HOP)

typedef struct {
    char id[FP_MAX_ID + 1];
    uint16_t id_len, metadata_len, windows;
    unsigned char metadata[];
} fp_reference;

struct fp_database {
    fp_spectral_plan plan;
    fp_reference *references[FP_MAX_SIGNATURES];
    fp_posting *postings;
    uint32_t *offsets;
    unsigned index_shift;
    unsigned count, posting_count, posting_capacity, indexed_hashes, common_hashes;
    size_t metadata_bytes, reference_bytes;
    bool sealed;
};

static uint16_t fp_read16(const unsigned char *p)
{
    return (uint16_t) ((unsigned) p[0] | ((unsigned) p[1] << 8));
}

static uint32_t fp_read32(const unsigned char *p)
{
    return fp_read16(p) | ((uint32_t) fp_read16(p + 2) << 16);
}

static void fp_write16(unsigned char *p, uint16_t n)
{
    p[0] = (unsigned char) n;
    p[1] = (unsigned char) (n >> 8);
}

static void fp_write32(unsigned char *p, uint32_t n)
{
    fp_write16(p, (uint16_t) n);
    fp_write16(p + 2, (uint16_t) (n >> 16));
}

bool fp_metadata_next(const unsigned char *metadata, size_t length, size_t *position,
    const unsigned char **key, size_t *key_len, const unsigned char **value, size_t *value_len)
{
    if (*position > length || length - *position < 3) {
        return false;
    }
    const unsigned char *entry = metadata + *position;
    *key_len = entry[0];
    *value_len = fp_read16(entry + 1);
    if (*key_len + *value_len > length - *position - 3) {
        return false;
    }
    *key = entry + 3;
    *value = *key + *key_len;
    *position += 3 + *key_len + *value_len;
    return true;
}

static bool fp_token(const unsigned char *s, size_t len)
{
    if (!len) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

static bool fp_metadata_valid(const unsigned char *data, size_t size)
{
    const unsigned char *keys[FP_MAX_METADATA_ENTRIES];
    size_t lengths[FP_MAX_METADATA_ENTRIES], position = 0;
    unsigned count = 0;
    while (position < size) {
        const unsigned char *key, *value;
        size_t key_len, value_len;
        if (count == FP_MAX_METADATA_ENTRIES
                || !fp_metadata_next(data, size, &position, &key, &key_len, &value, &value_len)
                || key_len > FP_MAX_METADATA_KEY || value_len > FP_MAX_METADATA_VALUE
                || !fp_token(key, key_len)) {
            return false;
        }
        if (key_len == sizeof("classification") - 1 && !memcmp(key, "classification", key_len)
                && (value_len > FP_MAX_METADATA_KEY || !fp_token(value, value_len))) {
            return false;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (key_len == lengths[i] && !memcmp(key, keys[i], key_len)) {
                return false;
            }
        }
        keys[count] = key;
        lengths[count++] = key_len;
    }
    return true;
}

fp_database *fp_database_create(void)
{
    fp_database *database = calloc(1, sizeof(*database));
    if (database) {
        fp_spectral_init(&database->plan);
    }
    return database;
}

void fp_database_destroy(fp_database *database)
{
    if (!database) {
        return;
    }
    for (unsigned i = 0; i < database->count; ++i) {
        free(database->references[i]);
    }
    free(database->postings);
    free(database->offsets);
    free(database);
}

static bool fp_duplicate(const fp_database *database, const char *id, size_t id_len)
{
    for (unsigned i = 0; i < database->count; ++i) {
        const fp_reference *ref = database->references[i];
        if (ref->id_len == id_len && !memcmp(id, ref->id, id_len)) {
            return true;
        }
    }
    return false;
}

static fp_reference *fp_reference_create(const char *id, size_t id_len, unsigned windows,
    const unsigned char *metadata, size_t metadata_len)
{
    fp_reference *ref = malloc(sizeof(*ref) + metadata_len);
    if (ref) {
        memcpy(ref->id, id, id_len);
        ref->id[id_len] = '\0';
        ref->id_len = (uint16_t) id_len;
        ref->metadata_len = (uint16_t) metadata_len;
        ref->windows = (uint16_t) windows;
        if (metadata_len) {
            memcpy(ref->metadata, metadata, metadata_len);
        }
    }
    return ref;
}

static void fp_reference_append(fp_database *database, fp_reference *ref)
{
    database->references[database->count++] = ref;
    database->metadata_bytes += ref->metadata_len;
    database->reference_bytes += sizeof(*ref) + ref->metadata_len;
}

/* Check for independent anchor positions with unique hashes over a useful span.
 * Reset on gaps and bound the span exactly as for live evidence. */
static bool fp_reference_informative(const fp_posting *posts, unsigned count)
{
    uint32_t distinct[FP_EVIDENCE_CAPACITY];
    unsigned credited = 0, first = 0, last = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned frame = posts[i].frame;
        if (credited && (frame - last > FP_MAX_GAP_HOPS || frame - first >= FP_MAX_EVIDENCE_HOPS)) {
            credited = 0;
        }
        if (credited && (frame - last < 2)) {
            continue;
        }
        unsigned found = 0;
        while (found < credited && distinct[found] != posts[i].hash) {
            ++found;
        }
        if (found < credited) {
            continue;
        }
        if (!credited) {
            first = frame;
        }
        last = frame;
        if (credited < sizeof(distinct) / sizeof(distinct[0])) {
            distinct[credited++] = posts[i].hash;
        }
        if (credited >= FP_MIN_EVIDENCE && (last - first + 1) * 20 >= FP_MIN_MATCH_MS
                && credited * 5 >= 2 * (1 + (last - first) / 2)) {
            return true;
        }
    }
    return false;
}

fp_status fp_database_add(fp_database *database, const char *id, size_t id_len,
    const unsigned char *pcm, size_t size, const unsigned char *metadata, size_t metadata_len)
{
    if (database->sealed) {
        return FP_STATE;
    }
    if (!id || id_len > FP_MAX_ID || !fp_token((const unsigned char *) id, id_len)
            || !pcm || size % 2 || size < 2 * FP_MIN_REFERENCE || size > 2 * FP_MAX_REFERENCE
            || metadata_len > FP_MAX_METADATA || (metadata_len && !metadata)
            || !fp_metadata_valid(metadata, metadata_len)) {
        return FP_INVALID;
    }
    if (fp_duplicate(database, id, id_len)) {
        return FP_DUPLICATE;
    }
    if (database->count == FP_MAX_SIGNATURES
            || metadata_len > FP_MAX_TOTAL_METADATA - database->metadata_bytes
            || database->posting_count == FP_MAX_POSTINGS) {
        return FP_LIMIT;
    }

    unsigned windows = 1 + ((unsigned) (size / 2) - FP_WINDOW) / FP_HOP;
    unsigned max_posts = (windows - FP_LOOKAHEAD) * FP_HASHES_PER_ANCHOR;
    fp_posting *posts = malloc(max_posts * sizeof(*posts));
    if (!posts) {
        return FP_NOMEM;
    }
    fp_extractor extractor = {0};
    unsigned cursor = 0, count = 0;
    for (unsigned frame = 0; frame < windows; ++frame) {
        while (extractor.filled < FP_WINDOW) {
            extractor.samples[extractor.filled++] = (int16_t) psampler_pcm16_read(pcm + cursor);
            cursor += 2;
        }
        uint32_t hashes[FP_HASHES_PER_ANCHOR];
        unsigned generated = fp_extract_window(&extractor, &database->plan, hashes);
        for (unsigned i = 0; i < generated; ++i) {
            posts[count++] = (fp_posting) { hashes[i], (uint16_t) database->count,
                (uint16_t) (frame - FP_LOOKAHEAD) };
        }
    }

    fp_status status = FP_OK;
    fp_reference *ref = NULL;
    if (count > FP_MAX_POSTINGS - database->posting_count) {
        status = FP_LIMIT;
    } else if (!fp_reference_informative(posts, count)) {
        status = FP_UNINFORMATIVE;
    } else {
        ref = fp_reference_create(id, id_len, windows, metadata, metadata_len);
        if (!ref) {
            status = FP_NOMEM;
        }
    }
    if (status == FP_OK) {
        unsigned required = database->posting_count + count;
        if (required > database->posting_capacity) {
            unsigned capacity = database->posting_capacity ? 2 * database->posting_capacity : 1024;
            if (capacity < required) {
                capacity = required;
            }
            if (capacity > FP_MAX_POSTINGS) {
                capacity = FP_MAX_POSTINGS;
            }
            fp_posting *resized = realloc(database->postings, capacity * sizeof(*resized));
            if (!resized) {
                status = FP_NOMEM;
            } else {
                database->postings = resized;
                database->posting_capacity = capacity;
            }
        }
    }
    if (status == FP_OK) {
        memcpy(database->postings + database->posting_count, posts, count * sizeof(*posts));
        database->posting_count += count;
        fp_reference_append(database, ref);
    } else {
        free(ref);
    }
    free(posts);
    return status;
}

static int fp_posting_compare(const void *left, const void *right)
{
    const fp_posting *a = left, *b = right;
    if (a->hash != b->hash) {
        return a->hash < b->hash ? -1 : 1;
    }
    if (a->signature != b->signature) {
        return (int) a->signature - (int) b->signature;
    }
    return (int) a->frame - (int) b->frame;
}

static fp_status fp_database_index(fp_database *database, bool sorted)
{
    if (!database->posting_count) {
        database->sealed = true;
        return FP_OK;
    }
    /* For large banks, a finer directory shortens each posting search.
     * Both directory sizes address the same sorted array and common markers. */
    database->index_shift = database->posting_count >= (1u << 19) ? FP_LARGE_INDEX_SHIFT : FP_INDEX_SHIFT;
    unsigned buckets = 1u << (FP_HASH_BITS - database->index_shift);
    uint32_t *offsets = malloc((buckets + 1) * sizeof(*offsets));
    if (!offsets) {
        return FP_NOMEM;
    }
    if (!sorted) {
        qsort(database->postings, database->posting_count, sizeof(*database->postings), fp_posting_compare);
        /* A failed shrink leaves the reservation intact. */
        fp_posting *compact = realloc(database->postings, database->posting_count * sizeof(*compact));
        if (compact) {
            database->postings = compact;
            database->posting_capacity = database->posting_count;
        }
    }
    unsigned position = 0;
    for (unsigned bucket = 0; bucket < buckets; ++bucket) {
        offsets[bucket] = position;
        while (position < database->posting_count
                && (database->postings[position].hash >> database->index_shift) == bucket) {
            unsigned start = position, signatures = 0, previous = FP_MAX_SIGNATURES;
            uint32_t hash = database->postings[start].hash;
            do {
                unsigned current = database->postings[position++].signature;
                signatures += current != previous;
                previous = current;
            } while (position < database->posting_count && database->postings[position].hash == hash);
            if (position - start > FP_MAX_POSTINGS_PER_HASH || signatures > FP_MAX_SIGNATURES_PER_HASH) {
                database->postings[start].hash |= FP_COMMON_FLAG;
                ++database->common_hashes;
            } else {
                /* Cache the list length in spare bits on its first posting.
                 * The writer strips in-memory index fields from disk records. */
                database->postings[start].hash |= (uint32_t) (position - start) << FP_HASH_BITS;
                ++database->indexed_hashes;
            }
        }
    }
    offsets[buckets] = position;
    database->offsets = offsets;
    database->sealed = true;
    return FP_OK;
}

fp_status fp_database_seal(fp_database *database)
{
    return database->sealed ? FP_OK : fp_database_index(database, false);
}

fp_database_stats fp_database_get_stats(const fp_database *database)
{
    return (fp_database_stats) {
        .signatures = database->count,
        .postings = database->posting_count,
        .indexed_hashes = database->indexed_hashes,
        .common_hashes = database->common_hashes,
        .memory_bytes = sizeof(*database) + database->reference_bytes
            + database->posting_capacity * sizeof(*database->postings)
            + (database->offsets ? ((1u << (FP_HASH_BITS - database->index_shift)) + 1) * sizeof(*database->offsets) : 0),
        .metadata_bytes = database->metadata_bytes,
        .sealed = database->sealed
    };
}

const fp_spectral_plan *fp_database_plan(const fp_database *database)
{
    return &database->plan;
}

const fp_posting *fp_database_lookup(const fp_database *database, uint32_t hash,
    unsigned *count, bool *common)
{
    *count = 0;
    *common = false;
    unsigned bucket = hash >> database->index_shift;
    if (!database->offsets || hash >= (1u << FP_HASH_BITS)) {
        return NULL;
    }
    unsigned low = database->offsets[bucket], end = database->offsets[bucket + 1];
    unsigned high = end;
    while (low < high) {
        unsigned middle = low + (high - low) / 2;
        if ((database->postings[middle].hash & FP_HASH_MASK) < hash) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == end || (database->postings[low].hash & FP_HASH_MASK) != hash) {
        return NULL;
    }
    if (database->postings[low].hash & FP_COMMON_FLAG) {
        *common = true;
        return NULL;
    }
    *count = database->postings[low].hash >> FP_HASH_BITS;
    return database->postings + low;
}

const char *fp_database_id(const fp_database *database, unsigned signature)
{
    return database->references[signature]->id;
}

const unsigned char *fp_database_metadata(const fp_database *database, unsigned signature, size_t *length)
{
    const fp_reference *ref = database->references[signature];
    *length = ref->metadata_len;
    return ref->metadata;
}

const char *fp_database_classification(const fp_database *database, unsigned signature, size_t *length)
{
    size_t size, position = 0, key_len, value_len;
    const unsigned char *metadata = fp_database_metadata(database, signature, &size);
    const unsigned char *key, *value;
    while (fp_metadata_next(metadata, size, &position, &key, &key_len, &value, &value_len)) {
        if (key_len == sizeof("classification") - 1 && !memcmp(key, "classification", key_len)) {
            *length = value_len;
            return (const char *) value;
        }
    }
    *length = sizeof("unknown") - 1;
    return "unknown";
}

static const unsigned char *fp_group(const fp_database *database, unsigned signature, size_t *len)
{
    size_t size, position = 0, key_len;
    const unsigned char *metadata = fp_database_metadata(database, signature, &size), *key, *value;
    while (fp_metadata_next(metadata, size, &position, &key, &key_len, &value, len)) {
        if (key_len == 5 && !memcmp(key, "group", 5) && *len) {
            return value;
        }
    }
    return NULL;
}

bool fp_same_group(const fp_database *database, unsigned a, unsigned b)
{
    size_t alen, blen;
    const unsigned char *ag = fp_group(database, a, &alen), *bg = fp_group(database, b, &blen);
    if (!ag || !bg || alen != blen || memcmp(ag, bg, alen)) {
        return false;
    }
    const char *ac = fp_database_classification(database, a, &alen);
    const char *bc = fp_database_classification(database, b, &blen);
    return alen == blen && !memcmp(ac, bc, alen);
}

static uint32_t fp_crc32(uint32_t crc, const unsigned char *data, size_t len)
{
    static const uint32_t nibble[] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
    };
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        crc = (crc >> 4) ^ nibble[crc & 15u];
        crc = (crc >> 4) ^ nibble[crc & 15u];
    }
    return crc;
}

static void fp_header(unsigned char header[FP_HEADER_SIZE], unsigned count,
    unsigned posts, uint32_t references)
{
    memset(header, 0, FP_HEADER_SIZE);
    memcpy(header, "PSDB\r\n\x1a\n", 8);
    fp_write16(header + 8, FP_FORMAT_VERSION);
    fp_write16(header + 10, FP_ALGORITHM_VERSION);
    fp_write32(header + 12, FP_HEADER_SIZE);
    fp_write32(header + 16, FP_RATE);
    fp_write16(header + 20, FP_WINDOW);
    fp_write16(header + 22, FP_HOP);
    fp_write16(header + 24, FP_PEAKS);
    fp_write16(header + 26, FP_LOOKAHEAD);
    fp_write16(header + 28, FP_FREQ_QUANT);
    fp_write16(header + 30, FP_MAX_POSTINGS_PER_HASH);
    fp_write32(header + 32, count);
    fp_write32(header + 36, posts);
    fp_write32(header + 40, references);
    fp_write32(header + 44, posts * FP_DISK_RECORD_SIZE);
    fp_write16(header + 48, FP_MAX_SIGNATURES_PER_HASH);
    fp_write16(header + 50, FP_FIRST_BIN);
    fp_write16(header + 52, FP_LAST_BIN);
    fp_write16(header + 54, FP_PAIR_HOP);
    fp_write16(header + 56, 2); /* peaks per endpoint */
}

static bool fp_read_crc(FILE *file, unsigned char *data, size_t n, uint32_t *crc)
{
    if (fread(data, 1, n, file) != n) {
        return false;
    }
    *crc = fp_crc32(*crc, data, n);
    return true;
}

static bool fp_write_crc(FILE *file, const unsigned char *data, size_t n, uint32_t *crc)
{
    *crc = fp_crc32(*crc, data, n);
    return fwrite(data, 1, n, file) == n;
}

static fp_status fp_read_references(FILE *file, fp_database *database, unsigned count,
    size_t bytes, uint32_t *crc)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned char record[8], id[FP_MAX_ID], metadata[FP_MAX_METADATA];
        if (bytes < sizeof(record) || !fp_read_crc(file, record, sizeof(record), crc)) {
            return FP_FORMAT;
        }
        bytes -= sizeof(record);
        unsigned id_len = fp_read16(record), metadata_len = fp_read16(record + 2);
        unsigned windows = fp_read16(record + 4);
        if (fp_read16(record + 6) || !id_len || id_len > FP_MAX_ID
                || metadata_len > FP_MAX_METADATA || id_len + metadata_len > bytes
                || metadata_len > FP_MAX_TOTAL_METADATA - database->metadata_bytes
                || windows < FP_MIN_REFERENCE_WINDOWS || windows > FP_MAX_REFERENCE_WINDOWS
                || !fp_read_crc(file, id, id_len, crc) || !fp_token(id, id_len)
                || fp_duplicate(database, (const char *) id, id_len)
                || !fp_read_crc(file, metadata, metadata_len, crc)
                || !fp_metadata_valid(metadata, metadata_len)) {
            return FP_FORMAT;
        }
        bytes -= id_len + metadata_len;
        fp_reference *ref = fp_reference_create((const char *) id, id_len, windows, metadata, metadata_len);
        if (!ref) {
            return FP_NOMEM;
        }
        fp_reference_append(database, ref);
    }
    return bytes == 0 ? FP_OK : FP_FORMAT;
}

static fp_status fp_decode_postings(FILE *file, fp_database *database, unsigned count,
    uint32_t *crc, const unsigned *frame_offsets, unsigned char *anchor_counts)
{
    unsigned distinct[FP_MAX_SIGNATURES] = {0};
    uint32_t last_hash[FP_MAX_SIGNATURES] = {0};
    unsigned char data[4096];
    for (unsigned i = 0; i < count;) {
        unsigned batch = count - i;
        if (batch > sizeof(data) / FP_DISK_RECORD_SIZE) {
            batch = sizeof(data) / FP_DISK_RECORD_SIZE;
        }
        if (!fp_read_crc(file, data, batch * FP_DISK_RECORD_SIZE, crc)) {
            return FP_FORMAT;
        }
        for (unsigned j = 0; j < batch; ++j, ++i) {
            const unsigned char *record = data + j * FP_DISK_RECORD_SIZE;
            fp_posting posting = {
                fp_read32(record), fp_read16(record + 4), fp_read16(record + 6)
            };
            unsigned signature = posting.signature;
            if (!fp_hash_valid(posting.hash) || signature >= database->count
                    || (unsigned) posting.frame + FP_LOOKAHEAD >= database->references[signature]->windows
                    || (i && fp_posting_compare(database->postings + i - 1, &posting) >= 0)) {
                return FP_FORMAT;
            }
            unsigned char *at = &anchor_counts[frame_offsets[signature] + posting.frame];
            if (++*at > FP_HASHES_PER_ANCHOR) {
                return FP_FORMAT;
            }
            if (last_hash[signature] != posting.hash) {
                last_hash[signature] = posting.hash;
                ++distinct[signature];
            }
            database->postings[i] = posting;
        }
    }
    for (unsigned i = 0; i < database->count; ++i) {
        unsigned positions = 0, first = 0, last = 0, last_seen = 0;
        for (unsigned frame = frame_offsets[i]; frame < frame_offsets[i + 1]; ++frame) {
            if (!anchor_counts[frame]) {
                continue;
            }
            last_seen = frame;
            if (!positions || frame >= last + 2) {
                if (!positions) {
                    first = frame;
                }
                ++positions;
                last = frame;
            }
        }
        if (distinct[i] < FP_MIN_EVIDENCE || positions < FP_MIN_EVIDENCE
                || (last_seen - first + 1) * 20 < FP_MIN_MATCH_MS) {
            return FP_FORMAT;
        }
    }
    database->posting_count = count;
    return FP_OK;
}

static fp_status fp_read_postings(FILE *file, fp_database *database, unsigned count, uint32_t *crc)
{
    if (!count) {
        return FP_OK;
    }
    unsigned frame_offsets[FP_MAX_SIGNATURES + 1] = {0};
    for (unsigned i = 0; i < database->count; ++i) {
        frame_offsets[i + 1] = frame_offsets[i] + database->references[i]->windows - FP_LOOKAHEAD;
    }
    unsigned frames = frame_offsets[database->count];
    if (count > frames * FP_HASHES_PER_ANCHOR) {
        return FP_FORMAT;
    }
    unsigned char *anchor_counts = calloc(frames, 1);
    if (!anchor_counts) {
        return FP_NOMEM;
    }
    database->postings = malloc(count * sizeof(*database->postings));
    if (!database->postings) {
        free(anchor_counts);
        return FP_NOMEM;
    }
    database->posting_capacity = count;
    fp_status status = fp_decode_postings(file, database, count, crc, frame_offsets, anchor_counts);
    free(anchor_counts);
    return status;
}

fp_status fp_database_read(FILE *file, size_t length, fp_database **out)
{
    *out = NULL;
    unsigned char header[FP_HEADER_SIZE], expected[FP_HEADER_SIZE], checksum[4];
    uint32_t crc = UINT32_MAX;
    if (length < FP_HEADER_SIZE + sizeof(checksum) || length > FP_MAX_FILE_BYTES
            || !fp_read_crc(file, header, sizeof(header), &crc)) {
        return FP_FORMAT;
    }

    uint32_t count = fp_read32(header + 32), posts = fp_read32(header + 36);
    uint32_t references = fp_read32(header + 40);
    if (count > FP_MAX_SIGNATURES || posts > FP_MAX_POSTINGS || posts < count * FP_MIN_EVIDENCE
            || (!count && posts)
            || references < count * 9
            || references > count * (8 + FP_MAX_ID) + FP_MAX_TOTAL_METADATA
            || references > count * (8 + FP_MAX_ID + FP_MAX_METADATA)
            || posts > count * (FP_MAX_REFERENCE_WINDOWS - FP_LOOKAHEAD) * FP_HASHES_PER_ANCHOR
            || FP_HEADER_SIZE + references + posts * FP_DISK_RECORD_SIZE + sizeof(checksum) != length) {
        return FP_FORMAT;
    }
    fp_header(expected, count, posts, references);
    if (memcmp(expected, header, sizeof(header))) {
        return FP_FORMAT;
    }

    /* Verify the bounded payload before allocating the reference and posting
     * arrays. Recheck while parsing in case another writer changes this inode. */
    fpos_t payload;
    uint32_t payload_crc = crc;
    unsigned char block[4096];
    size_t remaining = references + posts * FP_DISK_RECORD_SIZE;
    if (fgetpos(file, &payload) != 0) {
        return FP_IO;
    }
    while (remaining) {
        size_t batch = remaining < sizeof(block) ? remaining : sizeof(block);
        if (!fp_read_crc(file, block, batch, &payload_crc)) {
            return FP_FORMAT;
        }
        remaining -= batch;
    }
    if (fread(checksum, 1, sizeof(checksum), file) != sizeof(checksum)
            || fp_read32(checksum) != (payload_crc ^ UINT32_MAX) || fgetc(file) != EOF || ferror(file)) {
        return FP_FORMAT;
    }
    if (fsetpos(file, &payload) != 0) {
        return FP_IO;
    }

    fp_database *database = fp_database_create();
    if (!database) {
        return FP_NOMEM;
    }
    fp_status status = fp_read_references(file, database, count, references, &crc);
    if (status == FP_OK) {
        status = fp_read_postings(file, database, posts, &crc);
    }
    if (status == FP_OK && (fread(checksum, 1, sizeof(checksum), file) != sizeof(checksum)
            || fp_read32(checksum) != (crc ^ UINT32_MAX) || fgetc(file) != EOF || ferror(file))) {
        status = FP_FORMAT;
    }
    if (status == FP_OK) {
        status = fp_database_index(database, true);
    }
    if (status == FP_OK) {
        *out = database;
    } else {
        fp_database_destroy(database);
    }
    return status;
}

fp_status fp_database_load(const char *path, fp_database **out)
{
    *out = NULL;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return FP_IO;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return FP_IO;
    }
    if (info.st_size < 0 || (uintmax_t) info.st_size > FP_MAX_FILE_BYTES) {
        close(fd);
        return FP_FORMAT;
    }
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return FP_IO;
    }
    fp_status status = fp_database_read(file, (size_t) info.st_size, out);
    fclose(file);
    return status;
}

static bool fp_write_database(FILE *file, const fp_database *database)
{
    uint32_t references = 0;
    for (unsigned i = 0; i < database->count; ++i) {
        const fp_reference *ref = database->references[i];
        references += 8u + ref->id_len + ref->metadata_len;
    }

    unsigned char header[FP_HEADER_SIZE], data[4096];
    uint32_t crc = UINT32_MAX;
    fp_header(header, database->count, database->posting_count, references);
    if (!fp_write_crc(file, header, sizeof(header), &crc)) {
        return false;
    }
    for (unsigned i = 0; i < database->count; ++i) {
        const fp_reference *ref = database->references[i];
        fp_write16(data, ref->id_len);
        fp_write16(data + 2, ref->metadata_len);
        fp_write16(data + 4, ref->windows);
        fp_write16(data + 6, 0);
        if (!fp_write_crc(file, data, 8, &crc)
                || !fp_write_crc(file, (const unsigned char *) ref->id, ref->id_len, &crc)
                || !fp_write_crc(file, ref->metadata, ref->metadata_len, &crc)) {
            return false;
        }
    }

    for (unsigned i = 0; i < database->posting_count;) {
        unsigned batch = database->posting_count - i;
        if (batch > sizeof(data) / FP_DISK_RECORD_SIZE) {
            batch = sizeof(data) / FP_DISK_RECORD_SIZE;
        }
        for (unsigned j = 0; j < batch; ++j, ++i) {
            const fp_posting *entry = &database->postings[i];
            unsigned char *record = data + j * FP_DISK_RECORD_SIZE;
            fp_write32(record, entry->hash & FP_HASH_MASK);
            fp_write16(record + 4, entry->signature);
            fp_write16(record + 6, entry->frame);
        }
        if (!fp_write_crc(file, data, batch * FP_DISK_RECORD_SIZE, &crc)) {
            return false;
        }
    }
    fp_write32(data, crc ^ UINT32_MAX);
    return fwrite(data, 1, 4, file) == 4;
}

fp_status fp_database_save(const fp_database *database, const char *path)
{
    if (!database->sealed) {
        return FP_STATE;
    }
    static const char suffix[] = ".psdb-XXXXXX";
    const char *slash = strrchr(path, '/');
    size_t directory = slash ? (size_t) (slash - path) + 1 : 0;
    if (directory > SIZE_MAX - sizeof(suffix)) {
        return FP_INVALID;
    }
    char *temporary = malloc(directory + sizeof(suffix));
    if (!temporary) {
        return FP_NOMEM;
    }
    memcpy(temporary, path, directory);
    memcpy(temporary + directory, suffix, sizeof(suffix));

    int fd = mkstemp(temporary);
    if (fd < 0) {
        free(temporary);
        return FP_IO;
    }
    FILE *file = fdopen(fd, "wb");
    bool ready = false;
    if (file) {
        ready = fp_write_database(file, database) && fflush(file) == 0 && fsync(fd) == 0;
        if (fclose(file) != 0) {
            ready = false;
        }
    } else {
        close(fd);
    }
    bool saved = ready && rename(temporary, path) == 0;
    if (!saved) {
        unlink(temporary);
    }
    free(temporary);
    return saved ? FP_OK : FP_IO;
}

const char *fp_status_message(fp_status status)
{
    switch (status) {
        case FP_OK: return "Success";
        case FP_INVALID: return "Invalid fingerprint ID, PCM, metadata or path";
        case FP_DUPLICATE: return "Duplicate fingerprint ID";
        case FP_UNINFORMATIVE: return "Reference has insufficient independent spectral landmarks";
        case FP_LIMIT: return "Fingerprint database limit exceeded";
        case FP_STATE: return "Invalid operation for the current fingerprint database state";
        case FP_NOMEM: return "Unable to allocate fingerprint database memory";
        case FP_IO: return "Unable to read or atomically save the fingerprint database";
        case FP_FORMAT: return "Invalid or incompatible PSDB file";
    }
    return "Fingerprint database error";
}

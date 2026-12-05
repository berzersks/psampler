#ifndef PSAMPLER_FINGERPRINT_DATABASE_H
#define PSAMPLER_FINGERPRINT_DATABASE_H

#include "acoustic_fingerprint.h"
#include <stdio.h>

#define FP_FORMAT_VERSION 1u
#define FP_ALGORITHM_VERSION 2u
#define FP_MAX_SIGNATURES 4096u
#define FP_MAX_POSTINGS 4000000u
#define FP_MAX_ID 128u
#define FP_MAX_METADATA 4096u
#define FP_MAX_METADATA_ENTRIES 32u
#define FP_MAX_METADATA_KEY 64u
#define FP_MAX_METADATA_VALUE 1024u
#define FP_MAX_TOTAL_METADATA (4u * 1024u * 1024u)
#define FP_MAX_FILE_BYTES (40u * 1024u * 1024u)
#define FP_MAX_POSTINGS_PER_HASH 24u
#define FP_MAX_SIGNATURES_PER_HASH 12u

typedef enum {
    FP_OK, FP_INVALID, FP_DUPLICATE, FP_UNINFORMATIVE, FP_LIMIT, FP_STATE,
    FP_NOMEM, FP_IO, FP_FORMAT
} fp_status;

typedef struct {
    uint32_t hash;
    uint16_t signature, frame;
} fp_posting;

typedef struct {
    unsigned signatures, postings, indexed_hashes, common_hashes;
    size_t memory_bytes, metadata_bytes;
    bool sealed;
} fp_database_stats;

fp_database *fp_database_create(void);
void fp_database_destroy(fp_database *database);
fp_status fp_database_add(fp_database *database, const char *id, size_t id_len,
    const unsigned char *pcm, size_t size, const unsigned char *metadata, size_t metadata_len);
fp_status fp_database_seal(fp_database *database);
fp_database_stats fp_database_get_stats(const fp_database *database);

const fp_spectral_plan *fp_database_plan(const fp_database *database);
const fp_posting *fp_database_lookup(const fp_database *database, uint32_t hash,
    unsigned *count, bool *common);
bool fp_same_group(const fp_database *database, unsigned a, unsigned b);
const char *fp_database_id(const fp_database *database, unsigned signature);
const unsigned char *fp_database_metadata(const fp_database *database, unsigned signature,
    size_t *length);
const char *fp_database_classification(const fp_database *database, unsigned signature,
    size_t *length);

/* Metadata records are u8 key length, u16 LE value length, then raw bytes. */
bool fp_metadata_next(const unsigned char *metadata, size_t length, size_t *position,
    const unsigned char **key, size_t *key_len, const unsigned char **value, size_t *value_len);

/* Read from current position of a seekable stream. On failure *out is NULL. */
fp_status fp_database_read(FILE *file, size_t length, fp_database **out);
fp_status fp_database_load(const char *path, fp_database **out);
fp_status fp_database_save(const fp_database *database, const char *path);
const char *fp_status_message(fp_status status);

#endif

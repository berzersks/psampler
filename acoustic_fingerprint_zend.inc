/* Included by psampler.c. Native operations below never call Zend or user code. */
#include "fingerprint_database.h"
#include "psampler_native.h"
#include "main/fopen_wrappers.h"
#include "ext/spl/spl_exceptions.h"
#include <stdlib.h>

typedef struct {
    fp_database *database;
    zend_object std;
} fp_database_object;

typedef struct {
    fp_detector *detector;
    zval database;
    zend_object std;
} fp_detector_object;

static zend_class_entry *fp_database_ce, *fp_detector_ce;
static zend_object_handlers fp_database_handlers, fp_detector_handlers;

static fp_database_object *fp_database_from(zend_object *object)
{
    return (fp_database_object *) ((char *) object - XtOffsetOf(fp_database_object, std));
}

static fp_detector_object *fp_detector_from(zend_object *object)
{
    return (fp_detector_object *) ((char *) object - XtOffsetOf(fp_detector_object, std));
}

static zend_object *fp_database_create_object(zend_class_entry *ce)
{
    fp_database_object *object = zend_object_alloc(sizeof(*object), ce);
    object->database = NULL;
    zend_object_std_init(&object->std, ce);
    object_properties_init(&object->std, ce);
    object->std.handlers = &fp_database_handlers;
    return &object->std;
}

static zend_object *fp_detector_create_object(zend_class_entry *ce)
{
    fp_detector_object *object = zend_object_alloc(sizeof(*object), ce);
    object->detector = NULL;
    ZVAL_UNDEF(&object->database);
    zend_object_std_init(&object->std, ce);
    object_properties_init(&object->std, ce);
    object->std.handlers = &fp_detector_handlers;
    return &object->std;
}

static void fp_database_free_object(zend_object *object)
{
    fp_database_destroy(fp_database_from(object)->database);
    zend_object_std_dtor(object);
}

static void fp_detector_free_object(zend_object *object)
{
    fp_detector_object *wrapper = fp_detector_from(object);
    if (wrapper->detector) {
        efree(wrapper->detector);
    }
    if (!Z_ISUNDEF(wrapper->database)) {
        zval_ptr_dtor(&wrapper->database);
    }
    zend_object_std_dtor(object);
}

static HashTable *fp_detector_gc(zend_object *object, zval **table, int *count)
{
    fp_detector_object *wrapper = fp_detector_from(object);
    *table = &wrapper->database;
    *count = Z_ISUNDEF(wrapper->database) ? 0 : 1;
    return zend_std_get_properties(object);
}

static fp_database *fp_database_require(zval *value)
{
    fp_database *database = fp_database_from(Z_OBJ_P(value))->database;
    if (!database) {
        zend_throw_error(NULL, "Uninitialized AcousticFingerprintDatabase");
    }
    return database;
}

static fp_detector *fp_detector_require(zval *value)
{
    fp_detector *detector = fp_detector_from(Z_OBJ_P(value))->detector;
    if (!detector) {
        zend_throw_error(NULL, "Uninitialized AcousticFingerprintDetector");
    }
    return detector;
}

static void fp_throw_status(fp_status status)
{
    if (status == FP_INVALID || status == FP_DUPLICATE || status == FP_UNINFORMATIVE) {
        zend_value_error("%s", fp_status_message(status));
    } else {
        zend_throw_exception(spl_ce_RuntimeException, fp_status_message(status), 0);
    }
}

PHP_METHOD(AcousticFingerprintDatabase, __construct)
{
    HashTable *options = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_ARRAY_HT(options)
    ZEND_PARSE_PARAMETERS_END();

    fp_database_object *object = fp_database_from(Z_OBJ_P(getThis()));
    if (object->database) {
        zend_throw_error(NULL, "AcousticFingerprintDatabase is already initialized");
        RETURN_THROWS();
    }
    if (options && zend_hash_num_elements(options)) {
        zend_value_error("AcousticFingerprintDatabase V1 has no configurable options");
        RETURN_THROWS();
    }
    object->database = fp_database_create();
    if (!object->database) {
        fp_throw_status(FP_NOMEM);
        RETURN_THROWS();
    }
}

static bool fp_pack_metadata(HashTable *metadata, unsigned char *encoded, size_t *size)
{
    *size = 0;
    if (!metadata) {
        return true;
    }
    if (zend_hash_num_elements(metadata) > FP_MAX_METADATA_ENTRIES) {
        zend_value_error("Too many fingerprint metadata entries");
        return false;
    }

    zend_string *key;
    zval *value;
    ZEND_HASH_FOREACH_STR_KEY_VAL(metadata, key, value) {
        ZVAL_DEREF(value);
        if (!key || !ZSTR_LEN(key) || ZSTR_LEN(key) > FP_MAX_METADATA_KEY
                || Z_TYPE_P(value) != IS_STRING || Z_STRLEN_P(value) > FP_MAX_METADATA_VALUE) {
            zend_value_error("Fingerprint metadata requires string keys and bounded string values");
            return false;
        }
        size_t key_len = ZSTR_LEN(key), value_len = Z_STRLEN_P(value);
        size_t length = 3 + key_len + value_len;
        if (length > FP_MAX_METADATA - *size) {
            zend_value_error("Fingerprint metadata exceeds 4096 bytes");
            return false;
        }
        unsigned char *record = encoded + *size;
        record[0] = (unsigned char) key_len;
        record[1] = (unsigned char) value_len;
        record[2] = (unsigned char) (value_len >> 8);
        memcpy(record + 3, ZSTR_VAL(key), key_len);
        memcpy(record + 3 + key_len, Z_STRVAL_P(value), value_len);
        *size += length;
    } ZEND_HASH_FOREACH_END();
    return true;
}

PHP_METHOD(AcousticFingerprintDatabase, add)
{
    zend_string *id, *pcm;
    HashTable *metadata = NULL;
    ZEND_PARSE_PARAMETERS_START(2, 3)
        Z_PARAM_STR(id)
        Z_PARAM_STR(pcm)
        Z_PARAM_OPTIONAL
        Z_PARAM_ARRAY_HT(metadata)
    ZEND_PARSE_PARAMETERS_END();

    fp_database *database = fp_database_require(getThis());
    unsigned char encoded[FP_MAX_METADATA];
    size_t size;
    if (!database || !fp_pack_metadata(metadata, encoded, &size)) {
        RETURN_THROWS();
    }
    fp_status status = fp_database_add(database, ZSTR_VAL(id), ZSTR_LEN(id),
        (const unsigned char *) ZSTR_VAL(pcm), ZSTR_LEN(pcm), encoded, size);
    if (status != FP_OK) {
        fp_throw_status(status);
        RETURN_THROWS();
    }
}

PHP_METHOD(AcousticFingerprintDatabase, seal)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_database *database = fp_database_require(getThis());
    if (!database) {
        RETURN_THROWS();
    }
    fp_status status = fp_database_seal(database);
    if (status != FP_OK) {
        fp_throw_status(status);
        RETURN_THROWS();
    }
}

static bool fp_local_path(zend_string *path, char resolved[MAXPATHLEN])
{
    size_t length = ZSTR_LEN(path);
    const char *value = ZSTR_VAL(path);
    char cwd[MAXPATHLEN];
    const char *base = NULL;
    if (!length || length >= MAXPATHLEN || value[length - 1] == '/' || strstr(value, "://")) {
        zend_value_error("Expected a local PSDB file path");
        return false;
    }
    if (value[0] != '/') {
        base = VCWD_GETCWD(cwd, sizeof(cwd));
        if (!base) {
            zend_throw_exception(spl_ce_RuntimeException, "Unable to resolve the PSDB working directory", 0);
            return false;
        }
    }
    if (!expand_filepath_ex(value, resolved, base, base ? strlen(base) : 0) || resolved[0] != '/') {
        zend_value_error("Expected a local PSDB file path");
        return false;
    }
    if (php_check_open_basedir_ex(resolved, 0)) {
        zend_throw_exception(spl_ce_RuntimeException, "PSDB path is outside open_basedir", 0);
        return false;
    }
    return true;
}

PHP_METHOD(AcousticFingerprintDatabase, save)
{
    zend_string *path;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_PATH_STR(path)
    ZEND_PARSE_PARAMETERS_END();

    fp_database *database = fp_database_require(getThis());
    char resolved[MAXPATHLEN];
    if (!database || !fp_local_path(path, resolved)) {
        RETURN_THROWS();
    }
    /* The exclusive temporary file is a sibling. Its parent must also be
     * permitted if open_basedir was configured as narrowly as a single file. */
    if (PG(open_basedir) && *PG(open_basedir)) {
        char parent[MAXPATHLEN];
        const char *slash = strrchr(resolved, '/');
        if (!slash) {
            zend_value_error("Expected an absolute local PSDB file path");
            RETURN_THROWS();
        }
        size_t length = slash == resolved ? 1 : (size_t) (slash - resolved);
        memcpy(parent, resolved, length);
        parent[length] = '\0';
        if (php_check_open_basedir_ex(parent, 0)) {
            zend_throw_exception(spl_ce_RuntimeException, "PSDB directory is outside open_basedir", 0);
            RETURN_THROWS();
        }
    }
    fp_status status = fp_database_save(database, resolved);
    if (status != FP_OK) {
        fp_throw_status(status);
        RETURN_THROWS();
    }
}

PHP_METHOD(AcousticFingerprintDatabase, load)
{
    zend_string *path;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_PATH_STR(path)
    ZEND_PARSE_PARAMETERS_END();

    char resolved[MAXPATHLEN];
    if (!fp_local_path(path, resolved)) {
        RETURN_THROWS();
    }
    /* Create an owning shell before native allocation so a Zend bailout cannot
     * strand a loaded database between native return and object allocation. */
    object_init_ex(return_value, fp_database_ce);
    fp_database_object *object = fp_database_from(Z_OBJ_P(return_value));
    fp_status status = fp_database_load(resolved, &object->database);
    if (status != FP_OK) {
        zval_ptr_dtor(return_value);
        ZVAL_UNDEF(return_value);
        fp_throw_status(status);
        RETURN_THROWS();
    }
}

PHP_METHOD(AcousticFingerprintDatabase, count)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_database *database = fp_database_require(getThis());
    if (!database) {
        RETURN_THROWS();
    }
    RETURN_LONG(fp_database_get_stats(database).signatures);
}

PHP_METHOD(AcousticFingerprintDatabase, stats)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_database *database = fp_database_require(getThis());
    if (!database) {
        RETURN_THROWS();
    }
    fp_database_stats stats = fp_database_get_stats(database);
    array_init(return_value);
    add_assoc_bool(return_value, "sealed", stats.sealed);
    add_assoc_long(return_value, "signatures", stats.signatures);
    add_assoc_long(return_value, "postings", stats.postings);
    add_assoc_long(return_value, "indexed_hashes", stats.indexed_hashes);
    add_assoc_long(return_value, "common_hashes", stats.common_hashes);
    add_assoc_long(return_value, "metadata_bytes", (zend_long) stats.metadata_bytes);
    add_assoc_long(return_value, "memory_bytes", (zend_long) stats.memory_bytes);
    add_assoc_long(return_value, "format_version", FP_FORMAT_VERSION);
    add_assoc_long(return_value, "algorithm_version", FP_ALGORITHM_VERSION);
}

static bool fp_parse_options(HashTable *values, fp_options *options)
{
    fp_default_options(options);
    if (!values) {
        return true;
    }
    zend_string *key;
    zval *value;
    ZEND_HASH_FOREACH_STR_KEY_VAL(values, key, value) {
        ZVAL_DEREF(value);
        uint32_t *target = NULL, minimum = 1, maximum = FP_MAX_PHASE_MS;
        if (key && zend_string_equals_literal(key, "max_pre_answer_ms")) {
            target = &options->max_pre_answer_ms;
        } else if (key && zend_string_equals_literal(key, "max_post_answer_ms")) {
            target = &options->max_post_answer_ms;
        } else if (key && zend_string_equals_literal(key, "min_match_ms")) {
            target = &options->min_match_ms;
            minimum = FP_MIN_MATCH_MS;
            maximum = FP_MAX_MATCH_MS;
        } else if (key && zend_string_equals_literal(key, "min_match_score")) {
            double score = Z_TYPE_P(value) == IS_DOUBLE ? Z_DVAL_P(value)
                : Z_TYPE_P(value) == IS_LONG ? (double) Z_LVAL_P(value) : 0;
            if (!(score > 0 && score <= 1)) {
                zend_value_error("min_match_score must be a number in (0, 1]");
                return false;
            }
            options->min_match_score = score;
        } else {
            zend_value_error("Unknown AcousticFingerprintDetector option");
            return false;
        }
        if (target) {
            if (Z_TYPE_P(value) != IS_LONG || Z_LVAL_P(value) < (zend_long) minimum || Z_LVAL_P(value) > (zend_long) maximum) {
                zend_value_error("Fingerprint option %s must be an integer between %u and %u",
                    ZSTR_VAL(key), minimum, maximum);
                return false;
            }
            *target = (uint32_t) Z_LVAL_P(value);
        }
    } ZEND_HASH_FOREACH_END();
    return true;
}

PHP_METHOD(AcousticFingerprintDetector, __construct)
{
    zval *database;
    zend_long rate = FP_RATE, frame_ms = 20;
    HashTable *values = NULL;
    ZEND_PARSE_PARAMETERS_START(1, 4)
        Z_PARAM_OBJECT_OF_CLASS(database, fp_database_ce)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(rate)
        Z_PARAM_LONG(frame_ms)
        Z_PARAM_ARRAY_HT(values)
    ZEND_PARSE_PARAMETERS_END();

    fp_detector_object *object = fp_detector_from(Z_OBJ_P(getThis()));
    if (object->detector) {
        zend_throw_error(NULL, "AcousticFingerprintDetector is already initialized");
        RETURN_THROWS();
    }
    fp_database *native_database = fp_database_require(database);
    if (!native_database) {
        RETURN_THROWS();
    }
    if (!fp_database_get_stats(native_database).sealed) {
        zend_value_error("AcousticFingerprintDetector requires a sealed database");
        RETURN_THROWS();
    }
    if (rate != FP_RATE || (frame_ms != 10 && frame_ms != 20 && frame_ms != 30
            && frame_ms != 40 && frame_ms != 60)) {
        zend_value_error("Expected PCM16LE mono 8000 Hz and a frame duration of 10, 20, 30, 40 or 60 ms");
        RETURN_THROWS();
    }
    fp_options options;
    if (!fp_parse_options(values, &options)) {
        RETURN_THROWS();
    }
    fp_detector *detector = emalloc(fp_detector_size());
    if (!fp_detector_init(detector, native_database, (unsigned) frame_ms, &options)) {
        efree(detector);
        zend_throw_error(NULL, "Invalid fingerprint detector configuration");
        RETURN_THROWS();
    }
    ZVAL_COPY(&object->database, database);
    object->detector = detector;
}

static void fp_match_array(zval *result, const fp_database *database, const fp_match *match)
{
    size_t classification_len;
    const char *classification = fp_database_classification(database, match->signature, &classification_len);
    array_init(result);
    add_assoc_string(result, "event", "fingerprint.matched");
    add_assoc_string(result, "fingerprint_id", fp_database_id(database, match->signature));
    add_assoc_stringl(result, "classification", classification, classification_len);
    add_assoc_double(result, "match_score", match->score);
    add_assoc_long(result, "matched_hashes", match->matched_hashes);
    add_assoc_long(result, "distinct_hashes", match->distinct_hashes);
    add_assoc_long(result, "matched_duration_ms", match->matched_duration_ms);
    add_assoc_long(result, "match_start_ms", match->match_start_ms);
    add_assoc_long(result, "alignment_offset_ms", match->alignment_offset_ms);
    add_assoc_long(result, "elapsed_ms", match->elapsed_ms);
    add_assoc_long(result, "post_answer_ms", match->post_answer_ms);
    add_assoc_string(result, "phase", match->post_answer ? "post_answer" : "pre_answer");
    add_assoc_bool(result, "final", true);
}

static void fp_push_pcm(fp_detector_object *object, const unsigned char *data, size_t size, zval *result)
{
    fp_match match;
    int pushed = fp_detector_push(object->detector, data, size, &match);
    /* From here on, no access to the borrowed PCM pointer. */
    if (pushed < 0) {
        zend_value_error("Fingerprint push accepts at most 240000 bytes");
    } else if (pushed) {
        fp_database *database = fp_database_from(Z_OBJ(object->database))->database;
        fp_match_array(result, database, &match);
    } else {
        ZVAL_NULL(result);
    }
}

PHP_METHOD(AcousticFingerprintDetector, push)
{
    zend_string *pcm;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(pcm)
    ZEND_PARSE_PARAMETERS_END();

    if (!fp_detector_require(getThis())) {
        RETURN_THROWS();
    }
    fp_push_pcm(fp_detector_from(Z_OBJ_P(getThis())),
        (const unsigned char *) ZSTR_VAL(pcm), ZSTR_LEN(pcm), return_value);
}

PHP_METHOD(AcousticFingerprintDetector, pushBuffer)
{
    zval *value;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT(value)
    ZEND_PARSE_PARAMETERS_END();

    if (!zend_string_equals_literal(Z_OBJCE_P(value)->name, "PcmBuffer")) {
        zend_argument_type_error(1, "must be of type PcmBuffer, %s given", ZSTR_VAL(Z_OBJCE_P(value)->name));
        RETURN_THROWS();
    }
    if (!fp_detector_require(getThis())) {
        RETURN_THROWS();
    }
    psampler_pcm_buffer *pcm = psampler_pcm_from_zval(value);
    if (!pcm) {
        zend_throw_error(NULL, "Uninitialized PcmBuffer");
        RETURN_THROWS();
    }
    if (psampler_pcm_sample_rate(pcm) != FP_RATE || psampler_pcm_channels(pcm) != 1) {
        zend_value_error("Expected a PCM16LE mono PcmBuffer at 8000 Hz");
        RETURN_THROWS();
    }
    size_t size = psampler_pcm_size(pcm);
    if (size % 2 || size > FP_MAX_PUSH) {
        zend_value_error("Expected at most 240000 bytes of complete PCM16LE samples");
        RETURN_THROWS();
    }
    fp_push_pcm(fp_detector_from(Z_OBJ_P(getThis())), psampler_pcm_data(pcm), size, return_value);
}

PHP_METHOD(AcousticFingerprintDetector, markAnswered)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_detector *detector = fp_detector_require(getThis());
    if (!detector) {
        RETURN_THROWS();
    }
    fp_detector_answer(detector);
}

PHP_METHOD(AcousticFingerprintDetector, discontinuity)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_detector *detector = fp_detector_require(getThis());
    if (!detector) {
        RETURN_THROWS();
    }
    fp_detector_discontinuity(detector);
}

PHP_METHOD(AcousticFingerprintDetector, reset)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_detector *detector = fp_detector_require(getThis());
    if (!detector) {
        RETURN_THROWS();
    }
    fp_detector_reset(detector);
}

PHP_METHOD(AcousticFingerprintDetector, state)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_detector *detector = fp_detector_require(getThis());
    if (!detector) {
        RETURN_THROWS();
    }
    fp_state state = fp_detector_state(detector);
    const fp_match *match = fp_detector_match(detector);
    array_init(return_value);
    add_assoc_bool(return_value, "answered", state.answered);
    add_assoc_string(return_value, "phase", state.answered ? "post_answer" : "pre_answer");
    add_assoc_string(return_value, "status", state.matched ? "matched"
        : state.exhausted ? "exhausted" : state.ambiguous ? "ambiguous" : "searching");
    add_assoc_long(return_value, "elapsed_ms", (zend_long) (fp_detector_metrics(detector)->samples_processed / 8));
    add_assoc_long(return_value, "pre_answer_ms", state.pre_answer_ms);
    add_assoc_long(return_value, "post_answer_ms", state.post_answer_ms);
    add_assoc_long(return_value, "pending_bytes", state.pending_bytes);
    add_assoc_long(return_value, "window_samples", state.window_samples);
    if (match) {
        add_assoc_long(return_value, "match_start_ms", match->match_start_ms);
        add_assoc_string(return_value, "match_phase", match->post_answer ? "post_answer" : "pre_answer");
    }
}

static void fp_add_counter(zval *array, const char *key, uint64_t value)
{
    add_assoc_long(array, key, value > ZEND_LONG_MAX ? ZEND_LONG_MAX : (zend_long) value);
}

PHP_METHOD(AcousticFingerprintDetector, metrics)
{
    ZEND_PARSE_PARAMETERS_NONE();
    fp_detector *detector = fp_detector_require(getThis());
    if (!detector) {
        RETURN_THROWS();
    }

    const fp_metrics *m = fp_detector_metrics(detector);
    array_init(return_value);
    fp_add_counter(return_value, "frames_processed",
        m->samples_processed / (8u * fp_detector_frame_ms(detector)));
#define FP_ADD_COUNTER(field) fp_add_counter(return_value, #field, m->field)
    FP_ADD_COUNTER(samples_processed);
    FP_ADD_COUNTER(fft_windows_processed);
    FP_ADD_COUNTER(hashes_generated);
    FP_ADD_COUNTER(hashes_discarded);
    static const char *const reasons[FP_SPECTRUM_REASONS] = {
        "valid_spectra", "low_energy", "low_phone_band", "concentrated",
        "too_few_peaks", "peak_spacing", "diffuse"
    };
    for (unsigned i = 0; i < FP_SPECTRUM_REASONS; ++i) {
        fp_add_counter(return_value, reasons[i], m->spectrum[i]);
    }
    FP_ADD_COUNTER(band_anchors);
    FP_ADD_COUNTER(stationary_anchors);
    FP_ADD_COUNTER(unavailable_pairs);
    FP_ADD_COUNTER(common_hash_windows);
    FP_ADD_COUNTER(insufficient_span_windows);
    FP_ADD_COUNTER(insufficient_evidence_windows);
    FP_ADD_COUNTER(insufficient_score_windows);
    FP_ADD_COUNTER(unaligned_windows);
    FP_ADD_COUNTER(index_lookups);
    FP_ADD_COUNTER(candidate_comparisons);
    FP_ADD_COUNTER(active_candidates);
    FP_ADD_COUNTER(peak_active_candidates);
    FP_ADD_COUNTER(matches_found);
    FP_ADD_COUNTER(ambiguous_matches);
    FP_ADD_COUNTER(discontinuities);
    FP_ADD_COUNTER(work_limit_hits);
#undef FP_ADD_COUNTER
    add_assoc_long(return_value, "memory_bytes", (zend_long) fp_detector_size());
    add_assoc_long(return_value, "zend_object_bytes", sizeof(fp_detector_object));
    fp_database *database = fp_database_from(Z_OBJ(fp_detector_from(Z_OBJ_P(getThis()))->database))->database;
    add_assoc_long(return_value, "shared_database_bytes", (zend_long) fp_database_get_stats(database).memory_bytes);
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_fp_database_construct, 0, 0, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_add, 0, 2, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, id, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, metadata, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_void, 0, 0, IS_VOID, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_save, 0, 1, IS_VOID, 0)
    ZEND_ARG_TYPE_INFO(0, path, IS_STRING, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_OBJ_INFO_EX(arginfo_fp_load, 0, 1, AcousticFingerprintDatabase, 0)
    ZEND_ARG_TYPE_INFO(0, path, IS_STRING, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_count, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_array, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_INFO_EX(arginfo_fp_detector_construct, 0, 0, 1)
    ZEND_ARG_OBJ_INFO(0, database, AcousticFingerprintDatabase, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, sampleRate, IS_LONG, 0, "8000")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, frameDurationMs, IS_LONG, 0, "20")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, options, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_push, 0, 1, IS_ARRAY, 1)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fp_push_buffer, 0, 1, IS_ARRAY, 1)
    ZEND_ARG_OBJ_INFO(0, pcm, PcmBuffer, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry fp_database_methods[] = {
    PHP_ME(AcousticFingerprintDatabase, __construct, arginfo_fp_database_construct, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDatabase, add, arginfo_fp_add, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDatabase, seal, arginfo_fp_void, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDatabase, save, arginfo_fp_save, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDatabase, load, arginfo_fp_load, ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
    PHP_ME(AcousticFingerprintDatabase, count, arginfo_fp_count, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDatabase, stats, arginfo_fp_array, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static const zend_function_entry fp_detector_methods[] = {
    PHP_ME(AcousticFingerprintDetector, __construct, arginfo_fp_detector_construct, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, push, arginfo_fp_push, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, pushBuffer, arginfo_fp_push_buffer, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, markAnswered, arginfo_fp_void, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, discontinuity, arginfo_fp_void, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, state, arginfo_fp_array, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, metrics, arginfo_fp_array, ZEND_ACC_PUBLIC)
    PHP_ME(AcousticFingerprintDetector, reset, arginfo_fp_void, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static void fp_register(void)
{
    zend_class_entry ce;
    uint32_t flags = ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE | ZEND_ACC_NO_DYNAMIC_PROPERTIES;

    fp_database_handlers = *zend_get_std_object_handlers();
    fp_database_handlers.offset = XtOffsetOf(fp_database_object, std);
    fp_database_handlers.free_obj = fp_database_free_object;
    fp_database_handlers.clone_obj = NULL;
    INIT_CLASS_ENTRY(ce, "AcousticFingerprintDatabase", fp_database_methods);
    fp_database_ce = zend_register_internal_class(&ce);
    fp_database_ce->ce_flags |= flags;
    fp_database_ce->create_object = fp_database_create_object;

    fp_detector_handlers = *zend_get_std_object_handlers();
    fp_detector_handlers.offset = XtOffsetOf(fp_detector_object, std);
    fp_detector_handlers.free_obj = fp_detector_free_object;
    fp_detector_handlers.clone_obj = NULL;
    fp_detector_handlers.get_gc = fp_detector_gc;
    INIT_CLASS_ENTRY(ce, "AcousticFingerprintDetector", fp_detector_methods);
    fp_detector_ce = zend_register_internal_class(&ce);
    fp_detector_ce->ce_flags |= flags;
    fp_detector_ce->create_object = fp_detector_create_object;
}

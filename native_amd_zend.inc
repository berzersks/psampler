/* PHP adapter for the frozen AMD C ABI. Acoustic policy stays in the archive. */
#include "amd_native.h"
#include "amd_native_batch.h"
#include "amd_native_plc.h"
#include "ext/spl/spl_exceptions.h"

#define PSAMPLER_AMD_FRAME_BYTES (2u * AMD_PACKET_SAMPLES)

typedef struct {
    void *handle;
    zend_object std;
} psampler_amd_object;

static zend_class_entry *psampler_amd_model_ce, *psampler_amd_session_ce, *psampler_amd_batch_ce;
static zend_object_handlers psampler_amd_model_handlers, psampler_amd_session_handlers,
    psampler_amd_batch_handlers;

static psampler_amd_object *psampler_amd_from(zend_object *object)
{
    return (psampler_amd_object *) ((char *) object - XtOffsetOf(psampler_amd_object, std));
}

static void *psampler_amd_handle(zval *value)
{
    void *handle = psampler_amd_from(Z_OBJ_P(value))->handle;
    if (!handle) {
        zend_throw_error(NULL, "%s is not initialized", ZSTR_VAL(Z_OBJCE_P(value)->name));
    }
    return handle;
}

static zend_object *psampler_amd_create(zend_class_entry *ce)
{
    psampler_amd_object *object = zend_object_alloc(sizeof(*object), ce);
    object->handle = NULL;
    zend_object_std_init(&object->std, ce);
    object_properties_init(&object->std, ce);

    if (ce == psampler_amd_model_ce) {
        object->std.handlers = &psampler_amd_model_handlers;
    } else if (ce == psampler_amd_session_ce) {
        object->std.handlers = &psampler_amd_session_handlers;
    } else {
        object->std.handlers = &psampler_amd_batch_handlers;
    }
    return &object->std;
}

static void psampler_amd_model_free(zend_object *object)
{
    amd_model_destroy(psampler_amd_from(object)->handle);
    zend_object_std_dtor(object);
}

static void psampler_amd_session_free(zend_object *object)
{
    amd_session_destroy(psampler_amd_from(object)->handle);
    zend_object_std_dtor(object);
}

static void psampler_amd_batch_free(zend_object *object)
{
    amd_batch_destroy(psampler_amd_from(object)->handle);
    zend_object_std_dtor(object);
}

PHP_METHOD(NativeAmdModel, __construct)
{
    ZEND_PARSE_PARAMETERS_NONE();
    psampler_amd_object *object = psampler_amd_from(Z_OBJ_P(ZEND_THIS));
    if (object->handle) {
        zend_throw_error(NULL, "NativeAmdModel is already initialized");
        RETURN_THROWS();
    }

    amd_model *model = NULL;
    /* These names select read-only entries linked into the executable. */
    if (amd_model_create(".", "model/model.ort", NULL, &model) != AMD_OK) {
        zend_throw_exception(spl_ce_RuntimeException, "Unable to load the approved native AMD assets", 0);
        RETURN_THROWS();
    }
    object->handle = model;
}

PHP_METHOD(NativeAmdSession, __construct)
{
    zval *model_value;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(model_value, psampler_amd_model_ce)
    ZEND_PARSE_PARAMETERS_END();

    psampler_amd_object *object = psampler_amd_from(Z_OBJ_P(ZEND_THIS));
    if (object->handle) {
        zend_throw_error(NULL, "NativeAmdSession is already initialized");
        RETURN_THROWS();
    }
    amd_model *model = psampler_amd_handle(model_value);
    if (!model) {
        RETURN_THROWS();
    }

    amd_session *session = NULL;
    if (amd_session_create(model, &session) != AMD_OK) {
        zend_throw_exception(spl_ce_RuntimeException, "Unable to create a native AMD session", 0);
        RETURN_THROWS();
    }
    object->handle = session;
}

static void psampler_amd_decode_pcm(const unsigned char *data, size_t bytes, int16_t *pcm)
{
    for (size_t i = 0; i < bytes / 2; i++) {
        pcm[i] = (int16_t) psampler_pcm16_read(data + 2 * i);
    }
}

static int psampler_amd_submit_pcm(amd_session *session, const unsigned char *data, bool substituted)
{
    int16_t pcm[AMD_PACKET_SAMPLES];
    psampler_amd_decode_pcm(data, PSAMPLER_AMD_FRAME_BYTES, pcm);
    return amd_session_submit_tagged(session, pcm, substituted ? AMD_PCM_SUBSTITUTED : 0);
}

PHP_METHOD(NativeAmdSession, submit)
{
    zend_string *data;
    bool substituted = false;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_STR(data)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(substituted)
    ZEND_PARSE_PARAMETERS_END();

    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }
    if (ZSTR_LEN(data) != PSAMPLER_AMD_FRAME_BYTES) {
        zend_argument_value_error(1, "must contain exactly 320 bytes of PCM16LE");
        RETURN_THROWS();
    }
    RETURN_LONG(psampler_amd_submit_pcm(session, (const unsigned char *) ZSTR_VAL(data), substituted));
}

PHP_METHOD(NativeAmdSession, submitBuffer)
{
    zval *value;
    bool substituted = false;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_OBJECT(value)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(substituted)
    ZEND_PARSE_PARAMETERS_END();

    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }
    psampler_pcm_buffer *buffer = psampler_pcm_from_zval(value);
    if (!buffer || psampler_pcm_channels(buffer) != 1 ||
        psampler_pcm_sample_rate(buffer) != AMD_SAMPLE_RATE ||
        psampler_pcm_size(buffer) != PSAMPLER_AMD_FRAME_BYTES) {
        zend_argument_value_error(1, "must be an initialized PcmBuffer with one 20 ms frame of mono PCM16LE at 8000 Hz");
        RETURN_THROWS();
    }
    RETURN_LONG(psampler_amd_submit_pcm(session, psampler_pcm_data(buffer), substituted));
}

PHP_METHOD(NativeAmdSession, finish)
{
    zend_string *tail = NULL;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_STR(tail)
    ZEND_PARSE_PARAMETERS_END();

    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }
    size_t bytes = tail ? ZSTR_LEN(tail) : 0;
    if (bytes >= PSAMPLER_AMD_FRAME_BYTES || bytes % 2 != 0) {
        zend_argument_value_error(1, "must contain 0 to 159 complete PCM16LE samples");
        RETURN_THROWS();
    }
    int16_t pcm[AMD_PACKET_SAMPLES];
    if (bytes) {
        psampler_amd_decode_pcm((const unsigned char *) ZSTR_VAL(tail), bytes, pcm);
    }
    RETURN_LONG(amd_session_finish(session, bytes ? pcm : NULL, (unsigned) (bytes / 2)));
}

static bool psampler_amd_budget(zend_long limit, unsigned arg, unsigned *out)
{
    if (limit < 0 || (zend_ulong) limit > UINT_MAX) {
        zend_argument_value_error(arg, "must fit in an unsigned integer");
        return false;
    }
    *out = (unsigned) limit;
    return true;
}

PHP_METHOD(NativeAmdSession, work)
{
    zend_long limit = 8;
    ZEND_PARSE_PARAMETERS_START(0, 1)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(limit)
    ZEND_PARSE_PARAMETERS_END();

    amd_session *session = psampler_amd_handle(ZEND_THIS);
    unsigned budget;
    if (!session || !psampler_amd_budget(limit, 1, &budget)) {
        RETURN_THROWS();
    }
    RETURN_LONG(amd_session_work(session, &budget));
}

PHP_METHOD(NativeAmdSession, snapshot)
{
    ZEND_PARSE_PARAMETERS_NONE();
    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }

    amd_snapshot state;
    if (amd_session_snapshot(session, &state) != AMD_OK) {
        zend_throw_exception(spl_ce_RuntimeException, "Unable to read the native AMD session", 0);
        RETURN_THROWS();
    }
    array_init_size(return_value, 8);
    add_assoc_long(return_value, "samples_received", state.samples_received);
    add_assoc_long(return_value, "packets_processed", state.packets_processed);
    add_assoc_long(return_value, "backlog", state.backlog);
    add_assoc_long(return_value, "rejected", state.rejected);
    add_assoc_long(return_value, "decision_samples", state.decision_samples);
    add_assoc_long(return_value, "label", state.label);
    add_assoc_long(return_value, "reason", state.reason);
    add_assoc_bool(return_value, "complete", state.complete != 0);
}

PHP_METHOD(NativeAmdSession, discontinuity)
{
    ZEND_PARSE_PARAMETERS_NONE();
    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }
    RETURN_LONG(amd_session_discontinuity(session));
}

PHP_METHOD(NativeAmdSession, reset)
{
    ZEND_PARSE_PARAMETERS_NONE();
    amd_session *session = psampler_amd_handle(ZEND_THIS);
    if (!session) {
        RETURN_THROWS();
    }
    RETURN_LONG(amd_session_reset(session));
}

PHP_METHOD(NativeAmdBatch, __construct)
{
    zval *model_value;
    zend_long capacity = AMD_BATCH_MAX_SESSIONS;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_OBJECT_OF_CLASS(model_value, psampler_amd_model_ce)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(capacity)
    ZEND_PARSE_PARAMETERS_END();

    psampler_amd_object *object = psampler_amd_from(Z_OBJ_P(ZEND_THIS));
    if (object->handle) {
        zend_throw_error(NULL, "NativeAmdBatch is already initialized");
        RETURN_THROWS();
    }
    if (capacity < 1 || capacity > AMD_BATCH_MAX_SESSIONS) {
        zend_argument_value_error(2, "must be between 1 and 32");
        RETURN_THROWS();
    }
    amd_model *model = psampler_amd_handle(model_value);
    if (!model) {
        RETURN_THROWS();
    }
    amd_batch *batch = amd_batch_create(model, (unsigned) capacity);
    if (!batch) {
        zend_throw_exception(spl_ce_RuntimeException, "Unable to create a native AMD batch", 0);
        RETURN_THROWS();
    }
    object->handle = batch;
}

PHP_METHOD(NativeAmdBatch, tick)
{
    HashTable *values;
    zend_long limit = 8;
    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_ARRAY_HT(values)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(limit)
    ZEND_PARSE_PARAMETERS_END();

    amd_batch *batch = psampler_amd_handle(ZEND_THIS);
    unsigned budget;
    if (!batch || !psampler_amd_budget(limit, 2, &budget)) {
        RETURN_THROWS();
    }
    if (zend_hash_num_elements(values) > AMD_BATCH_MAX_SESSIONS) {
        zend_argument_value_error(1, "must contain at most 32 sessions");
        RETURN_THROWS();
    }

    amd_session *sessions[AMD_BATCH_MAX_SESSIONS];
    unsigned count = 0;
    zval *value;
    ZEND_HASH_FOREACH_VAL(values, value) {
        ZVAL_DEREF(value);
        if (Z_TYPE_P(value) != IS_OBJECT || Z_OBJCE_P(value) != psampler_amd_session_ce) {
            zend_argument_type_error(1, "must contain only NativeAmdSession objects");
            RETURN_THROWS();
        }
        amd_session *session = psampler_amd_handle(value);
        if (!session) {
            RETURN_THROWS();
        }
        sessions[count++] = session;
    } ZEND_HASH_FOREACH_END();

    RETURN_LONG(amd_batch_tick(batch, sessions, count, &budget));
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_native_amd_model, 0, 0, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_INFO_EX(arginfo_native_amd_session, 0, 0, 1)
    ZEND_ARG_OBJ_INFO(0, model, NativeAmdModel, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_submit, 0, 1, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, substituted, _IS_BOOL, 0, "false")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_submit_buffer, 0, 1, IS_LONG, 0)
    ZEND_ARG_OBJ_INFO(0, pcm, PcmBuffer, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, substituted, _IS_BOOL, 0, "false")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_finish, 0, 0, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, tail, IS_STRING, 0, "\"\"")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_work, 0, 0, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, phoneticBudget, IS_LONG, 0, "8")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_snapshot, 0, 0, IS_ARRAY, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_status, 0, 0, IS_LONG, 0)
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_INFO_EX(arginfo_native_amd_batch, 0, 0, 1)
    ZEND_ARG_OBJ_INFO(0, model, NativeAmdModel, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, capacity, IS_LONG, 0, "32")
ZEND_END_ARG_INFO()
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_native_amd_tick, 0, 1, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, sessions, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, phoneticBudget, IS_LONG, 0, "8")
ZEND_END_ARG_INFO()

static const zend_function_entry psampler_amd_model_methods[] = {
    PHP_ME(NativeAmdModel, __construct, arginfo_native_amd_model, ZEND_ACC_PUBLIC)
    PHP_FE_END
};
static const zend_function_entry psampler_amd_session_methods[] = {
    PHP_ME(NativeAmdSession, __construct, arginfo_native_amd_session, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, submit, arginfo_native_amd_submit, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, submitBuffer, arginfo_native_amd_submit_buffer, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, finish, arginfo_native_amd_finish, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, work, arginfo_native_amd_work, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, snapshot, arginfo_native_amd_snapshot, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, discontinuity, arginfo_native_amd_status, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdSession, reset, arginfo_native_amd_status, ZEND_ACC_PUBLIC)
    PHP_FE_END
};
static const zend_function_entry psampler_amd_batch_methods[] = {
    PHP_ME(NativeAmdBatch, __construct, arginfo_native_amd_batch, ZEND_ACC_PUBLIC)
    PHP_ME(NativeAmdBatch, tick, arginfo_native_amd_tick, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

static void psampler_amd_setup_class(zend_class_entry *entry, zend_object_handlers *handlers,
    zend_object_free_obj_t free_object)
{
    entry->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NOT_SERIALIZABLE | ZEND_ACC_NO_DYNAMIC_PROPERTIES;
    entry->create_object = psampler_amd_create;
    memcpy(handlers, zend_get_std_object_handlers(), sizeof(*handlers));
    handlers->offset = XtOffsetOf(psampler_amd_object, std);
    handlers->free_obj = free_object;
    handlers->clone_obj = NULL;
}

static void psampler_amd_register(void)
{
    zend_class_entry ce;
    INIT_CLASS_ENTRY(ce, "NativeAmdModel", psampler_amd_model_methods);
    psampler_amd_model_ce = zend_register_internal_class(&ce);
    psampler_amd_setup_class(psampler_amd_model_ce, &psampler_amd_model_handlers, psampler_amd_model_free);
    zend_declare_class_constant_string(psampler_amd_model_ce, ZEND_STRL("PROFILE"), "53762aede5c8");
    zend_declare_class_constant_long(psampler_amd_model_ce, ZEND_STRL("ABI_VERSION"), AMD_ABI_VERSION);

    INIT_CLASS_ENTRY(ce, "NativeAmdSession", psampler_amd_session_methods);
    psampler_amd_session_ce = zend_register_internal_class(&ce);
    psampler_amd_setup_class(psampler_amd_session_ce, &psampler_amd_session_handlers, psampler_amd_session_free);

    static const struct { const char *name; zend_long value; } constants[] = {
        { "OK", AMD_OK }, { "BUSY", AMD_BUSY }, { "DONE", AMD_DONE },
        { "INVALID", AMD_INVALID }, { "OVERLOAD", AMD_OVERLOAD }, { "RUNTIME", AMD_RUNTIME },
        { "PENDING", AMD_PENDING }, { "HUMAN", AMD_HUMAN }, { "MACHINE", AMD_MACHINE },
        { "REASON_NONE", AMD_REASON_NONE }, { "REASON_EXPRESSION", AMD_REASON_EXPRESSION },
        { "REASON_PERIODIC_TONE", AMD_REASON_PERIODIC_TONE }, { "REASON_WINDOW_END", AMD_REASON_WINDOW_END },
        { "REASON_DISCONTINUITY", AMD_REASON_DISCONTINUITY }, { "REASON_OVERLOAD", AMD_REASON_OVERLOAD },
        { "REASON_RUNTIME", AMD_REASON_RUNTIME },
        { "SAMPLE_RATE", AMD_SAMPLE_RATE }, { "PACKET_SAMPLES", AMD_PACKET_SAMPLES },
        { "WINDOW_SAMPLES", AMD_WINDOW_SAMPLES },
    };
    for (size_t i = 0; i < sizeof(constants) / sizeof(constants[0]); i++) {
        zend_declare_class_constant_long(psampler_amd_session_ce, constants[i].name,
            strlen(constants[i].name), constants[i].value);
    }

    INIT_CLASS_ENTRY(ce, "NativeAmdBatch", psampler_amd_batch_methods);
    psampler_amd_batch_ce = zend_register_internal_class(&ce);
    psampler_amd_setup_class(psampler_amd_batch_ce, &psampler_amd_batch_handlers, psampler_amd_batch_free);
    zend_declare_class_constant_long(psampler_amd_batch_ce, ZEND_STRL("MAX_SESSIONS"), AMD_BATCH_MAX_SESSIONS);
}

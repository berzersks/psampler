#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "ext/standard/info.h"
#include "Zend/zend_exceptions.h"
#include "php_psampler.h"
#include "monotonic_timerfd.h"
#include "byte_buffer.h"
#include "binary_buffer.h"
#include "swoole_bridge.h"
#include "pcm_analyzer.h"
#include "pcm_buffer.h"
#include "pcm_core.h"
#include "psampler_resample.h"
#include <limits.h>
#include <math.h>
#include <zend_smart_str.h>
#include <string.h>
#ifdef ZTS
#include "TSRM.h"
#endif

#include "acoustic_stream_zend.inc"
#include "acoustic_fingerprint_zend.inc"
#ifdef PSAMPLER_HAVE_NATIVE_AMD
#include "native_amd_zend.inc"
#endif

static zend_class_entry *psampler_ce;
static zend_class_entry *lpcm_ce;
static zend_class_entry *pcm_analyzer_ce;
static zend_object_handlers pcm_analyzer_handlers;

typedef struct {
    pcm_analyzer analyzer;
    zend_object std;
} pcm_analyzer_object;

#define PCM_ANALYZER_OBJ(zv) ((pcm_analyzer_object *)((char *)Z_OBJ_P(zv) - XtOffsetOf(pcm_analyzer_object, std)))

static zend_object *pcm_analyzer_create(zend_class_entry *ce)
{
    pcm_analyzer_object *obj = zend_object_alloc(sizeof(*obj), ce);
    zend_object_std_init(&obj->std, ce);
    object_properties_init(&obj->std, ce);
    obj->std.handlers = &pcm_analyzer_handlers;
    pcm_analyzer_init(&obj->analyzer);
    return &obj->std;
}

static void pcm_analyzer_free(zend_object *object)
{
    pcm_analyzer_object *obj = (pcm_analyzer_object *)((char *)object - XtOffsetOf(pcm_analyzer_object, std));
    zend_object_std_dtor(&obj->std);
}

PHP_METHOD(PCMAnalyzer, __construct)
{
    zend_long rate = 8000, frame_ms = 20;
    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(rate)
        Z_PARAM_LONG(frame_ms)
    ZEND_PARSE_PARAMETERS_END();
    if (rate != 8000 || frame_ms != 20) {
        zend_value_error("PCMAnalyzer currently supports only 8000 Hz and 20 ms frames");
        RETURN_THROWS();
    }
}

static void pcm_add_features(zval *array, const pcm_features *f)
{
    array_init(array);
    add_assoc_string(array, "signal", (char *)pcm_signal_name(f->signal));
    add_assoc_long(array, "active_frames", f->active_frames);
    add_assoc_double(array, "rms_mean_dbfs", f->rms_mean_dbfs);
    add_assoc_double(array, "rms_std_db", f->rms_std_db);
    add_assoc_double(array, "crossing_mean", f->crossing_mean);
    add_assoc_double(array, "crossing_std", f->crossing_std);
    add_assoc_double(array, "crossing_interval_cv", f->crossing_interval_cv);
    add_assoc_double(array, "normalized_difference", f->normalized_difference);
    add_assoc_long(array, "first_active_ms", f->first_active_ms);
    if (f->active_frames) {
        add_assoc_double(array, "dominant_tone_strength", f->dominant_tone_strength);
        add_assoc_double(array, "spectral_variability", f->spectral_variability);
        add_assoc_double(array, "spectral_entropy", f->spectral_entropy);
    }
}

static void pcm_add_ring_pulse(zval *array,const pcm_ring_pulse *p)
{
    array_init(array);
    add_assoc_long(array,"start_ms",p->start_ms);
    add_assoc_long(array,"end_ms",p->end_ms);
    add_assoc_long(array,"duration_ms",p->duration_ms);
    add_assoc_long(array,"tone_frames",p->tone_frames);
}

static void pcm_add_ring(zval *array,const pcm_ring_result *ring,size_t pcm_length)
{
    array_init(array);
    add_assoc_long(array,"duration_ms",ring->duration_ms);
    add_assoc_long(array,"pulse_count",ring->pulse_count);
    add_assoc_long(array,"matched_pulse_count",ring->matched_pulse_count);
    add_assoc_bool(array,"has_ring_pattern",ring->has_pattern);
    add_assoc_bool(array,"has_valid_cadence",ring->has_valid_cadence);
    add_assoc_bool(array,"ring_from_start_to_end",ring->ring_from_start_to_end);
    if(ring->disturbance_at_ms>=0)add_assoc_long(array,"disturbance_at_ms",ring->disturbance_at_ms);
    else add_assoc_null(array,"disturbance_at_ms");
    add_assoc_long(array,"disturbance_duration_ms",ring->disturbance_duration_ms);
    add_assoc_double(array,"confidence",ring->confidence);
    const char *reason=ring->frame_count==0?(pcm_length==0?"pcm_vazio":"pcm_muito_curto"):
        ring->pulse_count==0?"nenhum_pulso_425hz":
        ring->disturbance_at_ms>=0?"ring_perturbado_por_outro_audio":
        !ring->has_valid_cadence?"ring_detectado_cadencia_nao_confirmada":"ring_presente_do_inicio_ao_fim";
    add_assoc_string(array,"reason",(char *)reason);
    zval pulses,matched,periods,frames;
    array_init(&pulses);array_init(&matched);array_init(&periods);array_init(&frames);
    for(int i=0;i<ring->pulse_count;i++){
        zval p;pcm_add_ring_pulse(&p,&ring->pulses[i]);add_next_index_zval(&pulses,&p);
    }
    for(int i=0;i<ring->matched_pulse_count;i++){
        zval p;pcm_add_ring_pulse(&p,&ring->pulses[ring->matched_indexes[i]]);add_next_index_zval(&matched,&p);
        if(i>0)add_next_index_long(&periods,ring->periods_ms[i-1]);
    }
    for(int i=0;i<ring->frame_count;i++){
        const pcm_ring_frame *f=&ring->frames[i];zval frame;array_init(&frame);
        add_assoc_long(&frame,"index",i);add_assoc_long(&frame,"start_ms",i*500);
        add_assoc_long(&frame,"end_ms",(i+1)*500);
        add_assoc_string(&frame,"state",f->state==1?"ring":f->state==0?"silence":"other");
        add_assoc_double(&frame,"rms_dbfs",round(f->rms_dbfs*100.0)/100.0);
        add_assoc_double(&frame,"ac_rms_dbfs",round(f->ac_rms_dbfs*100.0)/100.0);
        add_assoc_double(&frame,"ring_frequency_hz",f->ring_frequency_hz);
        add_assoc_double(&frame,"ring_level_dbfs",round(f->ring_level_dbfs*100.0)/100.0);
        add_assoc_double(&frame,"prominence_db",round(f->prominence_db*100.0)/100.0);
        add_assoc_double(&frame,"tone_purity_db",round(f->tone_purity_db*100.0)/100.0);
        add_next_index_zval(&frames,&frame);
    }
    add_assoc_zval(array,"pulses",&pulses);add_assoc_zval(array,"matched_pulses",&matched);
    add_assoc_zval(array,"periods_ms",&periods);add_assoc_zval(array,"frames",&frames);
}

PHP_METHOD(PCMAnalyzer, analyze)
{
    zend_string *pcm;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(pcm)
    ZEND_PARSE_PARAMETERS_END();
    size_t length = ZSTR_LEN(pcm);
    if (length & 1) {
        zend_value_error("PCM16 input length must be even");
        RETURN_THROWS();
    }
    if (length > 240000) {
        zend_value_error("PCM16 input exceeds the 15-second limit");
        RETURN_THROWS();
    }
    pcm_analyzer_object *obj = PCM_ANALYZER_OBJ(getThis());
    pcm_result result;
    if (pcm_analyzer_run(&obj->analyzer, (const unsigned char *)ZSTR_VAL(pcm), length, &result) != 0) {
        zend_value_error("PCM16 input exceeds the 64-segment limit");
        RETURN_THROWS();
    }
    array_init(return_value);
    add_assoc_long(return_value, "duration_ms", result.duration_ms);
    add_assoc_long(return_value, "active_audio_ms", result.active_audio_ms);
    add_assoc_long(return_value, "silence_ms", result.silence_ms);
    add_assoc_long(return_value, "voice_ms", result.voice_ms);
    add_assoc_long(return_value, "longest_segment_ms", result.longest_segment_ms);
    add_assoc_long(return_value, "segment_count", result.segment_count);
    add_assoc_long(return_value, "first_voice_segment_ms", result.first_voice_segment_ms);
    add_assoc_long(return_value, "pause_count", result.pause_count);
    add_assoc_double(return_value, "mean_pause_ms", result.mean_pause_ms);
    if (result.first_voice_ms >= 0) add_assoc_long(return_value, "started_at_ms", result.first_voice_ms);
    else add_assoc_null(return_value, "started_at_ms");
    if (result.last_voice_ms >= 0) add_assoc_long(return_value, "last_voice_ms", result.last_voice_ms);
    else add_assoc_null(return_value, "last_voice_ms");
    add_assoc_long(return_value, "tone_ms", result.tone_ms);
    add_assoc_long(return_value, "noise_ms", result.noise_ms);
    add_assoc_long(return_value, "music_ms", result.music_ms);
    add_assoc_double(return_value, "voice_ratio", result.voice_ratio);
    add_assoc_double(return_value, "silence_ratio", result.silence_ratio);
    add_assoc_string(return_value, "signal", (char *)pcm_signal_name(result.signal));
    zval features, segments;
    pcm_add_features(&features, &result.signal_features);
    add_assoc_zval(return_value, "signal_features", &features);
    array_init(&segments);
    for (int i = 0; i < result.all_segment_count; i++) {
        const pcm_segment *s = &result.segments[i];
        zval segment, segment_features;
        array_init(&segment);
        add_assoc_long(&segment, "started_at_ms", s->started_at_ms);
        add_assoc_long(&segment, "ended_at_ms", s->ended_at_ms);
        add_assoc_long(&segment, "duration_ms", s->duration_ms);
        add_assoc_string(&segment, "signal", (char *)pcm_signal_name(s->signal));
        pcm_add_features(&segment_features, &s->features);
        add_assoc_zval(&segment, "features", &segment_features);
        if (s->signal == PCM_VOICE) {
            add_assoc_long(&segment, "vad_voice_ms", s->vad_voice_ms);
            add_assoc_long(&segment, "vad_longest_ms", s->vad_longest_ms);
        }
        add_next_index_zval(&segments, &segment);
    }
    add_assoc_zval(return_value, "segments", &segments);
    zval ring;
    pcm_add_ring(&ring,&result.ring,length);
    add_assoc_zval(return_value,"ring",&ring);
}

/* Shared DSP stays in this translation unit to preserve compiler visibility. */
#include "psampler_dsp.inc"

typedef struct {
    psampler_context *contexts;
    psampler_context *current_context;
    
    int pending_samples;
    int min_output_samples;
    
    zend_object std;
} psampler_object;

#define PSAMPLER_OBJ(zv) ((psampler_object *)((char *)(Z_OBJ_P(zv)) - XtOffsetOf(psampler_object, std)))

typedef struct {
    int channels;      // 1 = mono, 2 = stereo
    int bit_depth;     // 8, 16, 24, 32
    int is_big_endian; // 0 = little-endian, 1 = big-endian
    zend_object std;
} lpcm_object;

#define LPCM_OBJ(zv) ((lpcm_object *)((char *)(Z_OBJ_P(zv)) - XtOffsetOf(lpcm_object, std)))

// Destrutor para liberar memória
static void psampler_free(zend_object *object)
{
    psampler_object *obj = (psampler_object *)((char *)object - XtOffsetOf(psampler_object, std));
    
    psampler_context *ctx = obj->contexts;
    while (ctx) {
        psampler_context *next = ctx->next;
        free_context(ctx);
        ctx = next;
    }
    
    zend_object_std_dtor(&obj->std);
}

static zend_object_handlers psampler_handlers;

static zend_object *psampler_create(zend_class_entry *ce)
{
    psampler_object *obj = zend_object_alloc(sizeof(psampler_object), ce);
    zend_object_std_init(&obj->std, ce);
    object_properties_init(&obj->std, ce);
    obj->std.handlers = &psampler_handlers;
    
    // Inicializa ponteiros
    obj->contexts = NULL;
    obj->current_context = NULL;
    
    return &obj->std;
}

// Handlers para LPCM
static void lpcm_free(zend_object *object)
{
    lpcm_object *obj = (lpcm_object *)((char *)object - XtOffsetOf(lpcm_object, std));
    zend_object_std_dtor(&obj->std);
}

static zend_object_handlers lpcm_handlers;

static zend_object *lpcm_create(zend_class_entry *ce)
{
    lpcm_object *obj = zend_object_alloc(sizeof(lpcm_object), ce);
    zend_object_std_init(&obj->std, ce);
    object_properties_init(&obj->std, ce);
    obj->std.handlers = &lpcm_handlers;
    
    // Valores padrão
    obj->channels = 1;
    obj->bit_depth = 16;
    obj->is_big_endian = 0;
    
    return &obj->std;
}

PHP_METHOD(Resampler, __construct)
{
    zend_long src = 0, dst = 0;
    ZEND_PARSE_PARAMETERS_START(0, 2)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(src)
        Z_PARAM_LONG(dst)
    ZEND_PARSE_PARAMETERS_END();

    if ((src != 0 || dst != 0) && (src <= 0 || dst <= 0
        || (uint64_t) src > UINT32_MAX || (uint64_t) dst > UINT32_MAX
        || !dsp_rates_valid((uint32_t) src, (uint32_t) dst))) {
        zend_value_error("Resampler rates must be supported positive PCM sample rates");
        RETURN_THROWS();
    }

    psampler_object *obj = PSAMPLER_OBJ(getThis());
    obj->pending_samples = 0;
    obj->min_output_samples = 512; // Mínimo de amostras para pacote válido
    
    // Se as taxas forem fornecidas, cria o primeiro contexto
    if (src > 0 && dst > 0) {
        psampler_context *ctx = create_context((double)src, (double)dst);
        obj->contexts = ctx;
        obj->current_context = ctx;
    }
}

PHP_METHOD(Resampler, reset)
{
    psampler_object *obj = PSAMPLER_OBJ(getThis());
    
    // O usuário solicitou que reset() limpe os contextos/estados
    psampler_context *ctx = obj->contexts;
    while (ctx) {
        psampler_context *next = ctx->next;
        free_context(ctx);
        ctx = next;
    }
    
    obj->contexts = NULL;
    obj->current_context = NULL;
    obj->pending_samples = 0;
    
    RETURN_TRUE;
}

PHP_METHOD(Resampler, returnEmpty)
{
    psampler_object *obj = PSAMPLER_OBJ(getThis());
    
    // Verifica se há amostras pendentes suficientes para um pacote válido
    if (obj->pending_samples >= obj->min_output_samples) {
        obj->pending_samples = 0;
        RETURN_FALSE; // Retorna false indicando que há pacote válido disponível
    }
    
    // Retorna string vazia (pacote vazio) enquanto não há amostras suficientes
    RETURN_EMPTY_STRING();
}

static zend_result resample_string_sink(void *state, int16_t sample)
{
    unsigned char bytes[2];
    psampler_pcm16_write(bytes, sample);
    smart_str_appendl((smart_str *) state, (const char *) bytes, 2);
    return SUCCESS;
}

PHP_METHOD(Resampler, sample)
{
    zend_string *input;
    zend_long src = 0, dst = 0;
    
    ZEND_PARSE_PARAMETERS_START(1, 3)
        Z_PARAM_STR(input)
        Z_PARAM_OPTIONAL
        Z_PARAM_LONG(src)
        Z_PARAM_LONG(dst)
    ZEND_PARSE_PARAMETERS_END();

    if ((src != 0 || dst != 0) && (src <= 0 || dst <= 0
        || (uint64_t) src > UINT32_MAX || (uint64_t) dst > UINT32_MAX
        || !dsp_rates_valid((uint32_t) src, (uint32_t) dst))) {
        zend_value_error("Resampler rates must be supported positive PCM sample rates");
        RETURN_THROWS();
    }
    if (ZSTR_LEN(input) & 1) {
        zend_value_error("PCM16 input length must be even");
        RETURN_THROWS();
    }

    psampler_object *obj = PSAMPLER_OBJ(getThis());
    psampler_context *ctx = obj->current_context;
    
    // Se novas taxas forem fornecidas, busca ou cria o contexto correspondente
    if (src > 0 && dst > 0) {
        // Se as taxas fornecidas são as do contexto atual, não faz nada
        if (ctx && (zend_long)ctx->src_rate == src && (zend_long)ctx->dst_rate == dst) {
            // Já estamos no contexto correto
        } else {
            // Procura na lista de contextos
            psampler_context *curr = obj->contexts;
            psampler_context *prev = NULL;
            while (curr) {
                if ((zend_long)curr->src_rate == src && (zend_long)curr->dst_rate == dst) {
                    break;
                }
                prev = curr;
                curr = curr->next;
            }
            
            if (curr) {
                // Contexto encontrado
                obj->current_context = curr;
                ctx = curr;
            } else {
                // Cria novo contexto e adiciona à lista
                ctx = create_context((double)src, (double)dst);
                if (prev) {
                    prev->next = ctx;
                } else {
                    obj->contexts = ctx;
                }
                obj->current_context = ctx;
            }
        }
    }
    
    // Verifica se temos um contexto válido
    if (!ctx) {
        php_error_docref(NULL, E_WARNING, "Resampler not initialized with valid sample rates.");
        RETURN_EMPTY_STRING();
    }

    /* Empty input leaves the stream state intact. */
    size_t frames = ZSTR_LEN(input) / 2;
    if (frames == 0) {
        RETURN_EMPTY_STRING();
    }
    if (((double) frames + FILTER_LENGTH) * ctx->ratio * 2
        > MAX_RESAMPLE_CALL_BYTES) {
        zend_value_error("Resampler output exceeds the 64 MiB per-call limit");
        RETURN_THROWS();
    }
    size_t max_out_samples;
    if (resample_output_bound(ctx, frames, &max_out_samples) == FAILURE) {
        RETURN_THROWS();
    }
    smart_str out = {0};
    size_t out_count = 0;
    if (max_out_samples != 0) {
        smart_str_alloc(&out, max_out_samples * 2 + 16, 0);
    }
    for (size_t offset = 0; offset < frames;) {
        size_t available = ctx->buffer_size - ctx->buffer_used;
        size_t count = frames - offset;
        size_t produced = 0;
        if (count > available) count = available;
        if (resample_pcm16_block(ctx,
            (const unsigned char *) ZSTR_VAL(input) + offset * 2,
            count, 2, resample_string_sink, &out, NULL, &produced) == FAILURE) {
            smart_str_free(&out);
            RETURN_THROWS();
        }
        offset += count;
        out_count += produced;
        if (count == 0 && produced == 0) {
            smart_str_free(&out);
            zend_value_error("Sample rate ratio cannot advance the Resampler streaming buffer");
            RETURN_THROWS();
        }
    }
    /* Same public pending semantics; prevent narrowing overflow at huge ratios. */
    if (max_out_samples != 0) {
        obj->pending_samples = out_count > INT_MAX ? INT_MAX : (int) out_count;
    }
    smart_str_0(&out);
    if (out_count == 0) {
        smart_str_free(&out);
        RETURN_EMPTY_STRING();
    }
    RETURN_STR(out.s);
}

PHP_METHOD(Resampler, process)
{
    // Alias para manter compatibilidade, chama sample internamente sem trocar taxas
    zend_string *input;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(input)
    ZEND_PARSE_PARAMETERS_END();

    psampler_object *obj = PSAMPLER_OBJ(getThis());
    psampler_context *ctx = obj->current_context;
    
    if (!ctx) {
        php_error_docref(NULL, E_WARNING, "Resampler not initialized with valid sample rates.");
        RETURN_EMPTY_STRING();
    }

    // Chama sample internamente com as taxas do contexto atual
    zval method_name, params[3];
    ZVAL_STRING(&method_name, "sample");
    ZVAL_STR(&params[0], input);
    ZVAL_LONG(&params[1], (zend_long)ctx->src_rate);
    ZVAL_LONG(&params[2], (zend_long)ctx->dst_rate);

    call_user_function(NULL, getThis(), &method_name, return_value, 3, params);
    
    zval_ptr_dtor(&method_name);
}

// ============================================================================
// Métodos da classe LPCM
// ============================================================================

PHP_METHOD(LPCM, __construct)
{
    zend_long channels, bit_depth;
    zend_bool is_big_endian = 0;
    
    ZEND_PARSE_PARAMETERS_START(2, 3)
        Z_PARAM_LONG(channels)
        Z_PARAM_LONG(bit_depth)
        Z_PARAM_OPTIONAL
        Z_PARAM_BOOL(is_big_endian)
    ZEND_PARSE_PARAMETERS_END();
    
    lpcm_object *obj = LPCM_OBJ(getThis());
    
    // Valida channels
    if (channels != 1 && channels != 2) {
        zend_throw_exception(NULL, "Channels must be 1 (mono) or 2 (stereo)", 0);
        RETURN_THROWS();
    }
    
    // Valida bit_depth
    if (bit_depth != 8 && bit_depth != 16 && bit_depth != 24 && bit_depth != 32) {
        zend_throw_exception(NULL, "Bit depth must be 8, 16, 24, or 32", 0);
        RETURN_THROWS();
    }
    
    obj->channels = (int)channels;
    obj->bit_depth = (int)bit_depth;
    obj->is_big_endian = is_big_endian ? 1 : 0;
}

PHP_METHOD(LPCM, encodeMono)
{
    zval *samples_array;
    
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_ARRAY(samples_array)
    ZEND_PARSE_PARAMETERS_END();
    
    lpcm_object *obj = LPCM_OBJ(getThis());
    
    if (obj->channels != 1) {
        zend_throw_exception(NULL, "encodeMono requires channels=1", 0);
        RETURN_THROWS();
    }
    
    HashTable *ht = Z_ARRVAL_P(samples_array);
    size_t num_samples = zend_hash_num_elements(ht);
    
    if (num_samples == 0) {
        RETURN_EMPTY_STRING();
    }
    
    smart_str out = {0};
    int bytes_per_sample = obj->bit_depth / 8;
    
    zval *entry;
    ZEND_HASH_FOREACH_VAL(ht, entry) {
        int32_t sample = (int32_t)zval_get_long(entry);
        
        // Clipping baseado no bit depth (usa int64_t para evitar overflow em 32-bit)
        int64_t max_val = ((int64_t)1 << (obj->bit_depth - 1)) - 1;
        int64_t min_val = -((int64_t)1 << (obj->bit_depth - 1));
        if (sample > max_val) sample = (int32_t)max_val;
        if (sample < min_val) sample = (int32_t)min_val;
        
        // Escreve bytes conforme endianness
        unsigned char bytes[4];
        for (int i = 0; i < bytes_per_sample; i++) {
            if (obj->is_big_endian) {
                bytes[i] = (sample >> ((bytes_per_sample - 1 - i) * 8)) & 0xFF;
            } else {
                bytes[i] = (sample >> (i * 8)) & 0xFF;
            }
        }
        smart_str_appendl(&out, (char *)bytes, bytes_per_sample);
    } ZEND_HASH_FOREACH_END();
    
    smart_str_0(&out);
    RETURN_STR(out.s);
}

PHP_METHOD(LPCM, decodeMono)
{
    char *pcm_data;
    size_t pcm_len;
    
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STRING(pcm_data, pcm_len)
    ZEND_PARSE_PARAMETERS_END();
    
    lpcm_object *obj = LPCM_OBJ(getThis());
    
    if (obj->channels != 1) {
        zend_throw_exception(NULL, "decodeMono requires channels=1", 0);
        RETURN_THROWS();
    }
    
    int bytes_per_sample = obj->bit_depth / 8;
    size_t num_samples = pcm_len / bytes_per_sample;
    
    array_init(return_value);
    
    for (size_t i = 0; i < num_samples; i++) {
        unsigned char *bytes = (unsigned char *)&pcm_data[i * bytes_per_sample];
        int32_t sample = 0;
        
        // Lê bytes conforme endianness
        for (int j = 0; j < bytes_per_sample; j++) {
            if (obj->is_big_endian) {
                sample |= ((int32_t)bytes[j]) << ((bytes_per_sample - 1 - j) * 8);
            } else {
                sample |= ((int32_t)bytes[j]) << (j * 8);
            }
        }
        
        // Extensão de sinal para valores negativos (usa int64_t para evitar overflow em 32-bit)
        if (sample & ((int64_t)1 << (obj->bit_depth - 1))) {
            sample |= ~(((int64_t)1 << obj->bit_depth) - 1);
        }
        
        add_next_index_long(return_value, sample);
    }
}

PHP_METHOD(LPCM, encodeStereo)
{
    zval *left_array, *right_array;
    
    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_ARRAY(left_array)
        Z_PARAM_ARRAY(right_array)
    ZEND_PARSE_PARAMETERS_END();
    
    lpcm_object *obj = LPCM_OBJ(getThis());
    
    if (obj->channels != 2) {
        zend_throw_exception(NULL, "encodeStereo requires channels=2", 0);
        RETURN_THROWS();
    }
    
    HashTable *left_ht = Z_ARRVAL_P(left_array);
    HashTable *right_ht = Z_ARRVAL_P(right_array);
    size_t left_count = zend_hash_num_elements(left_ht);
    size_t right_count = zend_hash_num_elements(right_ht);
    
    if (left_count != right_count) {
        zend_throw_exception(NULL, "Left and right arrays must have same length", 0);
        RETURN_THROWS();
    }
    
    if (left_count == 0) {
        RETURN_EMPTY_STRING();
    }
    
    smart_str out = {0};
    int bytes_per_sample = obj->bit_depth / 8;
    
    zval *left_entry, *right_entry;
    HashPosition left_pos, right_pos;
    
    zend_hash_internal_pointer_reset_ex(left_ht, &left_pos);
    zend_hash_internal_pointer_reset_ex(right_ht, &right_pos);
    
    for (size_t i = 0; i < left_count; i++) {
        left_entry = zend_hash_get_current_data_ex(left_ht, &left_pos);
        right_entry = zend_hash_get_current_data_ex(right_ht, &right_pos);
        
        int32_t samples[2] = {
            (int32_t)zval_get_long(left_entry),
            (int32_t)zval_get_long(right_entry)
        };
        
        for (int ch = 0; ch < 2; ch++) {
            int32_t sample = samples[ch];
            
            // Clipping (usa int64_t para evitar overflow em 32-bit)
            int64_t max_val = ((int64_t)1 << (obj->bit_depth - 1)) - 1;
            int64_t min_val = -((int64_t)1 << (obj->bit_depth - 1));
            if (sample > max_val) sample = (int32_t)max_val;
            if (sample < min_val) sample = (int32_t)min_val;
            
            // Escreve bytes
            unsigned char bytes[4];
            for (int j = 0; j < bytes_per_sample; j++) {
                if (obj->is_big_endian) {
                    bytes[j] = (sample >> ((bytes_per_sample - 1 - j) * 8)) & 0xFF;
                } else {
                    bytes[j] = (sample >> (j * 8)) & 0xFF;
                }
            }
            smart_str_appendl(&out, (char *)bytes, bytes_per_sample);
        }
        
        zend_hash_move_forward_ex(left_ht, &left_pos);
        zend_hash_move_forward_ex(right_ht, &right_pos);
    }
    
    smart_str_0(&out);
    RETURN_STR(out.s);
}

PHP_METHOD(LPCM, decodeStereo)
{
    char *pcm_data;
    size_t pcm_len;
    
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STRING(pcm_data, pcm_len)
    ZEND_PARSE_PARAMETERS_END();
    
    lpcm_object *obj = LPCM_OBJ(getThis());
    
    if (obj->channels != 2) {
        zend_throw_exception(NULL, "decodeStereo requires channels=2", 0);
        RETURN_THROWS();
    }
    
    int bytes_per_sample = obj->bit_depth / 8;
    size_t num_frames = pcm_len / (bytes_per_sample * 2);
    
    zval left_array, right_array;
    array_init(&left_array);
    array_init(&right_array);
    
    for (size_t i = 0; i < num_frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            unsigned char *bytes = (unsigned char *)&pcm_data[(i * 2 + ch) * bytes_per_sample];
            int32_t sample = 0;
            
            // Lê bytes
            for (int j = 0; j < bytes_per_sample; j++) {
                if (obj->is_big_endian) {
                    sample |= ((int32_t)bytes[j]) << ((bytes_per_sample - 1 - j) * 8);
                } else {
                    sample |= ((int32_t)bytes[j]) << (j * 8);
                }
            }
            
            // Extensão de sinal (usa int64_t para evitar overflow em 32-bit)
            if (sample & ((int64_t)1 << (obj->bit_depth - 1))) {
                sample |= ~(((int64_t)1 << obj->bit_depth) - 1);
            }
            
            if (ch == 0) {
                add_next_index_long(&left_array, sample);
            } else {
                add_next_index_long(&right_array, sample);
            }
        }
    }
    
    array_init(return_value);
    add_next_index_zval(return_value, &left_array);
    add_next_index_zval(return_value, &right_array);
}

// ==========================================================================
// Funcao global: interleavePcmStereo
// Intercala dois canais PCM 16-bit (L e R) em um stream estereo intercalado.
// Regras:
//   1) left/right devem ter tamanho multiplo de 2 (samples de 16 bits),
//      caso contrario retorna false (PCM quebrado nao merece carinho).
//   2) usa o maior numero de samples entre L e R; lado que acabar -> 0.
//   3) saida = max_samples * 4 bytes (2 bytes L + 2 bytes R).
//   4) sample_rate nao e responsabilidade desta funcao.
//   5) string vazia e tratada como silencio.
// ==========================================================================
PHP_FUNCTION(interleavePcmStereo)
{
    zend_string *left;
    zend_string *right;

    ZEND_PARSE_PARAMETERS_START(2, 2)
        Z_PARAM_STR(left)
        Z_PARAM_STR(right)
    ZEND_PARSE_PARAMETERS_END();

    size_t left_len = ZSTR_LEN(left);
    size_t right_len = ZSTR_LEN(right);

    // Regra 1: tamanho deve ser multiplo de 2 (sample de 16 bits)
    if ((left_len % 2) != 0 || (right_len % 2) != 0) {
        php_error_docref(NULL, E_WARNING,
            "interleavePcmStereo: PCM length must be a multiple of 2 bytes (16-bit samples).");
        RETURN_FALSE;
    }

    size_t left_samples = left_len / 2;
    size_t right_samples = right_len / 2;

    // Regra 2: usa o maior numero de samples entre os dois canais
    size_t max_samples = (left_samples > right_samples) ? left_samples : right_samples;

    // Regra 5: ambos vazios -> silencio total -> string vazia
    if (max_samples == 0) {
        RETURN_EMPTY_STRING();
    }

    // Regra 3: saida = max_samples * 4 bytes
    size_t out_len = max_samples * 4;
    zend_string *out = zend_string_alloc(out_len, 0);
    char *dst = ZSTR_VAL(out);

    const char *lsrc = ZSTR_VAL(left);
    const char *rsrc = ZSTR_VAL(right);

    for (size_t i = 0; i < max_samples; i++) {
        // Canal esquerdo (escreve 0 se o lado ja acabou)
        if (i < left_samples) {
            dst[i * 4]     = lsrc[i * 2];
            dst[i * 4 + 1] = lsrc[i * 2 + 1];
        } else {
            dst[i * 4]     = 0;
            dst[i * 4 + 1] = 0;
        }
        // Canal direito (escreve 0 se o lado ja acabou)
        if (i < right_samples) {
            dst[i * 4 + 2] = rsrc[i * 2];
            dst[i * 4 + 3] = rsrc[i * 2 + 1];
        } else {
            dst[i * 4 + 2] = 0;
            dst[i * 4 + 3] = 0;
        }
    }

    // zend_string_alloc reserva out_len + 1 para o terminador
    ZSTR_VAL(out)[out_len] = '\0';

    // RETURN_STR transfere a posse de 'out' para o engine (sem vazamento)
    RETURN_STR(out);
}

// ==========================================================================
// Funcao global: monoToStereo
// Duplica cada amostra PCM 16-bit mono nos canais esquerdo e direito.
// ==========================================================================
PHP_FUNCTION(monoToStereo)
{
    zend_string *pcm_data;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(pcm_data)
    ZEND_PARSE_PARAMETERS_END();

    const size_t pcm_len = ZSTR_LEN(pcm_data);

    if (pcm_len == 0) {
        RETURN_EMPTY_STRING();
    }

    // Uma amostra PCM16 incompleta nao pode ser lida com seguranca.
    if (UNEXPECTED((pcm_len % 2) != 0)) {
        zend_argument_value_error(1,
            "must contain complete 16-bit samples (length must be a multiple of 2 bytes)");
        RETURN_THROWS();
    }

    // Impede wraparound em pcm_len * 2 e uma alocacao menor que a escrita.
    if (UNEXPECTED(pcm_len > (ZSTR_MAX_LEN / 2))) {
        zend_argument_value_error(1, "is too large to convert to stereo");
        RETURN_THROWS();
    }

    const size_t out_len = pcm_len * 2;
    zend_string *out = zend_string_alloc(out_len, 0);
    const unsigned char *src = (const unsigned char *)ZSTR_VAL(pcm_data);
    unsigned char *dst = (unsigned char *)ZSTR_VAL(out);

    psampler_pcm16_mono_to_stereo(src, pcm_len, dst);

    ZSTR_VAL(out)[out_len] = '\0';
    RETURN_STR(out);
}

PHP_FUNCTION(stereoToMono)
{
    zend_string *pcm_data;
    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_STR(pcm_data)
    ZEND_PARSE_PARAMETERS_END();
    size_t length = ZSTR_LEN(pcm_data);
    if (length % 4 != 0) {
        zend_argument_value_error(1,
            "must contain complete stereo PCM16LE frames (length must be a multiple of 4 bytes)");
        RETURN_THROWS();
    }
    if (length == 0) {
        RETURN_EMPTY_STRING();
    }
    /* Division cannot overflow. Check the Zend allocation limit explicitly. */
    size_t output_length = length / 2;
    if (output_length > ZSTR_MAX_LEN) {
        zend_argument_value_error(1, "is too large to convert to mono");
        RETURN_THROWS();
    }
    zend_string *output = zend_string_alloc(output_length, 0);
    psampler_pcm16_stereo_to_mono((const unsigned char *) ZSTR_VAL(pcm_data),
        length, (unsigned char *) ZSTR_VAL(output));
    ZSTR_VAL(output)[output_length] = '\0';
    RETURN_STR(output);
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_void, 0, 0, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_construct, 0, 0, 0)
    ZEND_ARG_TYPE_INFO(0, srcRate, IS_LONG, 1)
    ZEND_ARG_TYPE_INFO(0, dstRate, IS_LONG, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_sample, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, srcRate, IS_LONG, 1)
    ZEND_ARG_TYPE_INFO(0, dstRate, IS_LONG, 1)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_process, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_returnEmpty, 0, 0, MAY_BE_STRING|MAY_BE_FALSE)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_interleavePcmStereo, 0, 2, MAY_BE_STRING|MAY_BE_FALSE)
    ZEND_ARG_TYPE_INFO(0, leftPcm, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, rightPcm, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_monoToStereo, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, pcmData, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_stereoToMono, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, pcmData, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_psampler_rtp_parse, 0, 3, IS_STRING, 1)
    ZEND_ARG_TYPE_INFO(0, source, IS_OBJECT, 0)
    ZEND_ARG_TYPE_INFO(0, packetLength, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, target, IS_OBJECT, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, strict, _IS_BOOL, 0, "true")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_psampler_binary_slice, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, source, IS_OBJECT, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, offset, IS_LONG, 0, "0")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, length, IS_LONG, 1, "null")
ZEND_END_ARG_INFO()

static const zend_function_entry psampler_functions[] = {
    PHP_FE(psampler_binary_slice, arginfo_psampler_binary_slice)
    PHP_FE(psampler_rtp_parse, arginfo_psampler_rtp_parse)
    PHP_FE(interleavePcmStereo, arginfo_interleavePcmStereo)
    PHP_FE(monoToStereo, arginfo_monoToStereo)
    PHP_FE(stereoToMono, arginfo_stereoToMono)
    PHP_FE_END
};

static const zend_function_entry psampler_methods[] = {
    PHP_ME(Resampler, __construct, arginfo_construct, ZEND_ACC_PUBLIC)
    PHP_ME(Resampler, reset, arginfo_void, ZEND_ACC_PUBLIC)
    PHP_ME(Resampler, sample, arginfo_sample, ZEND_ACC_PUBLIC)
    PHP_ME(Resampler, process, arginfo_process, ZEND_ACC_PUBLIC)
    PHP_ME(Resampler, returnEmpty, arginfo_returnEmpty, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

// ArgInfo para classe LPCM
ZEND_BEGIN_ARG_INFO_EX(arginfo_lpcm_construct, 0, 0, 2)
    ZEND_ARG_TYPE_INFO(0, channels, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, bitDepth, IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, isBigEndian, _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_lpcm_encodeMono, 0, 1, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, samples, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_lpcm_decodeMono, 0, 1, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, pcmData, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_lpcm_encodeStereo, 0, 2, IS_STRING, 0)
    ZEND_ARG_TYPE_INFO(0, leftSamples, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, rightSamples, IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_lpcm_decodeStereo, 0, 1, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, pcmData, IS_STRING, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry lpcm_methods[] = {
    PHP_ME(LPCM, __construct, arginfo_lpcm_construct, ZEND_ACC_PUBLIC)
    PHP_ME(LPCM, encodeMono, arginfo_lpcm_encodeMono, ZEND_ACC_PUBLIC)
    PHP_ME(LPCM, decodeMono, arginfo_lpcm_decodeMono, ZEND_ACC_PUBLIC)
    PHP_ME(LPCM, encodeStereo, arginfo_lpcm_encodeStereo, ZEND_ACC_PUBLIC)
    PHP_ME(LPCM, decodeStereo, arginfo_lpcm_decodeStereo, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

ZEND_BEGIN_ARG_INFO_EX(arginfo_pcm_analyzer_construct, 0, 0, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, sampleRate, IS_LONG, 0, "8000")
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, frameDurationMs, IS_LONG, 0, "20")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_pcm_analyzer_analyze, 0, 1, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO(0, pcm, IS_STRING, 0)
ZEND_END_ARG_INFO()

static const zend_function_entry pcm_analyzer_methods[] = {
    PHP_ME(PCMAnalyzer, __construct, arginfo_pcm_analyzer_construct, ZEND_ACC_PUBLIC)
    PHP_ME(PCMAnalyzer, analyze, arginfo_pcm_analyzer_analyze, ZEND_ACC_PUBLIC)
    PHP_FE_END
};

PHP_MINIT_FUNCTION(psampler)
{
    zend_class_entry ce;

#ifdef PSAMPLER_HAVE_NATIVE_AMD
    if (amd_abi_version() != AMD_ABI_VERSION) {
        zend_error(E_WARNING, "Incompatible native AMD ABI");
        return FAILURE;
    }
#endif
    filter_cache_init();
    
    // Inicializa handlers personalizados para Resampler
    memcpy(&psampler_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    psampler_handlers.free_obj = psampler_free;
    psampler_handlers.offset = XtOffsetOf(psampler_object, std);
    
    INIT_CLASS_ENTRY(ce, "Resampler", psampler_methods);
    psampler_ce = zend_register_internal_class(&ce);
    psampler_ce->create_object = psampler_create;
    
    // Inicializa handlers personalizados para LPCM
    memcpy(&lpcm_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    lpcm_handlers.free_obj = lpcm_free;
    lpcm_handlers.offset = XtOffsetOf(lpcm_object, std);
    
    INIT_CLASS_ENTRY(ce, "LPCM", lpcm_methods);
    lpcm_ce = zend_register_internal_class(&ce);
    lpcm_ce->create_object = lpcm_create;

    psampler_binary_registry_init();
    if (psampler_register_byte_buffer_class() != SUCCESS) {
        psampler_binary_registry_shutdown();
        filter_cache_shutdown();
        return FAILURE;
    }
    psampler_swoole_bridge_init();
    psampler_pcm_registry_init();
    psampler_register_pcm_buffer_class();
    memcpy(&pcm_analyzer_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    pcm_analyzer_handlers.free_obj = pcm_analyzer_free;
    pcm_analyzer_handlers.offset = XtOffsetOf(pcm_analyzer_object, std);
    pcm_analyzer_handlers.clone_obj = NULL;
    INIT_CLASS_ENTRY(ce, "PCMAnalyzer", pcm_analyzer_methods);
    pcm_analyzer_ce = zend_register_internal_class(&ce);
    pcm_analyzer_ce->create_object = pcm_analyzer_create;
    acoustic_register();
    fp_register();
#ifdef PSAMPLER_HAVE_NATIVE_AMD
    psampler_amd_register();
#endif
#ifdef PSAMPLER_MONOTONIC_TIMERFD
    psampler_register_monotonic_timerfd_class();
#endif

    return SUCCESS;
}

PHP_MSHUTDOWN_FUNCTION(psampler)
{
    psampler_swoole_bridge_shutdown();
    psampler_binary_registry_shutdown();
    psampler_pcm_registry_shutdown();
    filter_cache_shutdown();
    return SUCCESS;
}

// ==========================================================================
// PHP_MINFO_FUNCTION: informacoes exibidas em phpinfo() e `php --ri psampler`
// ==========================================================================
PHP_MINFO_FUNCTION(psampler)
{
    php_info_print_table_start();
    php_info_print_table_header(2, "psampler support", "enabled");
    php_info_print_table_row(2, "Version", PHP_PSAMPLER_VERSION);
    php_info_print_table_row(2, "Description",
        "Reamostragem, analise PCM, buffers binarios, RTP e timer monotonico opcional");
    php_info_print_table_row(2, "Author", "psampler");
    php_info_print_table_row(2, "PCM native API", "v1; startup registry, PCM16LE borrowed access");
    php_info_print_table_row(2, "Binary native API", "v1; synchronous borrowed spans, optional providers");
    php_info_print_table_row(2, "Swoole Buffer bridge", psampler_swoole_bridge_status());
#ifdef PSAMPLER_HAVE_NATIVE_AMD
    php_info_print_table_row(2, "Native AMD (experimental)", "53762aede5c8 (ABI C v1)");
    php_info_print_table_row(2, "Native AMD assets", "embedded (memory)");
#else
    php_info_print_table_row(2, "Native AMD (experimental)", "disabled");
#endif
    php_info_print_table_end();

    // Classes expostas ao userland
    php_info_print_table_start();
    php_info_print_table_header(2, "Classe", "Metodos / API");
#ifdef PSAMPLER_MONOTONIC_TIMERFD
    php_info_print_table_row(2, "MonotonicTimerFd",
        "__construct(), fd(): int, armAbsoluteNs(int deadlineNs): void, "
        "disarm(): void, consume(): bool, close(): void");
#endif
    php_info_print_table_row(2, "Resampler",
        "__construct(?int srcRate, ?int dstRate), reset(): bool, "
        "sample(string pcm, ?int srcRate, ?int dstRate): string, "
        "process(string pcm): string, returnEmpty(): string|false");
    php_info_print_table_row(2, "LPCM",
        "__construct(int channels, int bitDepth, bool isBigEndian=false), "
        "encodeMono(array): string, decodeMono(string): array, "
        "encodeStereo(array, array): string, decodeStereo(string): array");
    php_info_print_table_row(2, "ByteBuffer",
        "__construct(int initialCapacity=4096), append(string): void, "
        "appendBuffer(object source, int offset=0, ?int length=null): void, "
        "supportsNativeBuffer(object source): bool, "
        "length(): int, has(int): bool, pop(int): string, peek(int): string, "
        "discard(int): void, clear(): void, capacity(): int");
    php_info_print_table_row(2, "PcmBuffer",
        "__construct(int sampleRate, int channels), append(string pcm): void, "
        "size(): int, capacity(): int, sampleRate(): int, channels(): int, "
        "clear(): void, flush(): PcmBuffer, "
        "reset(int sampleRate, int channels): void, toString(): string, toMono(): PcmBuffer, "
        "toStereo(): PcmBuffer, resample(int sampleRate): PcmBuffer, "
        "canInvoke(string operation): bool, invoke(string operation, mixed ...args): mixed");
    php_info_print_table_row(2, "AcousticStreamAnalyzer",
        "__construct(int sampleRate=8000, int frameDurationMs=20), "
        "on(string event, callable callback): AcousticStreamAnalyzer, "
        "push(string pcm): void, state(): array, reset(): void");
    php_info_print_table_row(2, "AcousticFingerprintDatabase",
        "__construct(array options=[]), add(string id, string pcm, array metadata=[]): void, "
        "seal(): void, save(string path): void, load(string path): AcousticFingerprintDatabase, "
        "count(): int, stats(): array");
    php_info_print_table_row(2, "AcousticFingerprintDetector",
        "__construct(AcousticFingerprintDatabase database, int sampleRate=8000, int frameDurationMs=20, array options=[]), "
        "push(string pcm): ?array, pushBuffer(PcmBuffer pcm): ?array, markAnswered(): void, "
        "discontinuity(): void, state(): array, metrics(): array, reset(): void");
    php_info_print_table_row(2, "PCMAnalyzer",
        "__construct(int sampleRate=8000, int frameDurationMs=20), analyze(string pcm): array");
#ifdef PSAMPLER_HAVE_NATIVE_AMD
    php_info_print_table_row(2, "NativeAmdModel", "__construct()");
    php_info_print_table_row(2, "NativeAmdSession",
        "__construct(NativeAmdModel model), submit(string pcm, bool substituted=false): int, "
        "submitBuffer(PcmBuffer pcm, bool substituted=false): int, finish(string tail=\"\"): int, "
        "work(int phoneticBudget=8): int, snapshot(): array, discontinuity(): int, reset(): int");
    php_info_print_table_row(2, "NativeAmdBatch",
        "__construct(NativeAmdModel model, int capacity=32), tick(array sessions, int phoneticBudget=8): int");
#endif
    php_info_print_table_end();

    // Funcoes globais expostas ao userland
    php_info_print_table_start();
    php_info_print_table_header(2, "Funcao global", "Assinatura");
    php_info_print_table_row(2, "psampler_binary_slice",
        "psampler_binary_slice(object source, int offset=0, ?int length=null): string");
    php_info_print_table_row(2, "psampler_rtp_parse",
        "psampler_rtp_parse(object source, int packetLength, object target, bool strict=true): ?string");
    php_info_print_table_row(2, "interleavePcmStereo",
        "interleavePcmStereo(string leftPcm, string rightPcm): string|false "
        "- intercala dois canais PCM 16-bit (L/R) em stream estereo");
    php_info_print_table_row(2, "monoToStereo",
        "monoToStereo(string pcmData): string "
        "- duplica cada amostra PCM 16-bit mono nos canais L/R");
    php_info_print_table_row(2, "stereoToMono",
        "stereoToMono(string pcmData): string - PCM16LE average, truncation toward zero");
    php_info_print_table_end();

    // Detalhes internos de DSP / configuracao do filtro
    php_info_print_table_start();
    php_info_print_table_header(2, "Parametro de DSP", "Valor");
    php_info_print_table_row(2, "Filtro", "sinc janelado por Kaiser (polyphase)");
    php_info_print_table_row(2, "FILTER_LENGTH", "64");
    php_info_print_table_row(2, "KAISER_BETA", "8.6");
    php_info_print_table_row(2, "Fases polyphase", "256");
    php_info_print_table_row(2, "Cache FIR", "LRU process-wide; 16 pares de taxas; ZTS-safe");
    php_info_print_table_row(2, "MAX_BUFFER_SIZE", "8192 amostras");
    php_info_print_table_row(2, "Pos-processamento",
        "remocao de DC offset (passa-alta 1 polo) + soft clipping [-32768, 32767]");
    php_info_print_table_end();
}

static const zend_module_dep psampler_deps[] = {
    ZEND_MOD_OPTIONAL("swoole")
    ZEND_MOD_END
};

zend_module_entry psampler_module_entry = {
    STANDARD_MODULE_HEADER_EX, NULL, psampler_deps,
    "psampler",
    psampler_functions,
    PHP_MINIT(psampler),
    PHP_MSHUTDOWN(psampler),
    NULL,
    NULL,
    PHP_MINFO(psampler),
    PHP_PSAMPLER_VERSION,
    STANDARD_MODULE_PROPERTIES
};

#ifdef COMPILE_DL_PSAMPLER
ZEND_GET_MODULE(psampler)
#endif

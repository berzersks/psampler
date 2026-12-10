#ifndef AMD_NATIVE_H
#define AMD_NATIVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AMD_ABI_VERSION 1u
#define AMD_SAMPLE_RATE 8000u
#define AMD_PACKET_SAMPLES 160u
#define AMD_WINDOW_SAMPLES 80000u

typedef struct amd_model amd_model;
typedef struct amd_session amd_session;

enum amd_status {
    AMD_OK = 0, AMD_BUSY = 1, AMD_DONE = 2,
    AMD_INVALID = -1, AMD_OVERLOAD = -2, AMD_RUNTIME = -3
};

enum amd_label { AMD_PENDING = 0, AMD_HUMAN = 1, AMD_MACHINE = 2 };
enum amd_reason {
    AMD_REASON_NONE = 0, AMD_REASON_LONG_SPEECH = 1, AMD_REASON_EXPRESSION = 2,
    AMD_REASON_PERIODIC_TONE = 3, AMD_REASON_WINDOW_END = 4,
    AMD_REASON_DISCONTINUITY = 5, AMD_REASON_OVERLOAD = 6, AMD_REASON_RUNTIME = 7
};

typedef struct amd_snapshot {
    uint32_t samples_received;
    uint32_t packets_processed;
    uint32_t backlog;
    uint32_t rejected;
    uint32_t decision_samples;
    uint8_t label;
    uint8_t reason;
    uint8_t complete;
    uint8_t reserved;
} amd_snapshot;

/* Construct and destroy off the audio path. Sessions retain their shared model.
 * The compatibility build requires runtime_file. Direct-link and native-only builds ignore it.
 * In the native-only build, model_file is the prefix of the three Silero weight files. */
uint32_t amd_abi_version(void);
int amd_model_create(const char *lab_root, const char *model_file, const char *runtime_file, amd_model **out);
void amd_model_destroy(amd_model *model);
int amd_session_create(amd_model *model, amd_session **out);
int amd_session_reset(amd_session *session);
void amd_session_destroy(amd_session *session);
/* Inline storage only. Runtime and phonetic state have additional prepared storage. */
uint32_t amd_session_inline_bytes(void);

/* One audio producer per session. These calls only copy PCM or publish an event.
 * A full queue or a declared gap leaves an unresolved call eligible as HUMAN.
 * Finish optionally queues the final 1–159 samples before closing input. */
int amd_session_submit(amd_session *session, const int16_t *pcm);
int amd_session_finish(amd_session *session, const int16_t *tail, unsigned samples);
int amd_session_discontinuity(amd_session *session);

/* One detector worker per session. Consumes at most one PCM packet per call.
 * Give callers sharing a tick the same phonetic budget. A null budget grants 8.
 * Snapshot is lock-free; counters are observations, and the decision is atomic.
 * Do not reset/destroy while a producer or worker can still use the session. */
int amd_session_work(amd_session *session, unsigned *phonetic_budget);
int amd_session_snapshot(const amd_session *session, amd_snapshot *out);

#ifdef __cplusplus
}
#endif

#endif

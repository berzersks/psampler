#ifndef AMD_NATIVE_BATCH_H
#define AMD_NATIVE_BATCH_H

#include "amd_native.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AMD_BATCH_MAX_SESSIONS 32u

typedef struct amd_batch amd_batch;

/* Experimental worker API. Prepare and destroy outside processing.
 * One owner per batch, and one worker per session. Each session in tick must
 * be distinct and retain the same model as the batch. Idle and decided sessions
 * may be present. At most one packet per session is consumed per tick.
 * A null budget grants 8 phonetic packets across the entire batch.
 * Tick returns AMD_OK for work, AMD_BUSY for no work, or AMD_DONE if all
 * supplied sessions have decided. Read each session's decision via snapshot. */
amd_batch *amd_batch_create(const amd_model *model, unsigned capacity);
void amd_batch_destroy(amd_batch *batch);
int amd_batch_tick(amd_batch *batch, amd_session *const *sessions, unsigned count, unsigned *phonetic_budget);

#ifdef __cplusplus
}
#endif

#endif

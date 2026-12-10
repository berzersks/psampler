#ifndef AMD_NATIVE_PLC_H
#define AMD_NATIVE_PLC_H

#include "amd_native.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { AMD_PCM_SUBSTITUTED = 1u };

/* Same PCM clock and admission contract as amd_session_submit. The flag marks
   a 20 ms block in which any part was synthesized for an unavailable packet. */
int amd_session_submit_tagged(amd_session* session, const int16_t* pcm, unsigned flags);

#ifdef __cplusplus
}
#endif

#endif

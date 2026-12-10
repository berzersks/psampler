#include "amd_native.h"
#include <assert.h>
#include <stdio.h>

static amd_snapshot snapshot(amd_session *session) {
    amd_snapshot state;
    assert(amd_session_snapshot(session, &state) == AMD_OK);
    return state;
}

int main(int argc, char **argv) {
    assert(argc == 4 && amd_abi_version() == AMD_ABI_VERSION);
    amd_model *model = NULL;
    assert(amd_model_create(argv[1], "/amd-missing/model.onnx", argv[3], &model) == AMD_RUNTIME);
    assert(model == NULL);
    assert(amd_model_create(argv[1], argv[2], argv[3], &model) == AMD_OK);
    amd_session *first, *second;
    assert(amd_session_create(model, &first) == AMD_OK);
    assert(amd_session_create(model, &second) == AMD_OK);
    amd_model_destroy(model);
    const int16_t silence[AMD_PACKET_SAMPLES] = {0};
    unsigned budget = 16;
    assert(amd_session_work(first, &budget) == AMD_BUSY && budget == 16);
    assert(amd_session_submit(first, NULL) == AMD_INVALID);
    for (unsigned i = 0; i != 9; ++i) {
        assert(amd_session_submit(first, silence) == AMD_OK);
        assert(amd_session_submit(second, silence) == AMD_OK);
        assert(amd_session_work(first, &budget) == AMD_OK);
        assert(amd_session_work(second, &budget) == AMD_OK);
    }
    assert(amd_session_finish(first, silence, 77) == AMD_OK);
    assert(amd_session_submit(first, silence) == AMD_DONE);
    assert(amd_session_work(first, &budget) == AMD_DONE);
    amd_snapshot a = snapshot(first);
    assert(a.label == AMD_HUMAN && a.complete && a.reason == AMD_REASON_WINDOW_END);
    assert(a.decision_samples == 1517 && a.packets_processed == 10 && a.backlog == 0);
    assert(snapshot(second).label == AMD_PENDING && snapshot(second).packets_processed == 9);
    assert(amd_session_discontinuity(second) == AMD_DONE);
    assert(snapshot(second).reason == AMD_REASON_DISCONTINUITY && snapshot(second).label == AMD_HUMAN);
    assert(amd_session_reset(second) == AMD_OK);
    for (unsigned i = 0; i != 8; ++i) assert(amd_session_submit(second, silence) == AMD_OK);
    assert(snapshot(second).backlog == 8 && amd_session_submit(second, silence) == AMD_OVERLOAD);
    assert(snapshot(second).label == AMD_HUMAN && snapshot(second).reason == AMD_REASON_OVERLOAD);
    assert(snapshot(second).rejected == 1 && amd_session_work(second, &budget) == AMD_DONE);
    assert(amd_session_reset(second) == AMD_OK);
    for (unsigned i = 0; i != AMD_WINDOW_SAMPLES / AMD_PACKET_SAMPLES; ++i) {
        assert(amd_session_submit(second, silence) == AMD_OK);
        const int status = amd_session_work(second, &budget);
        assert(status == (i+1 == AMD_WINDOW_SAMPLES / AMD_PACKET_SAMPLES ? AMD_DONE : AMD_OK));
    }
    assert(snapshot(second).label == AMD_HUMAN && snapshot(second).decision_samples == AMD_WINDOW_SAMPLES);
    assert(snapshot(second).backlog == 0 && snapshot(second).rejected == 0);
    amd_session_destroy(first);
    amd_session_destroy(second);
    puts("ABI C: modelo compartilhado, interleaving, EOF, descontinuidade, fila cheia e reset verificados.");
    return 0;
}

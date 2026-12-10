#include "amd_native_batch.h"
#include <assert.h>
#include <stdio.h>

static amd_snapshot snapshot(amd_session *session) {
    amd_snapshot result;
    assert(amd_session_snapshot(session, &result) == AMD_OK);
    return result;
}

#ifdef AMD_SILERO_REJECT_EVERY_RUN
static void fault_test(const char *root, const char *onnx, const char *fault) {
    amd_model *model = NULL;
    assert(amd_model_create(root, onnx, fault, &model) == AMD_OK);
    amd_batch *batch = amd_batch_create(model, AMD_BATCH_MAX_SESSIONS);
    assert(batch);
    amd_session *sessions[AMD_BATCH_MAX_SESSIONS];
    const int16_t silence[AMD_PACKET_SAMPLES] = {0};
    for (unsigned i = 0; i < AMD_BATCH_MAX_SESSIONS; ++i) {
        assert(amd_session_create(model, &sessions[i]) == AMD_OK);
    }
    amd_model_destroy(model);

    for (unsigned packet = 0; packet < 2; ++packet) {
        for (unsigned i = 0; i < AMD_BATCH_MAX_SESSIONS; ++i) {
            assert(amd_session_submit(sessions[i], silence) == AMD_OK);
        }
        assert(amd_batch_tick(batch, sessions, AMD_BATCH_MAX_SESSIONS, NULL) == AMD_OK);
    }
    for (unsigned i = 0; i < AMD_BATCH_MAX_SESSIONS; ++i) {
        assert(amd_session_finish(sessions[i], NULL, 0) == AMD_OK);
    }
    assert(amd_batch_tick(batch, sessions, AMD_BATCH_MAX_SESSIONS, NULL) == AMD_DONE);
    for (unsigned i = 0; i < AMD_BATCH_MAX_SESSIONS; ++i) {
        const amd_snapshot result = snapshot(sessions[i]);
        assert(result.label == AMD_HUMAN && result.reason == AMD_REASON_WINDOW_END);
        assert(result.decision_samples == 320 && result.packets_processed == 2 && !result.rejected);
        amd_session_destroy(sessions[i]);
    }
    amd_batch_destroy(batch);
    puts("ABI batch: 32 sessões concluíram a inferência e o EOF com todo Run do ORT proibido.");
}
#else
static void fault_test(const char *root, const char *onnx, const char *fault) {
#ifndef AMD_SILERO_FAULT_LANES
#define AMD_SILERO_FAULT_LANES 2
#endif
    enum { affected = AMD_SILERO_FAULT_LANES, total = affected + 1 };
    amd_model *model = NULL;
    assert(amd_model_create(root, onnx, fault, &model) == AMD_OK);
    amd_batch *batch = amd_batch_create(model, total);
    assert(batch);
    amd_session *sessions[total];
    for (unsigned i = 0; i < total; ++i) assert(amd_session_create(model, &sessions[i]) == AMD_OK);
    amd_model_destroy(model);
    const int16_t silence[AMD_PACKET_SAMPLES] = {0};
    for (unsigned i = 0; i < affected; ++i) assert(amd_session_submit(sessions[i], silence) == AMD_OK);
    assert(amd_batch_tick(batch, sessions, total, NULL) == AMD_OK);
    for (unsigned i = 0; i < affected; ++i) assert(amd_session_submit(sessions[i], silence) == AMD_OK);
    assert(amd_batch_tick(batch, sessions, total, NULL) == AMD_RUNTIME);
    for (unsigned i = 0; i < affected; ++i) {
        const amd_snapshot a = snapshot(sessions[i]);
        assert(a.label == AMD_HUMAN && a.reason == AMD_REASON_RUNTIME && a.decision_samples == 320);
        assert(a.packets_processed == 1 && !a.backlog && !a.rejected);
    }
    assert(snapshot(sessions[affected]).label == AMD_PENDING);
    assert(amd_session_finish(sessions[affected], NULL, 0) == AMD_OK);
    assert(amd_batch_tick(batch, sessions, total, NULL) == AMD_DONE);
    assert(snapshot(sessions[affected]).reason == AMD_REASON_WINDOW_END);
#ifdef AMD_EXPERIMENT_REUSE_SESSION
    assert(amd_session_reset(sessions[0]) == AMD_OK);
    for (unsigned i = 0; i < 2; ++i) {
        assert(amd_session_submit(sessions[0], silence) == AMD_OK);
        assert(amd_batch_tick(batch, sessions, 1, NULL) == AMD_OK);
    }
    assert(amd_session_finish(sessions[0], NULL, 0) == AMD_OK);
    assert(amd_batch_tick(batch, sessions, 1, NULL) == AMD_DONE);
    const amd_snapshot recovered = snapshot(sessions[0]);
    assert(recovered.label == AMD_HUMAN && recovered.reason == AMD_REASON_WINDOW_END);
    assert(recovered.decision_samples == 320 && recovered.packets_processed == 2 && !recovered.rejected);
    assert(snapshot(sessions[1]).reason == AMD_REASON_RUNTIME);
    puts("ABI batch: reset reaproveita o estado após falha de inferência única.");
#endif
    for (unsigned i = 0; i < total; ++i) amd_session_destroy(sessions[i]);
    amd_batch_destroy(batch);
    puts("ABI batch: falha de Run converte apenas sessões afetadas em HUMAN.");
}
#endif

int main(int argc, char **argv) {
    assert(argc == 4 || argc == 5);
    amd_model *model = NULL, *other = NULL;
    assert(amd_model_create(argv[1], argv[2], argv[3], &model) == AMD_OK);
    assert(amd_model_create(argv[1], argv[2], argv[3], &other) == AMD_OK);
    assert(amd_batch_create(model, 0) == NULL);
    assert(amd_batch_create(model, AMD_BATCH_MAX_SESSIONS+1) == NULL);
    amd_batch *batch = amd_batch_create(model, 3);
    assert(batch);
    amd_session *first, *second, *foreign;
    assert(amd_session_create(model, &first) == AMD_OK);
    assert(amd_session_create(model, &second) == AMD_OK);
    assert(amd_session_create(other, &foreign) == AMD_OK);
    amd_model_destroy(model);
    amd_model_destroy(other);

    const int16_t silence[AMD_PACKET_SAMPLES] = {0};
    unsigned budget = 16;
    amd_session *valid[] = {first, second};
    amd_session *repeated[] = {first, first};
    amd_session *mixed[] = {first, foreign};
    assert(amd_batch_tick(batch, NULL, 0, &budget) == AMD_BUSY && budget == 16);
    assert(amd_batch_tick(batch, valid, 2, &budget) == AMD_BUSY);
    assert(amd_session_submit(first, silence) == AMD_OK);
    assert(amd_batch_tick(batch, repeated, 2, &budget) == AMD_INVALID);
    assert(amd_batch_tick(batch, mixed, 2, &budget) == AMD_INVALID);
    assert(snapshot(first).backlog == 1 && budget == 16);

    assert(amd_session_submit(second, silence) == AMD_OK);
    assert(amd_batch_tick(batch, valid, 2, &budget) == AMD_OK);
    // End on a packet that makes one full frame and leaves a partial final frame.
    assert(amd_session_finish(first, silence, 125) == AMD_OK);
    assert(amd_session_submit(second, silence) == AMD_OK);
    assert(amd_batch_tick(batch, valid, 2, &budget) == AMD_OK);
    const amd_snapshot a = snapshot(first);
    assert(a.label == AMD_HUMAN && a.reason == AMD_REASON_WINDOW_END);
    assert(a.decision_samples == 285 && a.packets_processed == 2 && !a.backlog);
    assert(snapshot(second).label == AMD_PENDING && snapshot(second).packets_processed == 2);
    assert(amd_session_discontinuity(second) == AMD_DONE);
    assert(amd_batch_tick(batch, valid, 2, &budget) == AMD_DONE);
    assert(snapshot(second).label == AMD_HUMAN && snapshot(second).reason == AMD_REASON_DISCONTINUITY);

    assert(amd_session_reset(first) == AMD_OK);
    assert(amd_session_reset(second) == AMD_OK);
    for (unsigned i = 0; i < 8; ++i) assert(amd_session_submit(first, silence) == AMD_OK);
    assert(amd_session_submit(first, silence) == AMD_OVERLOAD);
    assert(amd_session_finish(second, NULL, 0) == AMD_OK);
    assert(amd_batch_tick(batch, valid, 2, &budget) == AMD_DONE);
    assert(snapshot(first).reason == AMD_REASON_OVERLOAD && snapshot(first).rejected == 1);
    assert(snapshot(second).reason == AMD_REASON_WINDOW_END && snapshot(second).decision_samples == 0);
    amd_session_destroy(first);
    amd_session_destroy(second);
    amd_session_destroy(foreign);
    amd_batch_destroy(batch);
    puts("ABI batch: EOF parcial, reuso, modelo, backlog, descontinuidade e encaminhamento verificados.");
    if (argc == 5) fault_test(argv[1], argv[2], argv[4]);
    return 0;
}

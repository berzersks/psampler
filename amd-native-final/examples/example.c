#include "amd_native.h"
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "amd-example LAB_ROOT MODELO_ONNX RUNTIME_OU_HIFEN < entrada.pcm16le\n");
        return 2;
    }
    amd_model *model = NULL;
    amd_session *session = NULL;
    if (amd_model_create(argv[1], argv[2], strcmp(argv[3], "-") == 0 ? NULL : argv[3], &model) != AMD_OK)
        return 1;
    const int prepared = amd_session_create(model, &session);
    amd_model_destroy(model);
    if (prepared != AMD_OK) return 1;

    amd_snapshot state = {0};
    int status = AMD_OK;
    while (!state.complete) {
        uint8_t bytes[AMD_PACKET_SAMPLES * 2];
        int16_t packet[AMD_PACKET_SAMPLES];
        const size_t size = fread(bytes, 1, sizeof(bytes), stdin);
        if (ferror(stdin) || size % 2) {
            amd_session_discontinuity(session);
            status = AMD_INVALID;
            break;
        }
        const unsigned samples = (unsigned)(size / 2);
        for (unsigned i = 0; i < samples; ++i) {
            const int sample = bytes[2*i] | (bytes[2*i + 1] << 8);
            packet[i] = (int16_t)(sample >= 32768 ? sample - 65536 : sample);
        }
        status = samples == AMD_PACKET_SAMPLES ? amd_session_submit(session, packet)
               : amd_session_finish(session, packet, samples);
        if (status >= AMD_OK) status = amd_session_work(session, NULL);
        amd_session_snapshot(session, &state);
        if (status < AMD_OK) break;
    }
    amd_session_snapshot(session, &state);
    printf("label=%u reason=%u samples=%u\n", (unsigned)state.label, (unsigned)state.reason, state.decision_samples);
    amd_session_destroy(session);
    return status < AMD_OK || !state.complete;
}

#define _POSIX_C_SOURCE 200809L
#include "../fingerprint_database.h"
#include "../pcm_core.h"
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SYMBOL_SAMPLES 480u
#define FIXTURE_BYTES (40u * SYMBOL_SAMPLES * 2u)

static unsigned random16(unsigned *seed)
{
    *seed = (25173u * *seed + 13849u) & 65535u;
    return *seed;
}

static void fixture(unsigned char *out, unsigned seed)
{
    for (unsigned symbol = 0; symbol < 40; ++symbol) {
        unsigned low = 12 + (2 * (random16(&seed) >> 8)) % 20;
        unsigned middle = 44 + (2 * (random16(&seed) >> 8)) % 20;
        unsigned high = 80 + (2 * (random16(&seed) >> 8)) % 24;
        for (unsigned i = 0; i < SYMBOL_SAMPLES; ++i) {
            double phase = 6.283185307179586 * i / 256;
            double envelope = fmin(1, fmin(i / 36.0, (479u - i) / 36.0));
            double sample = envelope * (4800 * sin(low * phase)
                + 4200 * cos(middle * phase) + 3800 * sin(high * phase));
            psampler_pcm16_write(out + 2 * (symbol * SYMBOL_SAMPLES + i), (int32_t) sample);
        }
    }
}

static fp_detector *new_detector(fp_database *bank, unsigned frame_ms)
{
    fp_detector *detector = malloc(fp_detector_size());
    fp_options options;
    fp_default_options(&options);
    assert(detector && fp_detector_init(detector, bank, frame_ms, &options));
    return detector;
}

static fp_match fragmented(fp_detector *detector, const unsigned char *pcm, size_t size, unsigned seed)
{
    fp_match match = {0};
    bool matched = false;
    for (size_t offset = 0; offset < size;) {
        size_t chunk = 1 + random16(&seed) % 997;
        if (chunk > size - offset) {
            chunk = size - offset;
        }
        int outcome = fp_detector_push(detector, pcm + offset, chunk, &match);
        if (outcome == 1) {
            assert(!matched);
            matched = true;
        } else {
            assert(outcome == 0);
        }
        offset += chunk;
    }
    assert(matched);
    return match;
}

static void fuzz_pcm(fp_detector *detector)
{
    unsigned seed = 928;
    unsigned char bytes[4097];
    for (unsigned run = 0; run < 1024; ++run) {
        fp_detector_reset(detector);
        for (unsigned step = 0; step < 8; ++step) {
            size_t size = random16(&seed) % sizeof(bytes);
            for (size_t i = 0; i < size; ++i) {
                bytes[i] = (unsigned char) (random16(&seed) >> 8);
            }
            assert(fp_detector_push(detector, bytes, size, NULL) == 0);
            if (step == 3) {
                fp_detector_answer(detector);
            }
            if (step == 5) {
                fp_detector_discontinuity(detector);
            }
            assert(fp_detector_state(detector).pending_bytes <= 1);
            assert(fp_detector_state(detector).window_samples < FP_WINDOW);
        }
    }
}

/* Recompute the CRC for structural fuzzing after the integrity preflight. */
static void repair_checksum(unsigned char *data, size_t length)
{
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length - 4; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0);
        }
    }
    crc ^= UINT32_MAX;
    for (unsigned i = 0; i < 4; ++i) {
        data[length - 4 + i] = (unsigned char) (crc >> (8 * i));
    }
}

static void fuzz_psdb(const unsigned char *valid, size_t length)
{
    FILE *file = tmpfile();
    assert(file);
    unsigned seed = 826;
    unsigned char *broken = malloc(length);
    assert(broken);
    for (unsigned run = 0; run < 512; ++run) {
        size_t size = length;
        memcpy(broken, valid, size);
        bool repaired = run % 4 == 3;
        if (run % 4 == 0) {
            size = random16(&seed) % length;
        } else if (run % 4 == 1) {
            broken[random16(&seed) % length] ^= 1u << (run % 8);
        } else if (repaired) {
            size_t changed = 64 + random16(&seed) % (length - 68);
            broken[changed] ^= 1u << (run % 8);
            repair_checksum(broken, length);
        } else {
            size = random16(&seed) % 256;
            for (size_t i = 0; i < size; ++i) {
                broken[i] = (unsigned char) (random16(&seed) >> 8);
            }
        }
        rewind(file);
        assert(fwrite(broken, 1, size, file) == size);
        assert(fflush(file) == 0 && ftruncate(fileno(file), (off_t) size) == 0);
        rewind(file);
        fp_database *parsed = NULL;
        fp_status status = fp_database_read(file, size, &parsed);
        if (repaired && status == FP_OK) {
            fp_database_stats stats = fp_database_get_stats(parsed);
            assert(stats.sealed && stats.signatures == 1 && stats.postings >= FP_MIN_EVIDENCE);
            fp_database_destroy(parsed);
        } else {
            assert(status == FP_FORMAT && parsed == NULL);
        }
    }
    fclose(file);
    free(broken);
}

/* The PHP validator writes size, phase, expected signature+1 (zero = no
 * match), elapsed ms as LE u32, then PCM. Replay through the sanitized core. */
static uint32_t read_le32(const unsigned char *p)
{
    return p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void replay_real(const char *database_path, const char *corpus_path)
{
    fp_database *bank = NULL;
    assert(fp_database_load(database_path, &bank) == FP_OK);
    fp_detector *detector = new_detector(bank, 20);
    FILE *file = fopen(corpus_path, "rb");
    assert(file);
    unsigned char header[16], pcm[320];
    unsigned recordings = 0;
    size_t n;
    while ((n = fread(header, 1, sizeof(header), file)) != 0) {
        assert(n == sizeof(header));
        unsigned remaining = read_le32(header);
        fp_detector_reset(detector);
        if (read_le32(header + 4)) {
            fp_detector_answer(detector);
        }
        unsigned signature = 0, elapsed = 0;
        while (remaining) {
            size_t bytes = remaining < sizeof(pcm) ? remaining : sizeof(pcm);
            assert(fread(pcm, 1, bytes, file) == bytes);
            fp_match event;
            int result = fp_detector_push(detector, pcm, bytes, &event);
            assert(result >= 0);
            if (result == 1) {
                assert(!signature);
                signature = event.signature + 1;
                elapsed = event.elapsed_ms;
            }
            remaining -= (unsigned) bytes;
        }
        assert(signature == read_le32(header + 8) && elapsed == read_le32(header + 12));
        ++recordings;
    }
    assert(!ferror(file) && recordings > 0);
    printf("Real PCM replays with identical signature and timing: %u\n", recordings);
    fclose(file);
    free(detector);
    fp_database_destroy(bank);
}

int main(int argc, char **argv)
{
    unsigned char pcm[FIXTURE_BYTES];
    fixture(pcm, 341);
    fp_database *bank = fp_database_create();
    assert(bank);
    assert(fp_database_add(bank, "ref", 3, pcm, sizeof(pcm), NULL, 0) == FP_OK);
    assert(fp_database_add(bank, "ref", 3, pcm, sizeof(pcm), NULL, 0) == FP_DUPLICATE);
    assert(fp_database_add(bank, "odd", 3, pcm, sizeof(pcm) - 1, NULL, 0) == FP_INVALID);
    assert(fp_database_seal(bank) == FP_OK && fp_database_seal(bank) == FP_OK);
    assert(fp_database_add(bank, "sealed", 6, pcm, sizeof(pcm), NULL, 0) == FP_STATE);

    fp_detector *a = new_detector(bank, 20);
    fp_detector *b = new_detector(bank, 60);
    fp_match one;
    assert(fp_detector_push(a, pcm, FP_MAX_PUSH + 1, NULL) == -1);
    assert(fp_detector_metrics(a)->samples_processed == 0);
    assert(fp_detector_push(a, pcm, sizeof(pcm), &one) == 1);
    fp_match split = fragmented(b, pcm, sizeof(pcm), 73);
    assert(one.signature == split.signature && one.elapsed_ms == split.elapsed_ms
        && one.score == split.score && one.alignment_offset_ms == split.alignment_offset_ms
        && one.distinct_hashes == split.distinct_hashes && one.matched_hashes == split.matched_hashes);
    assert(fp_detector_metrics(a)->samples_processed == fp_detector_metrics(b)->samples_processed);
    fuzz_pcm(b);

    char name[] = "/tmp/psampler-fingerprint-XXXXXX";
    int fd = mkstemp(name);
    assert(fd >= 0 && close(fd) == 0);
    assert(fp_database_save(bank, name) == FP_OK);
    fp_database *loaded = NULL;
    assert(fp_database_load(name, &loaded) == FP_OK);
    fp_detector *c = new_detector(loaded, 10);
    assert(fp_detector_push(c, pcm, sizeof(pcm), NULL) == 1);
    free(c);
    fp_database_destroy(loaded);
    FILE *file = fopen(name, "rb");
    assert(file && fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length > 256 && (unsigned long) length <= FP_MAX_FILE_BYTES);
    rewind(file);
    unsigned char *bytes = malloc((size_t) length);
    assert(bytes && fread(bytes, 1, (size_t) length, file) == (size_t) length);
    fclose(file);
    assert(unlink(name) == 0);
    fuzz_psdb(bytes, (size_t) length);
    free(bytes);
    free(a);
    free(b);
    fp_database_destroy(bank);
    assert(argc == 1 || argc == 3);
    if (argc == 3) {
        replay_real(argv[1], argv[2]);
    }
    puts("Fingerprint native suite OK");
    return 0;
}

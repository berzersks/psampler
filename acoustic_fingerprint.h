#ifndef PSAMPLER_ACOUSTIC_FINGERPRINT_H
#define PSAMPLER_ACOUSTIC_FINGERPRINT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FP_RATE 8000u
#define FP_WINDOW 256u
#define FP_HOP 160u
#define FP_MAX_PUSH 240000u
#define FP_MIN_REFERENCE 8000u
#define FP_MAX_REFERENCE (30u * FP_RATE)
#define FP_PEAKS 3u
#define FP_LOOKAHEAD 6u
#define FP_HASHES_PER_ANCHOR 27u
#define FP_FIRST_BIN 10u
#define FP_LAST_BIN 108u
#define FP_FREQ_QUANT 2u
#define FP_PAIR_HOP 2u
#define FP_HASH_BITS 26u
#define FP_MIN_EVIDENCE 12u
#define FP_EVIDENCE_CAPACITY 64u
#define FP_MAX_GAP_HOPS 30u
#define FP_MAX_EVIDENCE_HOPS 200u
#define FP_MIN_MATCH_MS 500u
#define FP_MAX_MATCH_MS 2000u
#define FP_MAX_PHASE_MS 120000u

typedef struct {
    float hann[FP_WINDOW];
    float cosine[FP_WINDOW / 2], sine[FP_WINDOW / 2];
    uint8_t reverse[FP_WINDOW];
} fp_spectral_plan;

typedef enum {
    FP_SPECTRUM_OK, FP_LOW_ENERGY, FP_LOW_BAND, FP_CONCENTRATED,
    FP_TOO_FEW_PEAKS, FP_PEAK_SPACING, FP_DIFFUSE, FP_SPECTRUM_REASONS
} fp_spectrum_reason;

typedef struct {
    uint8_t band_bin[4], level[4];
    bool voiced;
    uint8_t reason;
    uint8_t bin[FP_PEAKS];
    bool valid;
} fp_peaks;

typedef struct {
    int16_t samples[FP_WINDOW];
    fp_peaks history[FP_LOOKAHEAD + 1];
    unsigned filled, windows;
    bool unchanged_pair, valid_pair;
} fp_extractor;

void fp_spectral_init(fp_spectral_plan *plan);
void fp_extractor_reset(fp_extractor *extractor);
/* Call with exactly one full window in samples. Retains the overlap. Returns
 * hashes for the anchor 6 hops behind the window, in a deterministic order. */
unsigned fp_extract_window(fp_extractor *extractor, const fp_spectral_plan *plan,
    uint32_t hashes[FP_HASHES_PER_ANCHOR]);
bool fp_hash_valid(uint32_t hash);

typedef struct fp_database fp_database;
typedef struct fp_detector fp_detector;

typedef struct {
    uint32_t max_pre_answer_ms, max_post_answer_ms, min_match_ms;
    double min_match_score;
} fp_options;

typedef struct {
    uint64_t samples_processed, fft_windows_processed, hashes_generated;
    uint64_t hashes_discarded, index_lookups, candidate_comparisons;
    uint64_t matches_found, ambiguous_matches, discontinuities, work_limit_hits;
    uint64_t spectrum[FP_SPECTRUM_REASONS], band_anchors, stationary_anchors, unavailable_pairs;
    uint64_t common_hash_windows, insufficient_span_windows, insufficient_evidence_windows, insufficient_score_windows, unaligned_windows;
    unsigned active_candidates, peak_active_candidates;
} fp_metrics;

typedef struct {
    unsigned signature, distinct_hashes, matched_hashes;
    unsigned matched_duration_ms, match_start_ms, elapsed_ms, post_answer_ms;
    int alignment_offset_ms;
    double score;
    bool post_answer;
} fp_match;

typedef struct {
    unsigned pre_answer_ms, post_answer_ms, pending_bytes, window_samples;
    bool answered, exhausted, matched, ambiguous;
} fp_state;

void fp_default_options(fp_options *options);
size_t fp_detector_size(void);
/* Storage of fp_detector_size() bytes aligned for malloc; DB outlives detector. */
bool fp_detector_init(fp_detector *detector, const fp_database *database,
    unsigned frame_ms, const fp_options *options);
void fp_detector_reset(fp_detector *detector);
void fp_detector_answer(fp_detector *detector);
void fp_detector_discontinuity(fp_detector *detector);
/* -1 invalid input, 0 no event, 1 new match. Match output is optional. */
int fp_detector_push(fp_detector *detector, const unsigned char *pcm, size_t size,
    fp_match *match);
fp_state fp_detector_state(const fp_detector *detector);
const fp_metrics *fp_detector_metrics(const fp_detector *detector);
unsigned fp_detector_frame_ms(const fp_detector *detector);
const fp_match *fp_detector_match(const fp_detector *detector);

#endif

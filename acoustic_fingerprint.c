#include "acoustic_fingerprint.h"
#include "fingerprint_database.h"
#include "pcm_core.h"
#include <string.h>

#define FP_CANDIDATES 88u
#define FP_VOTE_SLOTS 1024u
#define FP_VOTE_PROBES 16u
#define FP_MAX_VOTES (FP_HASHES_PER_ANCHOR * FP_MAX_POSTINGS_PER_HASH)
#define FP_LOCAL_HITS 3u
#define FP_UNCORROBORATED_GAP_HOPS 5u
#define FP_RIVAL_FRESHNESS 5u
#define FP_SCORE_MARGIN 0.10

typedef struct {
    uint32_t hashes[FP_EVIDENCE_CAPACITY];
    int offset;
    uint16_t signature, first, last, last_reference, matched_hashes;
    uint8_t count, exact_positions;
} fp_candidate;

typedef struct {
    uint32_t key, mask;
} fp_vote;

struct fp_detector {
    const fp_database *database;
    fp_options options;
    fp_extractor extractor;
    fp_candidate candidates[FP_CANDIDATES];
    fp_metrics metrics;
    fp_match match;
    unsigned pre_samples, post_samples, segment_start, frame_ms, ambiguous_at;
    unsigned char low_byte;
    bool pending, answered, exhausted, matched, ambiguous;
};

_Static_assert(FP_HASHES_PER_ANCHOR <= 32, "one bit per landmark");
_Static_assert(FP_MAX_VOTES < FP_VOTE_SLOTS, "vote workspace must accommodate per-hash limits");
_Static_assert(sizeof(fp_detector) <= 32 * 1024, "fingerprint detector exceeds its state budget");
_Static_assert(2 * FP_MAX_PHASE_MS / 20 < UINT16_MAX, "anchor position must fit uint16_t");

void fp_default_options(fp_options *options)
{
    *options = (fp_options) {45000, 10000, FP_MIN_MATCH_MS, 0.60};
}

size_t fp_detector_size(void)
{
    return sizeof(fp_detector);
}

bool fp_detector_init(fp_detector *detector, const fp_database *database,
    unsigned frame_ms, const fp_options *options)
{
    if (!database || !fp_database_get_stats(database).sealed || !options
            || (frame_ms != 10 && frame_ms != 20 && frame_ms != 30 && frame_ms != 40 && frame_ms != 60)
            || !options->max_pre_answer_ms || options->max_pre_answer_ms > FP_MAX_PHASE_MS
            || !options->max_post_answer_ms || options->max_post_answer_ms > FP_MAX_PHASE_MS
            || options->min_match_ms < FP_MIN_MATCH_MS || options->min_match_ms > FP_MAX_MATCH_MS
            || !(options->min_match_score > 0 && options->min_match_score <= 1)) {
        return false;
    }
    memset(detector, 0, sizeof(*detector));
    detector->database = database;
    detector->options = *options;
    detector->frame_ms = frame_ms;
    return true;
}

void fp_detector_reset(fp_detector *detector)
{
    fp_options options = detector->options;
    fp_detector_init(detector, detector->database, detector->frame_ms, &options);
}

static void fp_clear_candidates(fp_detector *detector)
{
    detector->metrics.active_candidates = 0;
    detector->ambiguous = false;
}

static void fp_new_segment(fp_detector *detector)
{
    fp_clear_candidates(detector);
    fp_extractor_reset(&detector->extractor);
    detector->pending = false;
    detector->segment_start = (unsigned) detector->metrics.samples_processed;
}

void fp_detector_answer(fp_detector *detector)
{
    if (!detector->answered) {
        detector->answered = true;
        /* Exhausting pre-answer already discarded partial evidence. */
        detector->exhausted = false;
    }
}

void fp_detector_discontinuity(fp_detector *detector)
{
    ++detector->metrics.discontinuities;
    fp_new_segment(detector);
}

static uint32_t fp_vote_key(unsigned signature, unsigned reference)
{
    return ((signature + 1) << 16) | reference;
}

static unsigned fp_vote_slot(const fp_vote *votes, uint32_t key)
{
    uint32_t mixed = key ^ (key >> 16);
    mixed *= UINT32_C(0x85ebca6b);
    unsigned slot = mixed >> 22;
    for (unsigned i = 0; i < FP_VOTE_PROBES; ++i) {
        if (!votes[slot].key || votes[slot].key == key) {
            return slot;
        }
        slot = (slot + 1) & (FP_VOTE_SLOTS - 1);
    }
    return FP_VOTE_SLOTS;
}

static unsigned fp_popcount(uint32_t n)
{
    n -= (n >> 1) & UINT32_C(0x55555555);
    n = (n & UINT32_C(0x33333333)) + ((n >> 2) & UINT32_C(0x33333333));
    n = (n + (n >> 4)) & UINT32_C(0x0f0f0f0f);
    return (n * UINT32_C(0x01010101)) >> 24;
}

/* Credit at most one previously unused hash per independent pair of positions. */
static void fp_credit(fp_candidate *candidate, unsigned anchor, unsigned reference, uint32_t mask,
    const uint32_t *hashes, unsigned count, bool exact)
{
    if (candidate->count == FP_EVIDENCE_CAPACITY || (candidate->count
            && (anchor < candidate->last + 2u || reference < candidate->last_reference + 2u))) {
        return;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!(mask & (UINT32_C(1) << i))) {
            continue;
        }
        unsigned used = 0;
        while (used < candidate->count && candidate->hashes[used] != hashes[i]) {
            ++used;
        }
        if (used == candidate->count) {
            if (!used) {
                candidate->first = (uint16_t) anchor;
            }
            candidate->last = (uint16_t) anchor;
            candidate->last_reference = (uint16_t) reference;
            candidate->hashes[candidate->count++] = hashes[i];
            candidate->exact_positions += exact;
            candidate->matched_hashes += (uint16_t) fp_popcount(mask);
            return;
        }
    }
}

static unsigned fp_duration(const fp_candidate *candidate)
{
    return (candidate->last - candidate->first + 1u) * 20u;
}

static double fp_score(const fp_candidate *candidate)
{
    return (double) candidate->count / (1u + (candidate->last - candidate->first) / 2u);
}

static bool fp_better(const fp_candidate *a, const fp_candidate *b)
{
    if (!b || fp_score(a) != fp_score(b)) {
        return !b || fp_score(a) > fp_score(b);
    }
    if (a->count != b->count) {
        return a->count > b->count;
    }
    if (a->exact_positions != b->exact_positions) {
        return a->exact_positions > b->exact_positions;
    }
    if (a->signature != b->signature) {
        return a->signature < b->signature;
    }
    return a->offset < b->offset;
}

static void fp_confirm(fp_detector *detector, unsigned anchor)
{
    const fp_candidate *best = NULL;
    unsigned count = detector->metrics.active_candidates;
    bool aligned = false, distinct = false, enough = false;
    for (unsigned i = 0; i < count; ++i) {
        const fp_candidate *candidate = &detector->candidates[i];
        if (candidate->last != anchor) {
            continue;
        }
        aligned = true;
        if (candidate->count < FP_MIN_EVIDENCE) {
            continue;
        }
        distinct = true;
        if (fp_duration(candidate) < detector->options.min_match_ms) {
            continue;
        }
        enough = true;
        if (fp_score(candidate) >= detector->options.min_match_score
                && fp_better(candidate, best)) {
            best = candidate;
        }
    }
    bool ambiguous = false;
    if (best) {
        for (unsigned i = 0; i < count; ++i) {
            const fp_candidate *other = &detector->candidates[i];
            if (other->signature != best->signature && anchor - other->last <= FP_RIVAL_FRESHNESS
                    && 4u * other->count >= 3u * best->count
                    && 4u * fp_duration(other) >= 3u * fp_duration(best)
                    && fp_score(other) >= fp_score(best) - FP_SCORE_MARGIN
                    && !fp_same_group(detector->database, best->signature, other->signature)) {
                ambiguous = true;
                break;
            }
        }
    }
    /* Keep the ambiguity visible between credited positions, but reevaluate
     * before any later confirmation. */
    if (!best) {
        detector->metrics.unaligned_windows += !aligned;
        detector->metrics.insufficient_evidence_windows += aligned && !distinct;
        detector->metrics.insufficient_span_windows += distinct && !enough;
        detector->metrics.insufficient_score_windows += enough;
        return;
    }
    if (ambiguous) {
        detector->metrics.ambiguous_matches += !detector->ambiguous;
        detector->ambiguous = true;
        detector->ambiguous_at = anchor;
        return;
    }
    detector->ambiguous = false;
    unsigned start = detector->segment_start + best->first * FP_HOP;
    int offset = (int) detector->segment_start + best->offset * (int) FP_HOP;
    detector->match = (fp_match) {
        .signature = best->signature,
        .distinct_hashes = best->count,
        .matched_hashes = best->matched_hashes,
        .matched_duration_ms = fp_duration(best),
        .match_start_ms = start / 8u,
        .elapsed_ms = (unsigned) (detector->metrics.samples_processed / 8u),
        .post_answer_ms = detector->post_samples / 8u,
        .alignment_offset_ms = offset / 8,
        .score = fp_score(best),
        .post_answer = detector->answered
    };
    detector->matched = true;
    ++detector->metrics.matches_found;
    fp_clear_candidates(detector);
}

static void fp_expire(fp_detector *detector, unsigned anchor)
{
    unsigned count = detector->metrics.active_candidates;
    for (unsigned i = 0; i < count;) {
        fp_candidate *candidate = &detector->candidates[i];
        /* An isolated collision must earn a second independent credit quickly
         * before it can keep a slot during a longer interruption. */
        unsigned max_gap = candidate->count == 1 ? FP_UNCORROBORATED_GAP_HOPS : FP_MAX_GAP_HOPS;
        if (anchor - candidate->last > max_gap || anchor - candidate->first >= FP_MAX_EVIDENCE_HOPS) {
            *candidate = detector->candidates[--count];
        } else {
            ++i;
        }
    }
    detector->metrics.active_candidates = count;
    if (!count || (detector->ambiguous && anchor - detector->ambiguous_at > FP_RIVAL_FRESHNESS)) {
        detector->ambiguous = false;
    }
}

static bool fp_collect_votes(fp_detector *detector, fp_vote *votes, uint16_t *occupied,
    unsigned *occupied_count, const uint32_t *hashes, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned postings;
        bool common;
        const fp_posting *found = fp_database_lookup(detector->database, hashes[i], &postings, &common);
        ++detector->metrics.index_lookups;
        detector->metrics.hashes_discarded += common;
        for (unsigned j = 0; j < postings; ++j) {
            ++detector->metrics.candidate_comparisons;
            uint32_t key = fp_vote_key(found[j].signature, found[j].frame);
            unsigned slot = fp_vote_slot(votes, key);
            if (slot == FP_VOTE_SLOTS) {
                return false;
            }
            if (!votes[slot].key) {
                occupied[(*occupied_count)++] = (uint16_t) slot;
                votes[slot].key = key;
            }
            votes[slot].mask |= UINT32_C(1) << i;
        }
    }
    return true;
}

static void fp_update_candidate(fp_candidate *candidate, unsigned anchor, const fp_vote *votes,
    const uint32_t *hashes, unsigned count)
{
    static const int jitter[] = {0, -1, 1};
    int predicted = (int) anchor - candidate->offset;
    for (unsigned i = 0; i < sizeof(jitter) / sizeof(jitter[0]); ++i) {
        int reference = predicted + jitter[i];
        if (reference < 0 || reference > UINT16_MAX || reference < candidate->last_reference + 2) {
            continue;
        }
        unsigned slot = fp_vote_slot(votes, fp_vote_key(candidate->signature, (unsigned) reference));
        if (slot == FP_VOTE_SLOTS || fp_popcount(votes[slot].mask) < FP_LOCAL_HITS) {
            continue;
        }
        fp_credit(candidate, anchor, (unsigned) reference, votes[slot].mask, hashes, count, i == 0);
        if (candidate->last == anchor) {
            return;
        }
    }
}

static bool fp_apply_votes(fp_detector *detector, unsigned anchor, const uint32_t *hashes, unsigned count)
{
    fp_vote votes[FP_VOTE_SLOTS] = {{0}};
    uint16_t occupied[FP_MAX_VOTES];
    unsigned occupied_count = 0;
    if (!fp_collect_votes(detector, votes, occupied, &occupied_count, hashes, count)) {
        return false;
    }

    unsigned active = detector->metrics.active_candidates;
    for (unsigned i = 0; i < active; ++i) {
        fp_candidate *candidate = &detector->candidates[i];
        if (anchor >= candidate->last + 2u && candidate->count < FP_EVIDENCE_CAPACITY) {
            fp_update_candidate(candidate, anchor, votes, hashes, count);
        }
    }
    for (unsigned i = 0; i < occupied_count; ++i) {
        const fp_vote *vote = &votes[occupied[i]];
        if (fp_popcount(vote->mask) < FP_LOCAL_HITS) {
            continue;
        }
        unsigned signature = (vote->key >> 16) - 1;
        unsigned reference = vote->key & UINT16_MAX;
        int offset = (int) anchor - (int) reference;
        unsigned found = 0;
        while (found < active && (detector->candidates[found].signature != signature
                || detector->candidates[found].offset != offset)) {
            ++found;
        }
        if (found != active) {
            continue;
        }
        if (active == FP_CANDIDATES) {
            detector->metrics.peak_active_candidates = FP_CANDIDATES;
            return false;
        }
        fp_candidate *candidate = &detector->candidates[active++];
        candidate->signature = (uint16_t) signature;
        candidate->offset = offset;
        candidate->count = 0;
        candidate->matched_hashes = 0;
        candidate->exact_positions = 0;
        fp_credit(candidate, anchor, reference, vote->mask, hashes, count, true);
    }
    detector->metrics.active_candidates = active;
    if (active > detector->metrics.peak_active_candidates) {
        detector->metrics.peak_active_candidates = active;
    }
    return true;
}

static void fp_process_window(fp_detector *detector)
{
    uint32_t hashes[FP_HASHES_PER_ANCHOR];
    unsigned frame = detector->extractor.windows;
    unsigned count = fp_extract_window(&detector->extractor, fp_database_plan(detector->database), hashes);
    ++detector->metrics.fft_windows_processed;
    ++detector->metrics.spectrum[detector->extractor.history[frame % (FP_LOOKAHEAD + 1)].reason];
    if (frame >= FP_LOOKAHEAD && !count) {
        detector->metrics.stationary_anchors += detector->extractor.unchanged_pair;
        detector->metrics.unavailable_pairs += !detector->extractor.valid_pair;
    }
    if (frame < FP_LOOKAHEAD) {
        return;
    }
    unsigned anchor = frame - FP_LOOKAHEAD;
    fp_expire(detector, anchor);
    detector->metrics.hashes_generated += count;
    detector->metrics.band_anchors += count && (hashes[0] >> 24) == 3;
    if (count < FP_LOCAL_HITS) {
        return;
    }
    uint64_t discarded = detector->metrics.hashes_discarded;
    bool completed = fp_apply_votes(detector, anchor, hashes, count);
    detector->metrics.common_hash_windows += detector->metrics.hashes_discarded != discarded;
    if (!completed) {
        ++detector->metrics.work_limit_hits;
        fp_clear_candidates(detector);
        return;
    }
    fp_confirm(detector, anchor);
}

int fp_detector_push(fp_detector *detector, const unsigned char *pcm, size_t size, fp_match *match)
{
    if (size > FP_MAX_PUSH || (size && !pcm)) {
        return -1;
    }
    if (!size || detector->matched || detector->exhausted) {
        return 0;
    }
    unsigned *processed = detector->answered ? &detector->post_samples : &detector->pre_samples;
    unsigned limit_ms = detector->answered ? detector->options.max_post_answer_ms
        : detector->options.max_pre_answer_ms;
    unsigned available = limit_ms * 8u - *processed;

    while (size) {
        unsigned take = FP_WINDOW - detector->extractor.filled;
        if (take > available) {
            take = available;
        }
        size_t complete = (size + detector->pending) / 2;
        if (take > complete) {
            take = (unsigned) complete;
        }
        if (!take) {
            detector->low_byte = *pcm;
            detector->pending = true;
            break;
        }
        int16_t *destination = detector->extractor.samples + detector->extractor.filled;
        unsigned i = 0;
        if (detector->pending) {
            unsigned char joined[] = {detector->low_byte, *pcm++};
            destination[i++] = (int16_t) psampler_pcm16_read(joined);
            --size;
            detector->pending = false;
        }
        for (; i < take; ++i, pcm += 2, size -= 2) {
            destination[i] = (int16_t) psampler_pcm16_read(pcm);
        }
        detector->extractor.filled += take;
        detector->metrics.samples_processed += take;
        *processed += take;
        available -= take;
        if (detector->extractor.filled == FP_WINDOW) {
            fp_process_window(detector);
            if (detector->matched) {
                if (match) {
                    *match = detector->match;
                }
                return 1;
            }
        }
        if (!available) {
            detector->exhausted = true;
            fp_new_segment(detector);
            break;
        }
    }
    return 0;
}

fp_state fp_detector_state(const fp_detector *detector)
{
    return (fp_state) {
        .pre_answer_ms = detector->pre_samples / 8u,
        .post_answer_ms = detector->post_samples / 8u,
        .pending_bytes = detector->pending,
        .window_samples = detector->extractor.filled,
        .answered = detector->answered,
        .exhausted = detector->exhausted,
        .matched = detector->matched,
        .ambiguous = detector->ambiguous
    };
}

const fp_metrics *fp_detector_metrics(const fp_detector *detector)
{
    return &detector->metrics;
}

unsigned fp_detector_frame_ms(const fp_detector *detector)
{
    return detector->frame_ms;
}

const fp_match *fp_detector_match(const fp_detector *detector)
{
    return detector->matched ? &detector->match : NULL;
}

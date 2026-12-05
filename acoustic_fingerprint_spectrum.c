#include "acoustic_fingerprint.h"
#include <math.h>

void fp_spectral_init(fp_spectral_plan *plan)
{
    const double tau = 6.28318530717958647693;
    for (unsigned i = 0; i < FP_WINDOW; ++i) {
        unsigned reversed = 0;
        for (unsigned bits = i, width = FP_WINDOW; width > 1; width >>= 1, bits >>= 1) {
            reversed = (reversed << 1) | (bits & 1u);
        }
        plan->reverse[i] = (uint8_t) reversed;
        plan->hann[i] = (float) (0.5 - 0.5 * cos(tau * i / (FP_WINDOW - 1)));
    }
    for (unsigned i = 0; i < FP_WINDOW / 2; ++i) {
        plan->cosine[i] = (float) cos(tau * i / FP_WINDOW);
        plan->sine[i] = (float) -sin(tau * i / FP_WINDOW);
    }
}

static fp_peaks fp_spectrum(const int16_t *samples, const fp_spectral_plan *plan)
{
    fp_peaks peaks = {0};
    int32_t sum = 0;
    int64_t squares = 0;
    for (unsigned i = 0; i < FP_WINDOW; ++i) {
        int32_t sample = samples[i];
        sum += sample;
        squares += sample * sample;
    }
    /* AC RMS below 64 PCM units, about -54 dBFS. */
    if (FP_WINDOW * squares - (int64_t) sum * sum < (int64_t) FP_WINDOW * FP_WINDOW * 4096) {
        peaks.reason = FP_LOW_ENERGY;
        return peaks;
    }

    float real[FP_WINDOW], imag[FP_WINDOW] = {0};
    float mean = (float) sum / FP_WINDOW;
    for (unsigned i = 0; i < FP_WINDOW; ++i) {
        real[plan->reverse[i]] = (samples[i] - mean) * plan->hann[i];
    }
    for (unsigned width = 2; width <= FP_WINDOW; width *= 2) {
        unsigned half = width / 2, step = FP_WINDOW / width;
        for (unsigned base = 0; base < FP_WINDOW; base += width) {
            for (unsigned j = 0; j < half; ++j) {
                unsigned left = base + j, right = left + half, twiddle = j * step;
                float r = real[right] * plan->cosine[twiddle] - imag[right] * plan->sine[twiddle];
                float q = real[right] * plan->sine[twiddle] + imag[right] * plan->cosine[twiddle];
                real[right] = real[left] - r;
                imag[right] = imag[left] - q;
                real[left] += r;
                imag[left] += q;
            }
        }
    }

    float powers[FP_WINDOW / 2 + 1], all = 0, in_band = 0, strongest = 0;
    for (unsigned k = 1; k <= FP_WINDOW / 2; ++k) {
        float power = real[k] * real[k] + imag[k] * imag[k];
        all += power;
        powers[k] = power;
        if (k >= FP_FIRST_BIN && k <= FP_LAST_BIN) {
            in_band += power;
            if (power > strongest) {
                strongest = power;
            }
        }
    }

    /* Four roughly octave-wide bands include the fundamental below 300 Hz.
     * Select one peak per band independently of its absolute gain. */
    static const unsigned edges[] = {3, 11, 23, 46, 109};
    float maximum = 0, bands[4];
    unsigned dominant = 0;
    for (unsigned b = 0; b < 4; ++b) {
        unsigned peak = edges[b];
        float total = 0;
        for (unsigned k = edges[b]; k < edges[b + 1]; ++k) {
            total += powers[k];
            if (powers[k] > powers[peak]) {
                peak = k;
            }
        }
        bands[b] = total;
        peaks.band_bin[b] = (uint8_t) ((peak - edges[b]) * 8 / (edges[b + 1] - edges[b]));
        if (powers[peak] > maximum) {
            maximum = powers[peak];
            dominant = peak;
        }
    }
    if (dominant && maximum > all * 0.075f
            && powers[dominant - 1] + maximum + powers[dominant + 1] < all * 0.95f) {
        peaks.voiced = true;
        for (unsigned b = 0; b < 4; ++b) {
            float power = bands[b];
            unsigned level = 0;
            while (level < 7 && power < all * 0.5f) {
                power *= 2;
                ++level;
            }
            peaks.level[b] = (uint8_t) level;
        }
    }

    if (in_band < all * 0.35f || strongest > in_band * 0.62f) {
        peaks.reason = in_band < all * 0.35f ? FP_LOW_BAND : FP_CONCENTRATED;
        return peaks;
    }
    bool excluded[FP_LAST_BIN + 1] = {0};
    float minimum = strongest * 0.055f, selected = 0;
    for (unsigned p = 0; p < FP_PEAKS; ++p) {
        unsigned best = 0;
        float best_power = minimum;
        for (unsigned k = FP_FIRST_BIN; k <= FP_LAST_BIN; ++k) {
            if (!excluded[k] && powers[k] > best_power && powers[k] > powers[k - 1]
                    && powers[k] >= powers[k + 1]) {
                best = k;
                best_power = powers[k];
            }
        }
        if (!best) {
            unsigned local = 0;
            for (unsigned k = FP_FIRST_BIN; k <= FP_LAST_BIN; ++k) {
                local += powers[k] > minimum && powers[k] > powers[k - 1] && powers[k] >= powers[k + 1];
            }
            peaks.reason = local < FP_PEAKS ? FP_TOO_FEW_PEAKS : FP_PEAK_SPACING;
            return peaks;
        }
        peaks.bin[p] = (uint8_t) (best / FP_FREQ_QUANT);
        selected += best_power;
        /* Suppress neighboring lobes and keep peaks at least 4 FFT bins apart. */
        for (unsigned k = best > FP_FIRST_BIN + 3 ? best - 3 : FP_FIRST_BIN;
                k <= FP_LAST_BIN && k <= best + 3; ++k) {
            excluded[k] = true;
        }
    }
    if (selected < in_band * 0.27f) {
        peaks.reason = FP_DIFFUSE;
        return peaks;
    }
    unsigned i = 1;
    while (i < FP_PEAKS) {
        if (i && peaks.bin[i - 1] > peaks.bin[i]) {
            uint8_t earlier = peaks.bin[i - 1];
            peaks.bin[i - 1] = peaks.bin[i];
            peaks.bin[i] = earlier;
            --i;
        } else {
            ++i;
        }
    }
    peaks.valid = true;
    return peaks;
}

/* Both spectra need a peak with no counterpart within one quantized bin. */
static bool fp_peaks_changed(const fp_peaks *from, const fp_peaks *to)
{
    for (unsigned i = 0; i < FP_PEAKS; ++i) {
        bool near = false;
        for (unsigned j = 0; j < FP_PEAKS; ++j) {
            int distance = (int) from->bin[i] - (int) to->bin[j];
            near |= distance >= -1 && distance <= 1;
        }
        if (!near) {
            return true;
        }
    }
    return false;
}

bool fp_hash_valid(uint32_t hash)
{
    if ((hash >> 24) == 3) {
        /* Projection, two 2-bit levels, two fine and two coarse peak bins. */
        return ((hash >> 18) & 63u) < 18 && !(hash & ((4u << 15) | (4u << 12)
            | (4u << 6) | (4u << 3)));
    }
    unsigned a = hash & 63u, b = (hash >> 6) & 63u;
    unsigned c = (hash >> 12) & 63u, d = (hash >> 18) & 63u;
    return (hash >> 24) < 3 && a >= FP_FIRST_BIN / FP_FREQ_QUANT
        && b <= FP_LAST_BIN / FP_FREQ_QUANT && b >= a + 2
        && c >= FP_FIRST_BIN / FP_FREQ_QUANT && d <= FP_LAST_BIN / FP_FREQ_QUANT && d >= c + 2;
}

void fp_extractor_reset(fp_extractor *extractor)
{
    extractor->filled = 0;
    extractor->windows = 0;
}

/* Match trajectories of two frequency bands and their relative energy.
 * Different projections can survive different channel perturbations. */
static unsigned fp_band_hashes(fp_extractor *extractor, unsigned frame, uint32_t *hashes)
{
    const unsigned ring = FP_LOOKAHEAD + 1;
    const fp_peaks *from = &extractor->history[frame % ring];
    unsigned count = 0;
    if (!from->voiced) {
        return 0;
    }
    for (unsigned d = 0; d < 3; ++d) {
        const fp_peaks *to = &extractor->history[(frame + (d + 1) * FP_PAIR_HOP) % ring];
        if (!to->voiced) {
            continue;
        }
        extractor->valid_pair = true;
        unsigned change = 0;
        for (unsigned b = 0; b < 4; ++b) {
            int delta = (int) from->level[b] - to->level[b];
            change += (unsigned) (delta < 0 ? -delta : delta);
        }
        if (change < 2) {
            extractor->unchanged_pair = true;
            continue;
        }
        unsigned projection = d * 6;
        for (unsigned a = 0; a < 3; ++a) {
            for (unsigned b = a + 1; b < 4; ++b, ++projection) {
                hashes[count++] = (3u << 24) | (projection << 18)
                    | ((uint32_t) (from->level[a] / 2) << 15) | ((uint32_t) (to->level[b] / 2) << 12)
                    | ((uint32_t) from->band_bin[a] << 9) | ((uint32_t) (from->band_bin[b] / 2) << 6)
                    | ((uint32_t) (to->band_bin[a] / 2) << 3) | to->band_bin[b];
            }
        }
    }
    return count;
}

unsigned fp_extract_window(fp_extractor *extractor, const fp_spectral_plan *plan,
    uint32_t hashes[FP_HASHES_PER_ANCHOR])
{
    const unsigned ring_size = FP_LOOKAHEAD + 1;
    unsigned frame = extractor->windows++;
    extractor->unchanged_pair = extractor->valid_pair = false;
    extractor->history[frame % ring_size] = fp_spectrum(extractor->samples, plan);
    for (unsigned i = 0; i < FP_WINDOW - FP_HOP; ++i) {
        extractor->samples[i] = extractor->samples[i + FP_HOP];
    }
    extractor->filled = FP_WINDOW - FP_HOP;
    if (frame < FP_LOOKAHEAD) {
        return 0;
    }

    unsigned anchor_frame = frame - FP_LOOKAHEAD;
    const fp_peaks *anchor = &extractor->history[anchor_frame % ring_size];
    unsigned count = 0;
    if (!anchor->valid) {
        return fp_band_hashes(extractor, anchor_frame, hashes);
    }
    for (unsigned delta = 0; delta < 3; ++delta) {
        const fp_peaks *target = &extractor->history[(anchor_frame + FP_PAIR_HOP * (delta + 1)) % ring_size];
        if (!target->valid) {
            continue;
        }
        extractor->valid_pair = true;
        if (!fp_peaks_changed(anchor, target) || !fp_peaks_changed(target, anchor)) {
            extractor->unchanged_pair = true;
            continue;
        }
        for (unsigned a = 0; a < FP_PEAKS - 1; ++a) {
            for (unsigned b = a + 1; b < FP_PEAKS; ++b) {
                for (unsigned c = 0; c < FP_PEAKS - 1; ++c) {
                    for (unsigned d = c + 1; d < FP_PEAKS; ++d) {
                        hashes[count++] = anchor->bin[a] | ((uint32_t) anchor->bin[b] << 6)
                            | ((uint32_t) target->bin[c] << 12) | ((uint32_t) target->bin[d] << 18)
                            | ((uint32_t) delta << 24);
                    }
                }
            }
        }
    }
    return count ? count : fp_band_hashes(extractor, anchor_frame, hashes);
}

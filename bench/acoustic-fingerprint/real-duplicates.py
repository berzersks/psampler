"""Offline PCM copy audit. No transcript or engine score is used to align copies."""
import json
import sys
import wave
import numpy as np


def pcm(row):
    with wave.open(row["path"], "rb") as reader:
        return np.frombuffer(reader.readframes(reader.getnframes()), dtype="<i2")


class Signal:
    def __init__(self, raw):
        self.raw = raw
        # Box filter before decimation. Refine every proposed lag at 8 kHz.
        self.low = raw[:len(raw) // 4 * 4].reshape(-1, 4).mean(axis=1)
        self.energy = np.r_[0., np.cumsum(self.low ** 2)]
        self.transforms = {}

    def fft(self, n):
        if n not in self.transforms:
            self.transforms[n] = np.fft.rfft(self.low, n)
        return self.transforms[n]


def compare(a, b, excerpt):
    na, nb = len(a.low), len(b.low)
    if min(na, nb) < 200 or (not excerpt and min(na, nb) < .90 * max(na, nb)):
        return None
    required = int(np.ceil(.90 * (na if excerpt else max(na, nb))))
    if min(na, nb) < required:
        return None
    n = 1 << (na + nb - 1).bit_length()
    # lag = start of a relative to b. Require substantial time AND energy coverage.
    lag = np.arange(required - na, nb - required + 1)
    start = np.maximum(0, -lag)
    stop = np.minimum(na, nb - lag)
    ea = a.energy[stop] - a.energy[start]
    eb = b.energy[stop + lag] - b.energy[start + lag]
    valid = (ea >= max(1, .9 * a.energy[-1])) & (eb > 0)
    if not excerpt:
        valid &= eb >= .9 * b.energy[-1]
    if not np.any(valid):
        return None
    cross = np.fft.irfft(b.fft(n) * a.fft(n).conj(), n)
    score = np.where(valid, abs(cross[lag]) / np.sqrt(np.maximum(1., ea * eb)), 0)
    peak = score.argmax()
    if score[peak] < .88:
        return None
    best = 0.
    bestlag = 0
    for delay in range(4 * lag[peak] - 4, 4 * lag[peak] + 5):
        lo, hi = max(0, -delay), min(len(a.raw), len(b.raw) - delay)
        x = a.raw[lo:hi].astype(np.float64)
        y = b.raw[lo + delay:hi + delay].astype(np.float64)
        corr = abs(x @ y) / max(1., np.linalg.norm(x) * np.linalg.norm(y))
        if corr > best:
            best, bestlag = corr, delay
    if best >= .98:
        lo, hi = max(0, -bestlag), min(len(a.raw), len(b.raw) - bestlag)
        hi = lo + (hi - lo) // 320 * 320
        x = a.raw[lo:hi].reshape(-1, 320).astype(np.float64)
        y = b.raw[lo + bestlag:hi + bestlag].reshape(-1, 320).astype(np.float64)
        ex, ey = (x*x).sum(axis=1), (y*y).sum(axis=1)
        active = (ex > 320 * 64**2) | (ey > 320 * 64**2)
        local = abs((x*y).sum(axis=1)) / np.sqrt(np.maximum(1., ex*ey))
        if np.any(active):
            fraction = float(np.mean(local[active] >= .90))
            if fraction >= .90:
                return {"correlation": round(float(best), 6), "lag_samples": int(bestlag),
                        "active_window_agreement": round(fraction, 6)}
    return None


def main(manifest, references):
    with open(manifest) as f:
        rows = json.load(f)
    with open(references) as f:
        refs = json.load(f)
    signals = {k: Signal(pcm(r)) for k, r in rows.items()}
    tests = [k for k, r in rows.items() if r["partition"] == "test"]
    pairs = []
    for k, r in rows.items():
        if r["partition"] != "dev":
            continue
        selected = k in refs["selected"]
        if selected:
            ref = refs["candidates"][k]
            start = ref["start_ms"] * 8
            clip = Signal(signals[k].raw[start:start + ref["samples"]])
        for t in tests:
            kind = None
            details = {}
            if r["sha"] == rows[t]["sha"]:
                kind = "exact_pcm"
            else:
                details = compare(signals[k], signals[t], False)
                if details:
                    kind = "near_capture"
                elif selected:
                    details = compare(clip, signals[t], True)
                    if details:
                        kind = "near_registered_excerpt"
            if kind:
                pairs.append(dict(dev=k, test=t, selected=selected, kind=kind, **details))
    print(json.dumps(pairs))


def review_alignments(manifest, references, queries):
    with open(manifest) as f:
        rows = json.load(f)
    with open(references) as f:
        refs = json.load(f)
    results = []
    with open(queries) as f:
        for line in f:
            q = json.loads(line)
            if q["mode"] != "full" or not q["match"] or not q["group"] or q["group"] == q["match"]:
                continue
            e = q["event"]
            rid = e["fingerprint_id"].replace(".", ":")
            ref = refs["candidates"][rid]
            a = pcm(rows[rid])
            b = pcm(rows[q["id"]])
            query_start = e["match_start_ms"] * 8
            ref_start = (ref["start_ms"] + e["match_start_ms"] - e["alignment_offset_ms"]) * 8
            samples = e["matched_duration_ms"] * 8
            correlations = []
            for shift in range(-160, 161):
                start = ref_start + shift
                if start < 0 or start + samples > len(a) or query_start + samples > len(b):
                    continue
                x = a[start:start + samples].astype(np.float64)
                y = b[query_start:query_start + samples].astype(np.float64)
                corr = abs(x @ y) / max(1., np.linalg.norm(x) * np.linalg.norm(y))
                correlations.append((float(corr), shift))
            best = max(correlations, default=(None, None))
            results.append(dict(id=q["id"], group=q["group"], predicted=q["match"],
                                reference=rid, confidence=rows[q["id"]]["confidence"],
                                duration_ms=e["matched_duration_ms"], waveform_cosine=best[0],
                                shift_samples=best[1]))
    print(json.dumps(results))


if __name__ == "__main__":
    if sys.argv[1] == "--review":
        review_alignments(*sys.argv[2:])
    else:
        main(*sys.argv[1:])

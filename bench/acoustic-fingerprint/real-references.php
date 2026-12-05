<?php
declare(strict_types=1);

require_once __DIR__ . '/real-data.php';

/** All decisions here are functions of development recordings alone. */
function developmentBank(array $dev, string $out): array
{
    $empty = new AcousticFingerprintDatabase();
    $empty->seal();
    $candidates = $diagnostics = $crops = $full = $coverage = [];
    foreach ($dev as $id => $r) {
        if ($r['eligible']) {
            $full[$id] = realPcm($r['path']);
            $crops[$id] = speechCrop($r, $full[$id]);
        }
    }
    foreach ($crops as $id => $crop) {
        $single = new AcousticFingerprintDatabase();
        $error = null;
        try {
            addRecording($single, $dev[$id], $crop);
        } catch (ValueError $e) {
            $error = $e->getMessage();
        }
        $single->seal();
        [, $metrics] = detectReal($empty, $crop);
        [$event, $self] = detectReal($single, $crop);
        $diagnostics[] = ['id' => $id, 'family' => $dev[$id]['group'], 'accepted' => $error === null,
            'self' => $event !== null, 'crop_metrics' => $metrics, 'self_metrics' => $self];
        $candidates[$id] = ['group' => $dev[$id]['group'], 'error' => $error, 'self' => $event !== null,
            'crop_sha256' => hash('sha256', $crop), 'source_pcm_sha256' => $dev[$id]['sha'],
            'start_ms' => max(0, $dev[$id]['onset_ms'] - 200), 'samples' => intdiv(strlen($crop), 2)];
        if ($event === null) {
            continue;
        }
        foreach ($full as $qid => $pcm) {
            [$match, , $delivery] = detectReal($single, $pcm, $dev[$qid]['phase']);
            if ($match) {
                $coverage[$id][$qid] = $delivery - $dev[$qid]['onset_ms'];
            }
        }
    }
    foreach (['synthetic' => fpSequence(341), 'synthetic_speech' =>
        file_get_contents(__DIR__ . '/../../tests/acoustic-fixtures/speech.pcm')] as $name => $pcm) {
        $single = new AcousticFingerprintDatabase();
        try { $single->add('fixture', $pcm); } catch (ValueError) {}
        $single->seal();
        [$event, $self] = detectReal($single, $pcm);
        [, $metrics] = detectReal($empty, $pcm);
        $diagnostics[] = ['id' => $name, 'family' => null, 'accepted' => $single->count() === 1,
            'self' => $event !== null, 'crop_metrics' => $metrics, 'self_metrics' => $self];
    }
    writeRows("$out/extractor-diagnostics.jsonl", $diagnostics);
    $selected = [];
    foreach (['T03', 'T12', 'T05'] as $group) {
        $covered = [];
        for ($i = 0; $i < 3; ++$i) {
            $best = $bestRank = null;
            foreach ($coverage as $id => $hits) {
                if ($candidates[$id]['group'] !== $group || isset($selected[$id])) {
                    continue;
                }
                $same = array_filter($hits, fn($qid) => $dev[$qid]['group'] === $group, ARRAY_FILTER_USE_KEY);
                $rank = [count(array_diff_key($same, $covered)) - 2 * (count($hits) - count($same)),
                    count($same), -array_sum($same)];
                if ($bestRank === null || $rank > $bestRank) {
                    $best = $id;
                    $bestRank = $rank;
                }
            }
            if ($best === null) {
                break;
            }
            $selected[$best] = $group;
            $covered += $coverage[$best];
        }
    }
    $bank = new AcousticFingerprintDatabase();
    foreach ($selected as $id => $group) {
        addRecording($bank, $dev[$id], $crops[$id]);
    }
    $bank->seal();
    $results = compact('selected', 'candidates', 'coverage');
    $results['bank'] = $bank->stats();
    writeJson("$out/references.json", $results);
    return [$bank, $results];
}

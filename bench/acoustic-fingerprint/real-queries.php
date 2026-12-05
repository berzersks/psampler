<?php
declare(strict_types=1);

function evaluateQueries(array $rows, array $extra, array $duplicates, AcousticFingerprintDatabase $bank,
    AcousticFingerprintDatabase $loaded, array $refs, string $out): array
{
    $queries = $hits = $raw = $counts = $latency = $matrix = $review = [];
    $negatives = $evaluated = array_fill_keys(['operadora', 'triagem_automatica', 'humano_provavel',
        'silence', 'tone', 'ringback', 'ringback_provavel'], 0);
    $persist = $fragment = true;
    $wrong = $otherText = $work = $self = $selfCrop = $selfId = $negativeAdds = 0;
    $seen = array_flip($duplicates);

    $query = function ($id, $mode, $pcm, $phase, $r = null) use (
        $refs, $bank, $loaded, &$queries, &$work, &$persist, &$fragment
    ) {
        [$event, $metrics, $at] = detectReal($bank, $pcm, $phase);
        [$diskEvent, $diskMetrics] = detectReal($loaded, $pcm, $phase);
        [$fragmentEvent, $fragmentMetrics] = detectReal($bank, $pcm, $phase, [1, 37, 512, 239, 813]);
        $diskOK = $diskEvent === $event && $diskMetrics === $metrics;
        $fragOK = $fragmentEvent === $event && $fragmentMetrics === $metrics;
        $persist = $persist && $diskOK;
        $fragment = $fragment && $fragOK;
        $work += $metrics['work_limit_hits'];
        $match = $event ? $refs['selected'][str_replace('.', ':', $event['fingerprint_id'])] : null;
        $q = ['id' => $id, 'mode' => $mode, 'phase' => $phase, 'partition' => $r['partition'] ?? null,
            'class' => $r['class'] ?? null, 'group' => $r['group'] ?? null, 'match' => $match,
            'event' => $event, 'delivered_ms' => $at, 'samples_processed' => $metrics['samples_processed'],
            'metrics' => $metrics, 'work_limit_hits' => $metrics['work_limit_hits'], 'ambiguous' => $metrics['ambiguous_matches'],
            'persist_equal' => $diskOK, 'fragment_equal' => $fragOK];
        $queries[] = $q;
        return $q;
    };
    foreach ($rows as $id => $r) {
        $pcm = realPcm($r['path']);
        $q = $query($id, 'full', $pcm, $r['phase'], $r);
        $test = $r['partition'] === 'test' && $r['eligible'];
        $correct = $r['eligible'] && $q['match'] === $r['group'];
        if ($test) {
            $g = $r['group'];
            $counts[$g] = 1 + ($counts[$g] ?? 0);
            $raw[$g] = ($raw[$g] ?? 0) + $correct;
            $independent = !isset($seen[$id]);
            $hits[$g] = ($hits[$g] ?? 0) + ($correct && $independent);
            $queries[array_key_last($queries)]['independent'] = $independent;
            if ($correct) {
                $delay = $q['delivered_ms'] - $r['onset_ms'];
                $queries[array_key_last($queries)]['latency_ms'] = $delay;
                if ($independent) {
                    $latency[] = $delay;
                }
            }
        }
        if ($r['eligible'] && $q['match'] !== null && !$correct) {
            ++$wrong;
        }
        if (!$r['eligible'] && $r['group'] && $q['match'] && $q['match'] !== $r['group']) {
            ++$otherText;
        }
        if (isset($evaluated[$r['class']]) && ($r['confidence'] === 'alta'
                || in_array($r['class'], ['humano_provavel', 'ringback_provavel'], true))) {
            ++$evaluated[$r['class']];
            $negatives[$r['class']] += $q['match'] !== null;
        }
        if ($q['match'] && !$r['eligible']) {
            $review[] = [$id, $r['class'], $r['group'], $q['match'], $q['delivered_ms']];
        }
        $key = implode(',', [$r['partition'], $r['eligible'] ? $r['group'] : $r['class'], $q['match'] ?? 'none']);
        $matrix[$key] = 1 + ($matrix[$key] ?? 0);
        if ($r['eligible']) {
            $query($id, 'cropped', acousticCrop($pcm), $r['phase'], $r);
            if (isset($refs['selected'][$id])) {
                $self += $correct;
                $selfId += ($q['event']['fingerprint_id'] ?? null) === refId($r);
                $registered = $query($id, 'registered_excerpt', speechCrop($r, $pcm), $r['phase'], $r);
                $selfCrop += $registered['match'] === $r['group'];
            }
        }
    }
    foreach ($extra as $path) {
        $phase = str_ends_with($path, '-post-200.wav') ? 'post' : 'pre';
        $q = $query(basename($path), 'unindexed', realPcm($path), $phase);
        if ($q['match']) {
            $review[] = [basename($path), 'unindexed', null, $q['match'], $q['delivered_ms']];
        }
    }
    foreach (['silence' => fpSilence(5000), 'ringback' => fpTone(5000, true),
        'tone' => fpTone(5000)] as $name => $pcm) {
        $q = $query($name, 'control', $pcm, 'pre');
        ++$evaluated[$name];
        $negatives[$name] += $q['match'] !== null;
        try {
            (new AcousticFingerprintDatabase())->add('control', $pcm);
            ++$negativeAdds;
        } catch (ValueError) {}
    }
    writeRows("$out/queries.jsonl", $queries);
    $csv = "partition,expected,predicted,count\n";
    ksort($matrix);
    foreach ($matrix as $key => $n) {
        $csv .= "$key,$n\n";
    }
    file_put_contents("$out/confusion-matrix.csv", $csv);
    return compact('hits', 'raw', 'counts', 'latency', 'self', 'selfCrop', 'selfId', 'review', 'persist', 'fragment',
        'work', 'wrong', 'otherText', 'negativeAdds', 'evaluated', 'negatives');
}

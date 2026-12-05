<?php
declare(strict_types=1);

function percentile(array $values, float $p): int|float|null
{
    if (!$values) {
        return null;
    }
    sort($values, SORT_NUMERIC);
    return $values[(int) ceil(count($values) * $p) - 1];
}

function cpuMicros(): int
{
    $r = getrusage();
    return 1000000 * ($r['ru_utime.tv_sec'] + $r['ru_stime.tv_sec'])
        + $r['ru_utime.tv_usec'] + $r['ru_stime.tv_usec'];
}

/** Time every push. Restart on actual matches outside timing; never time a stopped detector. */
function benchmarkBank(AcousticFingerprintDatabase $bank, array $streams, string $kind): array
{
    $rows = [];
    foreach ([1, 100, 300, 500] as $sessions) {
        $detectors = $offsets = $times = [];
        $n = count($streams);
        for ($i = 0; $i < $sessions; ++$i) {
            $detectors[] = new AcousticFingerprintDetector($bank);
            $offsets[] = ($i * 13) % count($streams[$i % $n]);
        }
        $frames = $windows = $lookups = $hits = $saturation = 0;
        $duration = $sessions === 1 ? 1000 : 160;
        $cpu = cpuMicros();
        for ($t = 0; $t < $duration; ++$t) {
            foreach ($detectors as $i => $d) {
                $stream = $streams[$i % $n];
                $chunk = $stream[$offsets[$i]];
                $offsets[$i] = ($offsets[$i] + 1) % count($stream);
                $before = hrtime(true);
                $event = $d->push($chunk);
                $times[] = (hrtime(true) - $before) / 1000;
                ++$frames;
                if ($event) {
                    ++$hits;
                    $m = $d->metrics();
                    $windows += $m['fft_windows_processed'];
                    $lookups += $m['index_lookups'];
                    $saturation += $m['work_limit_hits'];
                    $d->reset();
                }
            }
        }
        $cpu = (cpuMicros() - $cpu) / $frames;
        foreach ($detectors as $d) {
            $m = $d->metrics();
            $windows += $m['fft_windows_processed'];
            $lookups += $m['index_lookups'];
            $saturation += $m['work_limit_hits'];
        }
        fpCheck($windows >= $frames - 2 * ($sessions + $hits) && $lookups > 0, 'inactive benchmark');
        $rows[] = ['kind' => $kind, 'signatures' => $bank->count(), 'sessions' => $sessions,
            'frames' => $frames, 'fft_windows' => $windows, 'index_lookups' => $lookups,
            'event_resets' => $hits, 'work_limit_hits' => $saturation, 'cpu_mean_us' => $cpu,
            'push_p95_us' => percentile($times, .95), 'push_p99_us' => percentile($times, .99),
            'detector_bytes' => $m['memory_bytes'], 'zend_wrapper_bytes' => $m['zend_object_bytes'],
            'shared_db_bytes' => $m['shared_database_bytes']];
    }
    return $rows;
}

function realBench(array $dev, AcousticFingerprintDatabase $bank, array $refs, string $out): array
{
    $streams = $whole = [];
    foreach ($dev as $id => $r) {
        if ($r['eligible'] && !isset($refs['selected'][$id])) {
            $pcm = realPcm($r['path']);
            $whole[] = array_values(array_filter(str_split($pcm, 320),
                fn($chunk) => strlen($chunk) === 320));
            $streams[] = array_values(array_filter(str_split(speechCrop($r, $pcm), 320),
                fn($chunk) => strlen($chunk) === 320));
        }
    }
    $results = benchmarkBank($bank, $streams, 'real');
    array_push($results, ...benchmarkBank($bank, $whole, 'real_full'));
    $diverse = $used = [];
    foreach ($dev as $id => $r) {
        if (isset($used[$r['sha']])) {
            continue;
        }
        $raw = realPcm($r['path']);
        $pcm = $r['onset_ms'] === null ? acousticCrop($raw) : speechCrop($r, $raw);
        $clipHash = hash('sha256', $pcm);
        if (isset($used[$clipHash])) {
            continue;
        }
        try {
            (new AcousticFingerprintDatabase())->add('probe', $pcm);
        } catch (ValueError) { continue; }
        $used[$r['sha']] = $used[$clipHash] = true;
        $diverse[$r['group'] ?? 'unknown'][] = [$id, $pcm];
    }
    $pool = [];
    while ($diverse) {
        foreach ($diverse as $group => &$list) {
            $pool[] = array_shift($list);
            if (!$list) {
                unset($diverse[$group]);
            }
        }
        unset($list);
    }
    foreach ([10, 100, 1000] as $size) {
        if (count($pool) < $size) {
            $results[] = ['kind' => 'real', 'signatures' => $size, 'status' => 'NOT_RUN',
                'available_informative_dev_captures' => count($pool)];
            continue;
        }
        $b = new AcousticFingerprintDatabase();
        foreach (array_slice($pool, 0, $size) as [$id, $pcm]) {
            $b->add(refId($dev[$id]), $pcm, ['group' => $dev[$id]['group'] ?? '', 'classification' => $dev[$id]['class']]);
        }
        $b->seal();
        array_push($results, ...benchmarkBank($b, $streams, 'real'));
    }
    $synthetic = [str_split(fpSequence(15137), 320), str_split(fpSequence(32135), 320)];
    foreach ([10, 100, 1000] as $size) {
        $b = new AcousticFingerprintDatabase();
        for ($i = 0; $i < $size; ++$i) {
            $b->add("s$i", fpSequence($i === 0 ? 341 : 997 + $i * 53));
        }
        $b->seal();
        array_push($results, ...benchmarkBank($b, $synthetic, 'synthetic'));
    }
    writeRows("$out/benchmark.jsonl", $results);
    return $results;
}

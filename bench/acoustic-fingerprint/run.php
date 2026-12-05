<?php

declare(strict_types=1);

require __DIR__ . '/../../tests/acoustic_fingerprint_fixtures.php';

function fingerprintBenchCpuNs(): int
{
    $clock = getrusage();
    return ($clock['ru_utime.tv_sec'] + $clock['ru_stime.tv_sec']) * 1_000_000_000
        + ($clock['ru_utime.tv_usec'] + $clock['ru_stime.tv_usec']) * 1000;
}

function fingerprintBenchRss(): ?int
{
    $status = @file_get_contents('/proc/self/status');
    return $status !== false && preg_match('/^VmRSS:\s+(\d+) kB/m', $status, $m)
        ? (int) $m[1] * 1024 : null;
}

function fingerprintBenchPercentiles(array $samples): array
{
    sort($samples, SORT_NUMERIC);
    $percentiles = [];
    foreach ([50, 95, 99] as $p) {
        $percentiles["p$p"] = $samples[(int) ceil(count($samples) * $p / 100) - 1] ?? null;
    }
    return $percentiles;
}

$options = getopt('', [
    'sessions:', 'signatures:', 'seconds:', 'mode:', 'composition:',
]);
$sessions = (int) ($options['sessions'] ?? 1);
$signatures = (int) ($options['signatures'] ?? 10);
$seconds = (int) ($options['seconds'] ?? 15);
$mode = $options['mode'] ?? 'fingerprint';
$composition = $options['composition'] ?? 'diverse';
fpCheck(in_array($sessions, [1, 10, 100, 300, 500], true), 'sessions must be 1, 10, 100, 300 or 500');
fpCheck(in_array($signatures, [10, 100, 1000], true), 'signatures must be 10, 100 or 1000');
fpCheck($seconds >= 1 && $seconds <= 3600, 'seconds must be between 1 and 3600');
fpCheck(in_array($mode, ['stream', 'fingerprint', 'both'], true), 'unknown mode');
fpCheck(in_array($composition, ['diverse', 'common'], true), 'unknown composition');

$bank = null;
$dbStats = $buildNs = $saveNs = $loadNs = $recognized = null;
if ($mode !== 'stream') {
    fpCheck(extension_loaded('psampler') && class_exists(AcousticFingerprintDetector::class), 'load the V1 extension');
    $bank = new AcousticFingerprintDatabase();
    $first = fpSequence(341);
    $buildNs = 0;
    for ($i = 0; $i < $signatures; ++$i) {
        $pcm = $i === 0 || ($composition === 'common' && $i < (int) ceil($signatures / 2))
            ? $first : fpSequence(997 + $i * 53);
        $start = hrtime(true);
        $bank->add('reference_' . $i, $pcm, ['classification' => 'voicemail']);
        $buildNs += hrtime(true) - $start;
    }
    $start = hrtime(true);
    $bank->seal();
    $sealNs = hrtime(true) - $start;
    $buildNs += $sealNs;

    $path = tempnam(sys_get_temp_dir(), 'psdb-bench-');
    fpCheck($path !== false, 'create benchmark scratch file');
    try {
        $start = hrtime(true);
        $bank->save($path);
        $saveNs = hrtime(true) - $start;
        unset($bank);
        $start = hrtime(true);
        $bank = AcousticFingerprintDatabase::load($path);
        $loadNs = hrtime(true) - $start;
    } finally {
        unlink($path);
    }
    $dbStats = $bank->stats();

    $probe = new AcousticFingerprintDetector($bank);
    $prefix = 400;
    $known = str_split(fpSilence($prefix) . fpScale($first, 0.70, 20), 320);
    foreach ($known as $chunk) {
        $event = $probe->push($chunk);
        if ($event !== null) {
            $recognized = [
                'id' => $event['fingerprint_id'],
                'correct_id' => $event['fingerprint_id'] === 'reference_0',
                'confirmation_pcm_ms' => $event['elapsed_ms'],
                'latency_from_signature_ms' => $event['elapsed_ms'] - $prefix,
            ];
            break;
        }
    }
    $probeMetrics = $probe->metrics();
    unset($probe);
}

// The previous seed 61277 shares 660 ms of identical PCM with reference_409.
$chunks = str_split(fpSequence(15137) . fpNoise(2000) . fpTone(2000, true) . fpSilence(400), 320);
$fingerprints = $streams = [];
$memory = [
    'before_detectors' => ['zend_bytes' => memory_get_usage(), 'rss_bytes' => fingerprintBenchRss()],
];
for ($i = 0; $i < $sessions; ++$i) {
    if ($bank) {
        $fingerprints[] = new AcousticFingerprintDetector($bank, options: ['max_pre_answer_ms' => 120000]);
    }
    if ($mode !== 'fingerprint') {
        $streams[] = new AcousticStreamAnalyzer();
    }
}
$memory['after_detectors'] = ['zend_bytes' => memory_get_usage(), 'rss_bytes' => fingerprintBenchRss()];

$frames = 50 * $seconds;
$comparisons = $hashes = $overflows = $unexpected = 0;
$sampleEvery = max(1, (int) ceil($frames * $sessions / 20000));
$samples = [];
$sequence = $wallNs = $cpuNs = 0;
$turn = hrtime(true);
$cpu = fingerprintBenchCpuNs();
for ($frame = 0; $frame < $frames; ++$frame) {
    for ($i = 0; $i < $sessions; ++$i) {
        $chunk = $chunks[($frame + $i) % count($chunks)];
        $sample = $sequence++ % $sampleEvery === 0;
        if ($sample) {
            $start = hrtime(true);
        }
        if ($streams) {
            $streams[$i]->push($chunk);
        }
        $event = $fingerprints ? $fingerprints[$i]->push($chunk) : null;
        if ($sample) {
            $samples[] = hrtime(true) - $start;
        }
        $unexpected += (int) ($event !== null);
    }
    if (($frame + 1) % 6000 === 0 || $frame + 1 === $frames) {
        $wallNs += hrtime(true) - $turn;
        $cpuNs += fingerprintBenchCpuNs() - $cpu;
        foreach ($fingerprints as $detector) {
            $metrics = $detector->metrics();
            $comparisons += $metrics['candidate_comparisons'];
            $hashes += $metrics['hashes_generated'];
            $overflows += $metrics['work_limit_hits'];
            $detector->reset();
        }
        foreach ($streams as $stream) {
            $stream->reset();
        }
        $memory['audio_second_' . intdiv($frame + 1, 50)] = [
            'zend_bytes' => memory_get_usage(), 'rss_bytes' => fingerprintBenchRss(),
        ];
        $turn = hrtime(true);
        $cpu = fingerprintBenchCpuNs();
    }
}

echo json_encode([
    'mode' => $mode,
    'composition' => $composition,
    'sessions' => $sessions,
    'signatures' => $bank ? $signatures : null,
    'audio_seconds' => $seconds,
    'session_frames' => $frames * $sessions,
    'cpu_ns_per_frame' => $cpuNs / ($frames * $sessions),
    'wall_ns_per_frame' => $wallNs / ($frames * $sessions),
    'sampled_push_ns' => fingerprintBenchPercentiles($samples),
    'timed_push_samples' => count($samples),
    'frames_per_wall_second' => $frames * $sessions * 1_000_000_000 / max(1, $wallNs),
    'index_build_ns' => $buildNs,
    'seal_ns' => $sealNs ?? null,
    'save_ns' => $saveNs,
    'load_ns' => $loadNs,
    'bank' => $dbStats,
    'detector_native_bytes' => $probeMetrics['memory_bytes'] ?? null,
    'detector_object_bytes' => $probeMetrics['zend_object_bytes'] ?? null,
    'memory' => $memory,
    'recognition' => $recognized,
    'probe_metrics' => $probeMetrics ?? null,
    'unknown_events' => $fingerprints ? $unexpected : null,
    'candidate_comparisons' => $fingerprints ? $comparisons : null,
    'hashes_generated' => $fingerprints ? $hashes : null,
    'work_limit_hits' => $fingerprints ? $overflows : null,
], JSON_THROW_ON_ERROR), "\n";

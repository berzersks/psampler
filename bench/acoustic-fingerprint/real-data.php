<?php
declare(strict_types=1);

require_once __DIR__ . '/../../tests/acoustic_fingerprint_fixtures.php';

function readRows(string $path): array
{
    return array_map(fn($line) => json_decode($line, true, flags: JSON_THROW_ON_ERROR),
        file($path, FILE_IGNORE_NEW_LINES));
}

function writeJson(string $path, mixed $value): void
{
    fpCheck(file_put_contents($path, json_encode($value, JSON_THROW_ON_ERROR | JSON_PRETTY_PRINT)
        . "\n") !== false, "write $path");
}

function writeRows(string $path, array $rows): void
{
    $f = fopen($path, 'wb');
    foreach ($rows as $row) {
        fpCheck(fwrite($f, json_encode($row, JSON_THROW_ON_ERROR) . "\n") !== false, "write $path");
    }
    fclose($f);
}

function realPcm(string $path): string
{
    $wav = file_get_contents($path);
    $size = strlen($wav);
    fpCheck(substr($wav, 0, 4) === 'RIFF' && substr($wav, 8, 4) === 'WAVE'
        && unpack('V', $wav, 4)[1] + 8 === $size, "invalid RIFF $path");
    $format = $pcm = null;
    for ($p = 12; $p + 8 <= $size; $p += 8 + $n + ($n % 2)) {
        $n = unpack('V', $wav, $p + 4)[1];
        fpCheck($n <= $size - $p - 8, "invalid chunk $path");
        switch (substr($wav, $p, 4)) {
            case 'fmt ':
                fpCheck($n >= 16 && $format === null, "invalid format $path");
                $format = substr($wav, $p + 8, 16);
                break;
            case 'data':
                fpCheck($pcm === null && $n % 2 === 0, "invalid PCM $path");
                $pcm = substr($wav, $p + 8, $n);
        }
    }
    fpCheck($p === $size && $format === pack('vvVVvv', 1, 1, 8000, 16000, 2, 16)
        && $pcm !== null, "expected PCM16LE/mono/8000 $path");
    return $pcm;
}

function datasetPartition(string $attemptId): string
{
    return hexdec(substr(hash('sha256', $attemptId), 0, 8)) % 2 ? 'test' : 'dev';
}

function realDataset(string $dataset, string $labels): array
{
    fpCheck(hash_file('sha256', $dataset) === '43a20334e0be41a8281ed0a07328da4ca2eeb1e6c8b4a69024c91774b2f753da'
        && hash_file('sha256', $labels) === 'eca41f076570752d09e0a44572eba5d174b41899e6c6d682d3ba018722b383b5',
        'manifest digest mismatch');
    $paths = [];
    foreach (glob(dirname($dataset) . '/*/*.wav') as $path) {
        fpCheck(!isset($paths[basename($path)]), 'duplicate WAV basename');
        $paths[basename($path)] = $path;
    }
    $classes = array_column(readRows($labels), null, 'amostra_id');
    $rows = $used = [];
    foreach (readRows($dataset) as $record) {
        $id = $record['id'];
        $name = basename($record['path']);
        $path = $paths[$name] ?? '';
        fpCheck(!isset($rows[$id]) && !isset($used[$name]) && $path !== ''
            && hash('sha256', realPcm($path)) === $record['sha'], "PCM or ID mismatch $id");
        $label = $classes[$id] ?? [];
        if ($label) {
            fpCheck($record['attempt_id'] === $label['tentativa_id'] && $record['phase'] === $label['fase'], $id);
        }
        $words = $record['words'] ?? [];
        $group = $label['grupo_textual'] ?? null;
        $eligible = in_array($group, ['T03', 'T12', 'T05'], true) && $label['classe'] === 'caixa_postal'
            && $label['confianca'] === 'alta' && $label['revisao_manual'] === false;
        $rows[$id] = [
            'id' => $id, 'attempt' => $record['attempt_id'], 'phase' => $record['phase'],
            'partition' => datasetPartition($record['attempt_id']), 'path' => $path,
            'sha' => $record['sha'], 'class' => $label['classe'] ?? 'unclassified',
            'confidence' => $label['confianca'] ?? null, 'group' => $group, 'eligible' => $eligible,
            'onset_ms' => $words ? (int) round($words[0]['start'] * 1000) : null,
            'end_ms' => $words ? (int) round(end($words)['end'] * 1000) : null,
        ];
        $used[$name] = true;
    }
    fpCheck(count($rows) === 532 && count(array_unique(array_column($rows, 'attempt'))) === 299
        && !array_diff_key($classes, $rows), 'manifest cardinality');
    return [$rows, array_values(array_diff_key($paths, $used))];
}

function speechCrop(array $row, string $pcm): string
{
    fpCheck($row['onset_ms'] !== null, 'missing offline timestamp');
    $start = max(0, $row['onset_ms'] - 200);
    $end = max($start + 1000, $row['end_ms'] + 200);
    return substr($pcm, $start * 16, min(30000, $end - $start) * 16);
}

/** Offline diagnostic trim, blind to words, labels, reference IDs and match scores. */
function acousticCrop(string $pcm): string
{
    static $empty = null;
    if ($empty === null) {
        $empty = new AcousticFingerprintDatabase();
        $empty->seal();
    }
    $probe = new AcousticFingerprintDetector($empty, options: ['max_pre_answer_ms' => 120000]);
    $first = $last = null;
    $previous = 0;
    for ($p = 0; $p < strlen($pcm); $p += 320) {
        $probe->push(substr($pcm, $p, 320));
        $hashes = $probe->metrics()['hashes_generated'];
        if ($hashes > $previous) {
            $first ??= max(0, $p - 350 * 16);
            $last = $p + 220 * 16;
        }
        $previous = $hashes;
    }
    return $first === null ? substr($pcm, 0, 30000 * 16)
        : substr($pcm, $first, min(30000 * 16, max(1000 * 16, $last - $first)));
}

function detectReal(AcousticFingerprintDatabase $bank, string $pcm, string $phase = 'pre',
    array $chunks = [320], ?int $answerAt = null, ?int $gapAt = null): array
{
    $detector = new AcousticFingerprintDetector($bank);
    if ($phase === 'post') {
        $detector->markAnswered();
    }
    $event = $delivered = null;
    for ($p = $i = 0, $length = strlen($pcm); $p < $length; $p += $n, ++$i) {
        if ($p === $answerAt) {
            $detector->markAnswered();
        }
        if ($p === $gapAt) {
            $detector->discontinuity();
        }
        $n = min($length - $p, $chunks[$i % count($chunks)]);
        foreach ([$answerAt, $gapAt] as $boundary) {
            if ($boundary !== null && $p < $boundary && $p + $n > $boundary) {
                $n = $boundary - $p;
            }
        }
        $event = $detector->push(substr($pcm, $p, $n));
        if ($event !== null) {
            $delivered = (int) ceil(($p + $n) / 16);
            break;
        }
    }
    return [$event, $detector->metrics(), $delivered];
}

function refId(array $row): string
{
    return str_replace(':', '.', $row['id']);
}

function addRecording(AcousticFingerprintDatabase $bank, array $row, string $crop): void
{
    $bank->add(refId($row), $crop, ['group' => $row['group'], 'classification' => $row['class']]);
}

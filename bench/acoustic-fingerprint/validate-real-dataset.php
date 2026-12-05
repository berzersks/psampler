<?php
declare(strict_types=1);

require_once __DIR__ . '/real-references.php';
require_once __DIR__ . '/real-queries.php';
require_once __DIR__ . '/real-robustness.php';
require_once __DIR__ . '/real-benchmark.php';
require_once __DIR__ . '/real-verification.php';
require_once __DIR__ . '/real-report.php';

function captureDiff(string $repo, string $out): void
{
    $paths = ['acoustic_fingerprint.c', 'acoustic_fingerprint.h', 'acoustic_fingerprint_spectrum.c',
        'acoustic_fingerprint_zend.inc', 'fingerprint_database.c', 'fingerprint_database.h',
        'README.md', 'docs/acoustic-fingerprint.md', 'tests/acoustic_fingerprint.phpt', 'tests/fingerprint_database.phpt', 'tests/acoustic_fingerprint_asan.c',
        'bench/acoustic-fingerprint'];
    [$code, $diff] = child(['git', 'diff', 'HEAD', '--', ...$paths], $repo);
    fpCheck(!$code, 'git diff failed');
    [$code, $untracked] = child(['git', 'ls-files', '--others', '--exclude-standard', '-z', '--', ...$paths], $repo);
    fpCheck(!$code, 'git ls-files failed');
    foreach (array_filter(explode("\0", $untracked)) as $file) {
        [$code, $patch] = child(['git', 'diff', '--no-index', '--', '/dev/null', $file], $repo);
        fpCheck($code === 1, "missing patch for $file");
        $diff .= $patch;
    }
    file_put_contents("$out/changes.diff", $diff);
}

function auditSplit(array $rows, array $extra, array $refs, string $out, string $python, string $scratch): array
{
    writeJson("$scratch/manifest.json", $rows);
    putenv('OPENBLAS_NUM_THREADS=1');
    [$code, $stdout, $stderr] = child([$python, __DIR__ . '/real-duplicates.py',
        "$scratch/manifest.json", "$out/references.json"]);
    fpCheck(!$code, 'duplicate audit requires local Python with NumPy. ' . trim($stderr));
    $pairs = json_decode($stdout, true, flags: JSON_THROW_ON_ERROR);
    $excluded = array_values(array_unique(array_column(array_filter($pairs, fn($p) => $p['selected']), 'test')));
    $split = ['rule' => 'uint32(first 8 hex of sha256(attempt_id)) % 2: odd=test',
        'records' => array_map(fn($r) => array_intersect_key($r, array_flip(['attempt', 'phase',
            'partition', 'eligible', 'group', 'sha'])), $rows),
        'unindexed' => array_map('basename', $extra), 'unindexed_reason' => 'No manifest entry',
        'duplicate_pairs' => $pairs, 'excluded_from_independent' => $excluded,
        'near_copy_rule' => 'Absolute waveform cosine >=0.98 at a single sample lag, >=90% overlap and energy coverage;
>=90% of active 40 ms windows must have cosine >=0.90. Full captures both ways, or coverage of a selected reference excerpt.'];
    writeJson("$out/split.json", $split);
    return $excluded;
}

function validateReal(array $args, string $out, string $scratch, array &$summary): void
{
    $repo = dirname(__DIR__, 2);
    $check = function (string $name, ?bool $ok, mixed $value) use (&$summary) {
        $summary['criteria'][$name] = ['status' => $ok === null ? 'NOT_RUN' : ($ok ? 'PASS' : 'FAIL'),
            'value' => $value];
        echo '[', $summary['criteria'][$name]['status'], "] $name: ", json_encode($value), "\n";
    };
    fpCheck((new ReflectionClass('AcousticFingerprintDetector'))->getExtensionName() === 'psampler'
        && (new AcousticFingerprintDatabase())->stats()['algorithm_version'] === 2,
        'load locally built psampler algorithm 2');
    [$rows, $extra] = realDataset($args['dataset'], $args['labels']);
    $phases = array_count_values(array_column($rows, 'phase'));
    $check('Dataset integrity', count($rows) === 532 && $phases['pre'] === 299 && $phases['post'] === 233
        && count($extra) === 41, ['records' => count($rows), 'phases' => $phases, 'unindexed' => count($extra)]);
    $dev = array_filter($rows, fn($r) => $r['partition'] === 'dev');
    $test = array_diff_key($rows, $dev);
    [$bank, $refs] = developmentBank($dev, $out);
    foreach ($refs['candidates'] as $id => &$candidate) {
        $candidate['source'] = ['attempt' => $dev[$id]['attempt'], 'phase' => $dev[$id]['phase'],
            'partition' => 'dev', 'wav' => basename($dev[$id]['path'])];
    }
    unset($candidate);
    writeJson("$out/references.json", $refs);
    $dist = array_count_values($refs['selected']);
    $attempts = array_column(array_intersect_key($rows, $refs['selected']), 'attempt');
    $overlap = array_intersect($attempts, array_column($test, 'attempt'));
    $check('Reference/test attempt overlap', !$overlap, count($overlap));
    $check('Registered families', count($dist) === 3 && min($dist) >= 3, $dist);
    $accepted = count(array_filter($refs['candidates'], fn($c) => $c['error'] === null));
    $check('Development candidates evaluated', count($refs['candidates']) === 53, [
        'evaluated' => count($refs['candidates']), 'accepted' => $accepted, 'rejected' => count($refs['candidates']) - $accepted]);
    $dbPath = "$scratch/frozen.psdb";
    $bank->save($dbPath);
    $summary['freeze'] = ['algorithm_version' => $bank->stats()['algorithm_version'],
        'bank_sha256' => hash_file('sha256', $dbPath), 'min_match_score' => .60, 'min_match_ms' => 500,
        'phase_limits_ms' => [45000, 10000], 'rtp_frame_bytes' => 320, 'database' => $bank->stats()];
    $python = $args['python'] ?? (getenv('FP_PYTHON') ?: 'python3');
    $duplicates = auditSplit($rows, $extra, $refs, $out, $python, $scratch);
    $check('Cross-partition duplicate audit', true, ['excluded_tests_linked_to_references' => count($duplicates)]);
    $q = evaluateQueries($rows, $extra, $duplicates, $bank, AcousticFingerprintDatabase::load($dbPath), $refs, $out);
    [$code, $aligned, $stderr] = child([$python, __DIR__ . '/real-duplicates.py', '--review',
        "$scratch/manifest.json", "$out/references.json", "$out/queries.jsonl"]);
    fpCheck(!$code, 'alignment review failed ' . $stderr);
    $summary['cross_group_alignments'] = json_decode($aligned, true, flags: JSON_THROW_ON_ERROR);
    $summary['queries'] = $q;
    $check('Reference self-recognition', count($refs['selected']) >= 9 && $q['self'] === count($refs['selected'])
        && $q['selfCrop'] === $q['self'], ['full' => $q['self'], 'cropped' => $q['selfCrop'], 'selected' => count($refs['selected']), 'exact_id_in_combined_bank' => $q['selfId']]);
    $check('Uninformative registrations', $q['negativeAdds'] === 0, $q['negativeAdds']);
    $expected = ['T03' => [20, 24], 'T12' => [7, 8], 'T05' => [6, 7]];
    foreach ($expected as $g => [$minimum, $total]) {
        $correct = $q['hits'][$g] ?? 0;
        $check("Independent $g", $correct >= $minimum && ($q['counts'][$g] ?? 0) === $total,
            ['correct' => $correct, 'n' => $q['counts'][$g] ?? 0, 'required' => $minimum, 'raw' => $q['raw'][$g] ?? 0]);
    }
    $sum = array_sum($q['hits']);
    $check('Total independent recall', $sum >= 36 && array_sum($q['counts']) === 39, "$sum/39");
    $check('Wrong family matches', !$q['wrong'] && !$q['otherText'],
        ['priority' => $q['wrong'], 'other_labeled_groups' => $q['otherText']]);
    foreach ($q['negatives'] as $c => $n) {
        $check("Negative $c", $q['evaluated'][$c] ? $n === 0 : null, ['matches' => $n, 'tested' => $q['evaluated'][$c]]);
    }
    foreach (['median' => [.5, 1500], 'p95' => [.95, 2500]] as $label => [$p, $limit]) {
        $ms = percentile($q['latency'], $p);
        $check("Recognition $label ms", $ms === null ? null : ($ms >= 0 && $ms <= $limit), $ms);
    }
    foreach ([500, 1000, 1500, 2000, 2500, 3000, 5000] as $ms) {
        $summary['cumulative_correct'][$ms] = count(array_filter($q['latency'], fn($d) => $d >= 0 && $d <= $ms));
    }
    $check('Fragmentation equivalence', $q['fragment'], $q['fragment']);
    $check('Database persistence equivalence', $q['persist'], $q['persist']);
    $bench = realBench($dev, $bank, $refs, $out);
    foreach (['CPU mean us' => ['cpu_mean_us', 5], 'Processing p95 us' => ['push_p95_us', 15],
        'Processing p99 us' => ['push_p99_us', 30], 'Detector memory bytes' => ['detector_bytes', 32768]] as $name => [$field, $limit]) {
        $max = max(array_column($bench, $field));
        $check($name, $max <= $limit, ['matrix_max' => $max, 'limit' => $limit]);
    }
    $work = $q['work'] + array_sum(array_column($bench, 'work_limit_hits'));
    $check('Work limit hits', !$work, $work);
    $php = localPhpCommand();
    $summary['runtime'] = ['php' => PHP_VERSION, 'cli' => $php, 'psampler' => phpversion('psampler'),
        'binary_sha256' => hash_file('sha256', isset($php[3]) ? substr($php[3], 10) : PHP_BINARY)];
    if (!is_file("$out/build.log")) {
        $origin = isset($php[3]) ? dirname(substr($php[3], 10), 2) . '/build-real.log' : null;
        if ($origin && is_file($origin)) {
            copy($origin, "$out/build.log");
        } else {
            file_put_contents("$out/build.log", "Build NOT_RUN in this validation process. Loaded runtime\n"
                . json_encode($summary['runtime']) . "\n");
        }
    }
    $makefile = isset($php[3]) ? dirname(substr($php[3], 10), 2) . '/Makefile' : null;
    $summary['runtime']['cflags'] = $makefile && is_file($makefile)
        && preg_match('/^CFLAGS\s*=\s*(.+)$/m', file_get_contents($makefile), $m) ? trim($m[1]) : null;
    $summary['runtime']['cpu'] = preg_match('/^model name\s*:\s*(.+)$/m', file_get_contents('/proc/cpuinfo'), $m)
        ? trim($m[1]) : null;
    $summary['runtime']['cpu_affinity'] = preg_match('/^Cpus_allowed_list:\s*(.+)$/m', file_get_contents('/proc/self/status'), $m)
        ? trim($m[1]) : null;
    $probe = hotPathChecks($php, $dbPath, $dev, $scratch, $out);
    foreach (['I/O during push' => 'io', 'PHP allocations without event' => 'allocations'] as $name => $key) {
        $check($name, $probe[$key] === null ? null : $probe[$key] === 0, $probe[$key]);
    }
    $suite = suiteChecks($out, $scratch, $repo, $php, $rows, $refs);
    $summary['suite'] = $suite;
    $check('PHPT regression suite', $suite['phpt'], ['passed' => $suite['phpt_passed'], 'total' => $suite['phpt_total'],
        'not_run' => $suite['phpt_missing']]);
    foreach (['asan', 'ubsan'] as $san) {
        $check(strtoupper($san), $suite[$san], $suite[$san]);
    }
    $summary['robustness'] = robustness($rows, $bank, $refs, $python, $out);
    captureDiff($repo, $out);
    validationReport($summary, $out);
}

$args = getopt('', ['dataset:', 'labels:', 'output:', 'python:']);
$out = rtrim($args['output'] ?? dirname(__DIR__, 2) . '/validation/fingerprint-real', '/');
$summary = ['criteria' => []];
$scratch = sys_get_temp_dir() . '/psampler-validation-' . bin2hex(random_bytes(8));
try {
    if (!is_dir($out) && !mkdir($out, 0770, true)) {
        throw new RuntimeException("Could not create $out");
    }
    mkdir($scratch, 0700);
    echo "ACOUSTIC FINGERPRINT REAL DATASET VALIDATION\n";
    fpCheck(isset($args['dataset'], $args['labels']), 'required: --dataset=... --labels=...');
    validateReal($args, $out, $scratch, $summary);
} catch (Throwable $e) {
    $summary['error'] = $e->getMessage();
    $summary['criteria']['Validation execution'] = ['status' => 'FAIL', 'value' => $e->getMessage()];
    $summary['remaining_checks'] = 'NOT_RUN';
    fwrite(STDERR, "[FAIL] " . $e->getMessage() . "\n");
} finally {
    if (is_dir($scratch)) {
        child(['rm', '-r', '--', $scratch]);
    }
}
$summary['result'] = array_unique(array_column($summary['criteria'], 'status')) === ['PASS'] ? 'PASS' : 'FAIL';
writeJson("$out/summary.json", $summary);
echo "FINAL RESULT: ", $summary['result'], "\n";
exit($summary['result'] === 'PASS' ? 0 : 1);

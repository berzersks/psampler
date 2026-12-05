<?php
declare(strict_types=1);

function localPhpCommand(): array
{
    $args = [PHP_BINARY, '-n'];
    foreach (file('/proc/self/maps') as $line) {
        if (preg_match('~\s(/[^\n]+/psampler\.so)$~', rtrim($line), $m)) {
            array_push($args, '-d', 'extension=' . $m[1]);
            break;
        }
    }
    return $args;
}

function suiteChecks(string $out, string $scratch, string $repo, array $php, array $rows, array $refs): array
{
    $result = [];
    $corpus = "$scratch/replay.pcm";
    $fp = fopen($corpus, 'wb');
    $indices = array_flip(array_keys($refs['selected']));
    foreach (readRows("$out/queries.jsonl") as $q) {
        if ($q['mode'] !== 'full') {
            continue;
        }
        $pcm = realPcm($rows[$q['id']]['path']);
        $signature = $q['event'] ? 1 + $indices[str_replace('.', ':', $q['event']['fingerprint_id'])] : 0;
        $header = pack('V4', strlen($pcm), (int) ($q['phase'] === 'post'), $signature, $q['event']['elapsed_ms'] ?? 0);
        fpCheck(fwrite($fp, $header) === 16 && fwrite($fp, $pcm) === strlen($pcm), 'write sanitizer replay');
    }
    fclose($fp);
    foreach (['asan' => 'address', 'ubsan' => 'undefined'] as $name => $sanitizer) {
        $compile = ['cc', '-std=c11', '-g', '-O1', '-fno-omit-frame-pointer', '-fno-sanitize-recover=all',
            "-fsanitize=$sanitizer", 'tests/acoustic_fingerprint_asan.c', 'acoustic_fingerprint.c',
            'acoustic_fingerprint_spectrum.c', 'fingerprint_database.c', '-lm', '-o', "$scratch/$name"];
        [$code, $stdout, $stderr] = child($compile, $repo);
        $log = implode(' ', $compile) . "\n" . $stdout . $stderr;
        $result[$name] = $code === 127 ? null : false;
        if (!$code) {
            [$code, $stdout, $stderr] = child(["$scratch/$name", "$scratch/frozen.psdb", $corpus], $repo);
            $log .= $stdout . $stderr;
            $result[$name] = !$code && str_contains($stdout, 'Fingerprint native suite OK')
                && str_contains($stdout, 'identical signature and timing: ' . count($rows));
        }
        file_put_contents("$out/$name.log", $log);
    }

    [$code] = child(['cp', '-R', "$repo/tests", "$scratch/tests"]);
    fpCheck(!$code, 'could not isolate PHPT run');
    putenv('TEST_PHP_EXECUTABLE=' . PHP_BINARY);
    putenv('REPORT_EXIT_STATUS=1');
    putenv('NO_INTERACTION=1');
    $run = function (array $files, array $extra, ?array $cli = null) use ($php, $repo) {
        $opts = [];
        foreach ($extra as $module) {
            array_push($opts, '-d', "extension=$module");
        }
        return child([PHP_BINARY, '-n', "$repo/run-tests.php", ...array_slice($cli ?? $php, 1),
            '--no-progress', '--no-color', ...$opts, ...$files], $repo);
    };
    $modules = array_filter(explode(PATH_SEPARATOR, getenv('FP_PHPT_MODULES') ?: ''));
    $files = glob("$scratch/tests/*.phpt");
    $runs = [$run($files, $modules)];
    if ($modules) {
        $runs[] = $run(["$scratch/tests/byte_buffer_native_no_swoole.phpt"], []);
    }
    if ($abi = getenv('FP_PHPT_ABI')) {
        foreach (['valid' => 'fixture', 'version' => 'rejected'] as $mode => $suffix) {
            putenv("PSAMPLER_SWOOLE_TEST_ABI_MODE=$mode");
            $runs[] = $run(["$scratch/tests/byte_buffer_native_swoole_abi_$suffix.phpt"], [$abi]);
        }
        putenv('PSAMPLER_SWOOLE_TEST_ABI_MODE');
    }
    if ($upstream = getenv('FP_PHPT_UPSTREAM')) {
        $runs[] = $run(["$scratch/tests/byte_buffer_native_swoole_no_buffer.phpt"],
            array_filter([getenv('FP_PHPT_CURL'), $upstream]));
    }
    if ($withoutBridge = getenv('FP_PHPT_NO_BRIDGE')) {
        $runs[] = $run(["$scratch/tests/byte_buffer_native_swoole_unavailable.phpt"], $modules,
            [PHP_BINARY, '-n', '-d', "extension=$withoutBridge"]);
    }
    $log = '';
    $ok = true;
    foreach ($runs as [$code, $stdout, $stderr]) {
        $ok = $ok && !$code && !preg_match('/^(FAIL|BORK|WARN|LEAK) /m', $stdout);
        $log .= $stdout . $stderr;
    }
    preg_match_all('~^PASS .*\[([^]\n]+\.phpt)\]~m', $log, $m);
    $passed = array_unique(array_map('basename', $m[1]));
    $result['phpt_missing'] = array_values(array_diff(array_map('basename', $files), $passed));
    $result['phpt_passed'] = count($passed);
    $result['phpt_total'] = count($files);
    $result['phpt'] = !$ok ? false : ($result['phpt_missing'] ? null : true);
    file_put_contents("$out/phpt.log", $log);
    return $result;
}

function hotPathChecks(array $php, string $dbPath, array $dev, string $scratch, string $out): array
{
    $row = current(array_filter($dev, fn($r) => $r['class'] === 'operadora' && $r['confidence'] === 'alta'));
    $input = "$scratch/probe.pcm";
    file_put_contents($input, substr(realPcm($row['path']), 0, 45000 * 16));
    $probe = [...$php, __DIR__ . '/real-push-probe.php', $dbPath, $input];
    $trace = "$scratch/syscalls";
    [$code, $values, $stderr] = child(['strace', '-qq', '-o', $trace, ...$probe]);
    $io = $allocations = null;
    $calls = [];
    if (!$code && preg_match('/write\(2, "FP_BEGIN[^\n]*\n(.*?)write\(2, "FP_END/s',
            file_get_contents($trace), $match)) {
        $calls = array_values(array_filter(explode("\n", trim($match[1]))));
        $io = count($calls);
    }
    [$code, $stdout, $err] = child(['gdb', '-nx', '-q', '--batch', '-x',
        __DIR__ . '/real-allocations.gdb', '--args', ...$probe]);
    if (!$code && preg_match('/^FP_ZEND_ALLOCATIONS=(\d+)$/m', $stdout)
            && str_contains($stdout, 'exited normally')) {
        preg_match('/^FP_ZEND_ALLOCATIONS=(\d+)$/m', $stdout, $counts);
        $allocations = (int) $counts[1];
    }
    $metrics = json_decode($values, true);
    file_put_contents("$out/hot-path.log", json_encode(compact('metrics', 'calls')) . "\n" . $stderr . $stdout . $err);
    return compact('io', 'allocations', 'metrics');
}

<?php
declare(strict_types=1);

/** Commands take argument vectors and operate exclusively on local files. */
function child(array $args, ?string $cwd = null): array
{
    $err = tmpfile();
    $proc = proc_open($args, [0 => ['file', '/dev/null', 'r'], 1 => ['pipe', 'w'], 2 => $err], $pipes, $cwd);
    $stdout = stream_get_contents($pipes[1]);
    fclose($pipes[1]);
    $code = proc_close($proc);
    rewind($err);
    $stderr = stream_get_contents($err);
    fclose($err);
    return [$code, $stdout, $stderr];
}

function codecPcm(string $codec, string $path, string $python): array
{
    if ($codec === 'G729') {
        return child([$python, __DIR__ . '/real-g729.py', $path]);
    }
    $format = ['PCMA' => 'alaw', 'PCMU' => 'mulaw', 'Opus' => 'opus'][$codec];
    $tmp = tempnam(sys_get_temp_dir(), 'fp-codec-');
    try {
        $args = ['ffmpeg', '-v', 'error', '-nostdin', '-y', '-i', $path];
        if ($codec === 'Opus') {
            array_push($args, '-c:a', 'libopus', '-application', 'voip', '-b:a', '12k');
        }
        [$code, , $err] = child([...$args, '-f', $format, $tmp]);
        if ($code) {
            return [$code, '', $err];
        }
        $input = $codec === 'Opus' ? [] : ['-f', $format, '-ar', '8000', '-ac', '1'];
        return child(['ffmpeg', '-v', 'error', '-nostdin', ...$input, '-i', $tmp, '-ar', '8000',
            '-ac', '1', '-f', 's16le', 'pipe:1']);
    } finally {
        unlink($tmp);
    }
}

function robustness(array $rows, AcousticFingerprintDatabase $bank, array $refs, string $python, string $out): array
{
    $data = $summary = [];
    foreach ($rows as $id => $r) {
        if (!$r['eligible'] || $r['partition'] !== 'test') {
            continue;
        }
        $pcm = realPcm($r['path']);
        $run = function ($condition, $input, $phase, $chunks = [320], $answer = null, $gap = null)
            use ($id, $r, $bank, $refs, &$data, &$summary) {
            [$event, $m] = detectReal($bank, $input, $phase, $chunks, $answer, $gap);
            $g = $event ? $refs['selected'][str_replace('.', ':', $event['fingerprint_id'])] : null;
            $s = $summary[$condition] ?? ['correct' => 0, 'wrong' => 0, 'n' => 0, 'work_limit_hits' => 0];
            $s['correct'] += $g === $r['group'];
            $s['wrong'] += $g !== null && $g !== $r['group'];
            ++$s['n'];
            $s['work_limit_hits'] += $m['work_limit_hits'];
            $summary[$condition] = $s;
            $data[] = ['id' => $id, 'condition' => $condition, 'expected' => $r['group'], 'match' => $g,
                'elapsed_ms' => $event['elapsed_ms'] ?? null, 'phase' => $event['phase'] ?? null];
        };
        foreach ([0.25, 0.6, 1.5] as $gain) {
            $scaled = '';
            foreach (unpack('v*', $pcm) as $n) {
                $signed = $n < 32768 ? $n : $n - 65536;
                $scaled .= pack('v', (int) max(-32768, min(32767, $signed * $gain)));
            }
            $run("gain_$gain", $scaled, $r['phase']);
        }
        for ($i = 0; $i < 20; ++$i) {
            $run("shift_{$i}ms", fpSilence($i) . $pcm, $r['phase']);
        }
        $run('silence_1s', fpSilence(1000) . $pcm, $r['phase']);
        $run('ringback_2s', fpTone(2000, true) . $pcm, $r['phase']);
        $run('odd_fragments', $pcm, $r['phase'], [1, 121, 513, 130, 39]);
        $run('discontinuity_at_600ms', $pcm, $r['phase'], [320], null, 9600);
        $damaged = $pcm;
        for ($p = 4800; $p + 320 <= strlen($pcm); $p += 17 * 320) {
            $damaged = substr_replace($damaged, fpSilence(20), $p, 320);
        }
        $run('loss_every_17_frames', $damaged, $r['phase']);
        // Split the recording at its midpoint without consulting the speech onset.
        $at = intdiv(strlen($pcm), 640) * 320;
        $run('answer_mid_recording', $pcm, 'pre', [320], $at);
        foreach (['PCMA', 'PCMU', 'Opus', 'G729'] as $codec) {
            [$code, $audio, $err] = codecPcm($codec, $r['path'], $python);
            if ($code || $audio === '') {
                $summary[$codec] ??= ['correct' => 0, 'wrong' => 0, 'n' => 0, 'work_limit_hits' => 0];
                $summary[$codec]['not_run'] = ($summary[$codec]['not_run'] ?? 0) + 1;
                $data[] = ['id' => $id, 'condition' => $codec, 'status' => 'NOT_RUN', 'reason' => trim($err)];
                continue;
            }
            $run($codec, $audio, $r['phase']);
        }
    }
    // Replay both recordings of real calls on one detector. Stop feeding pre at its budget.
    foreach ($rows as $id => $r) {
        $post = $rows[$r['attempt'] . ':post'] ?? null;
        if ($r['phase'] !== 'pre' || !$post || $r['partition'] !== 'test') {
            continue;
        }
        $pre = substr(realPcm($r['path']), 0, 45000 * 16);
        [$event, $m] = detectReal($bank, $pre . realPcm($post['path']), 'pre', [320], strlen($pre));
        $phase = ($event['phase'] ?? '') === 'post_answer' ? $post : $r;
        $family = $event ? $refs['selected'][str_replace('.', ':', $event['fingerprint_id'])] : null;
        if ($r['eligible'] || $post['eligible']) {
            $key = 'paired_call_with_priority_recording';
            $summary[$key] ??= ['correct' => 0, 'wrong' => 0, 'n' => 0, 'work_limit_hits' => 0];
            ++$summary[$key]['n'];
            $ok = $event && $phase['eligible'] && $family === $phase['group'];
            $summary[$key]['correct'] += $ok;
            $summary[$key]['wrong'] += $event && !$ok;
            $summary[$key]['work_limit_hits'] += $m['work_limit_hits'];
        }
        $data[] = ['id' => $r['attempt'], 'condition' => 'paired_call', 'match' => $event,
            'expected_pre' => $r['group'], 'expected_post' => $post['group'], 'detected_family' => $family,
            'work_limit_hits' => $m['work_limit_hits']];
    }
    writeRows("$out/robustness.jsonl", $data);
    return $summary;
}

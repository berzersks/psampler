--TEST--
Acoustic fingerprint rejects invalid options and input and fails inconclusive on work saturation
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';
$pcm = fpSequence(341);
$b = new AcousticFingerprintDatabase();
fpThrows(ValueError::class, fn() => new AcousticFingerprintDatabase(['rate' => 8000]));
fpThrows(ValueError::class, fn() => new AcousticFingerprintDetector($b));
foreach (["", "with space", "null\0id", str_repeat('x', 129)] as $id) {
    fpThrows(ValueError::class, fn() => $b->add($id, $pcm));
}
foreach (['', $pcm . "\0", fpSilence(30001), fpSilence(1000), fpTone(1500), fpTone(1600, true), fpNoise(1500)] as $input) {
    fpThrows(ValueError::class, fn() => $b->add('id', $input));
}
foreach ([[0 => 'numeric key'], ['array' => []], ['object' => new stdClass()], ['classification' => 2],
          ['classification' => "with space"], ['classification' => ''], ['group' => str_repeat('a', 1025)],
          array_fill_keys(range('a', 'e'), str_repeat('a', 1024))] as $metadata) {
    fpThrows(ValueError::class, fn() => $b->add('id', $pcm, $metadata));
}
fpCheck($b->count() === 0 && $b->stats()['postings'] === 0, 'invalid adds did not mutate the bank');
$b->add('id', $pcm);
$b->seal();
foreach ([
    ['max_pre_answer_ms' => 0], ['max_post_answer_ms' => PHP_INT_MAX], ['min_match_ms' => 499],
    ['min_match_score' => NAN], ['min_match_score' => INF], ['min_match_score' => '0.6'], ['typo' => 1],
] as $options) {
    fpThrows(ValueError::class, fn() => new AcousticFingerprintDetector($b, options: $options));
}
fpThrows(ValueError::class, fn() => new AcousticFingerprintDetector($b, sampleRate: 16000));
fpThrows(ValueError::class, fn() => new AcousticFingerprintDetector($b, frameDurationMs: 25));
$d = new AcousticFingerprintDetector($b);
$d->push("a");
$before = $d->state();
fpThrows(ValueError::class, fn() => $d->push(str_repeat('x', 240001)));
fpThrows(TypeError::class, fn() => $d->pushBuffer(new stdClass()));
fpThrows(ValueError::class, fn() => $d->pushBuffer(new PcmBuffer(16000, 1)));
fpThrows(ValueError::class, fn() => $d->pushBuffer(new PcmBuffer(8000, 2)));
$oversized = new PcmBuffer(8000, 1);
$oversized->append(str_repeat('x', 240002));
fpThrows(ValueError::class, fn() => $d->pushBuffer($oversized));
fpCheck($d->pushBuffer(new PcmBuffer(8000, 1)) === null && $d->state() === $before, 'validation is transactional');

$path = tempnam(sys_get_temp_dir(), 'psdb-work-');
try {
    $b->save($path);
    $bytes = file_get_contents($path);
    $header = substr($bytes, 0, 64);
    $postings = 64 + unpack('V', $header, 40)[1];
    $windows = unpack('v', $bytes, 68)[1];
    $anchors = [];
    for ($i = $postings; $i < strlen($bytes) - 4; $i += 8) {
        $post = unpack('Vhash/vsignature/vframe', $bytes, $i);
        $anchors[$post['frame']][] = $post['hash'];
    }
    $selected = [];
    foreach ($anchors as $at => $hashes) {
        if (count($hashes) >= 12) {
            $selected = array_slice($hashes, 0, 12);
            break;
        }
    }
    fpCheck(count($selected) === 12, 'fixture exposes a dense anchor');
    $references = '';
    $rows = [];
    for ($id = 0; $id < 48; ++$id) {
        $key = "r$id";
        $references .= pack('vvvv', strlen($key), 0, $windows, 0) . $key;
        // Each group supplies 24 alignment rows for its three hashes.
        foreach (array_slice($selected, 3 * intdiv($id, 12), 3) as $hash) {
            foreach ([4, 8] as $frame) {
                $rows[] = [$hash, $id, $frame];
            }
        }
        // These valid hashes have a different low bin and are common across all IDs.
        for ($i = 0; $i < 12; ++$i) {
            $rows[] = [(5 | (7 << 6) | (9 << 12) | ((13 + $i) << 18)), $id, 3 * $i];
        }
    }
    sort($rows, SORT_REGULAR);
    $data = '';
    foreach ($rows as [$hash, $id, $frame]) {
        $data .= pack('Vvv', $hash, $id, $frame);
    }
    $header = substr_replace($header, pack('VVVV', 48, count($rows), strlen($references), strlen($data)), 32, 16);
    file_put_contents($path, fpCrc($header . $references . $data));
    $loaded = AcousticFingerprintDatabase::load($path);
    $d = new AcousticFingerprintDetector($loaded);
    fpCheck($loaded->stats()['common_hashes'] >= 12 && $d->push($pcm) === null
        && $d->metrics()['work_limit_hits'] > 0, 'saturated work never confirms a match');
} finally {
    unlink($path);
}
echo "fingerprint limits OK\n";
?>
--EXPECT--
fingerprint limits OK

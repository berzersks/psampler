--TEST--
PSDB persistence, metadata, strict decoding and atomic replacement
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';
$pcm = fpSequence(341);
$bank = new AcousticFingerprintDatabase();
$path = tempnam(sys_get_temp_dir(), 'psdb-');
$copy = tempnam(sys_get_temp_dir(), 'psdb-');
try {
    fpCheck(!$bank->stats()['sealed'] && $bank->count() === 0, 'empty builder');
    fpThrows(RuntimeException::class, fn() => $bank->save($path));
    $bank->add('id', $pcm, ['classification' => 'announcement', 'group' => "synthetic\0label"]);
    $bank->add('second', fpSequence(581), ['group' => 'second']);
    fpThrows(ValueError::class, fn() => $bank->add('id', $pcm));
    $bank->seal();
    $bank->seal();
    fpCheck($bank->count() === 2 && $bank->stats()['indexed_hashes'] > 0, 'sealed bank');
    fpThrows(RuntimeException::class, fn() => $bank->add('new', $pcm));
    $bank->save($path);
    $bytes = file_get_contents($path);
    fpCheck(file_get_contents($path, false, null, 0, 8) === "PSDB\r\n\x1a\n", 'magic');
    $loaded = AcousticFingerprintDatabase::load(path: $path);
    fpCheck($loaded->count() === 2 && $loaded->stats()['sealed'], 'ready to query');
    $event = (new AcousticFingerprintDetector($loaded))->push($pcm);
    fpCheck($event !== null && $event['classification'] === 'announcement', 'loaded metadata');
    $event = (new AcousticFingerprintDetector($loaded))->push(fpSequence(581));
    fpCheck($event !== null && $event['classification'] === 'unknown', 'metadata default');
    $loaded->save($copy);
    fpCheck(file_get_contents($copy) === $bytes, 'explicit byte-level round trip with binary metadata');

    $payload = substr($bytes, 0, -4);
    $refBytes = unpack('V', $bytes, 40)[1];
    $posting = 64 + $refBytes;
    $secondRef = 64 + 8 + 2 + unpack('v', $bytes, 66)[1];
    $duplicate = substr_replace($payload, 'id', $secondRef + 8, 6);
    $duplicate = substr_replace($duplicate, pack('v', 2), $secondRef, 2);
    $duplicate = substr_replace($duplicate, pack('V', $refBytes - 4), 40, 4);
    foreach ([
        substr($bytes, 0, 55), substr($bytes, 0, -1), $bytes . '!',
        'X' . substr($bytes, 1), substr_replace($bytes, '!', -1, 1),
        fpCrc(substr_replace($payload, pack('v', 2), 8, 2)),
        fpCrc(substr_replace($payload, pack('v', 1), 10, 2)),
        fpCrc(substr_replace($payload, pack('V', 0xffffffff), 36, 4)),
        fpCrc(substr_replace($payload, pack('V', 0xffffffff), 40, 4)),
        fpCrc(substr_replace($payload, pack('v', 4097), 66, 2)),
        fpCrc(substr_replace($payload, ' ', 74 + 3, 1)),
        fpCrc(substr_replace($payload, pack('v', 9999), $posting + 4, 2)),
        fpCrc(substr_replace($payload, pack('v', 65535), $posting + 6, 2)),
        fpCrc(substr_replace($payload, pack('V', 0xffffffff), $posting, 4)),
        fpCrc($duplicate),
        fpCrc(substr_replace($payload, substr($payload, $posting, 8), $posting + 8, 8)),
    ] as $broken) {
        file_put_contents($copy, $broken);
        fpThrows(RuntimeException::class, fn() => AcousticFingerprintDatabase::load($copy));
    }
    $loaded->save($path);
    fpCheck(file_get_contents($path) === $bytes, 'complete atomic replacement');
} finally {
    unlink($path);
    unlink($copy);
}

$empty = new AcousticFingerprintDatabase();
$empty->seal();
fpCheck((new AcousticFingerprintDetector($empty))->push($pcm) === null, 'empty bank is inert');
echo "fingerprint persistence OK\n";
?>
--EXPECT--
fingerprint persistence OK

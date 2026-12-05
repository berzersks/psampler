--TEST--
Acoustic fingerprint expires isolated candidates in a bank of 1000 signatures
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';

$known = fpSequence(341);
$bank = new AcousticFingerprintDatabase();
$bank->add('reference_0', $known);
for ($i = 1; $i < 1000; ++$i) {
    $bank->add('reference_' . $i, fpSequence(997 + $i * 53));
}
$bank->seal();

$detector = new AcousticFingerprintDetector($bank);
$query = fpSilence(400) . fpScale($known, 0.70, 20);
$event = fpFeed($detector, $query, [320]);
fpCheck($event !== null && $event['fingerprint_id'] === 'reference_0'
    && $event['alignment_offset_ms'] === 400, 'large bank recognizes the reference');
fpCheck($detector->metrics()['work_limit_hits'] === 0, 'isolated votes do not exhaust the candidate budget');

$detector->reset();
fpCheck(fpFeed($detector, $query, [193, 320, 15, 640]) === $event, 'fragmentation preserves the result');

$detector->reset();
fpCheck(fpFeed($detector, fpSequence(15137), [320]) === null
    && $detector->metrics()['hashes_generated'] > 0, 'unrelated audio with landmarks remains inconclusive');

// Different seeds can describe the same acoustic sequence at shifted positions.
$overlap = fpSequence(61277);
$registered = fpSequence(997 + 409 * 53);
fpCheck(substr($registered, 1740 * 16) === substr($overlap, 0, 660 * 16), 'shared PCM control');
$detector->reset();
$event = fpFeed($detector, $overlap, [320]);
fpCheck($event !== null && $event['fingerprint_id'] === 'reference_409', 'genuine shared excerpt is recognized');
echo "fingerprint large bank OK\n";
?>
--EXPECT--
fingerprint large bank OK

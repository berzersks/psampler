--TEST--
Acoustic landmarks recognize a registered sequence and leave ambiguous audio pending
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';
$pcm = fpSequence(341);
$bank = fpBank($pcm);
$d = new AcousticFingerprintDetector(database: $bank);
$event = $d->push($pcm);
fpCheck($event !== null && $event['event'] === 'fingerprint.matched' && $event['final'], 'exact event');
fpCheck($event['classification'] === 'voicemail' && $event['fingerprint_id'] === 'known', 'reference identity');
fpCheck($event['phase'] === 'pre_answer' && $event['post_answer_ms'] === 0, 'pre-answer phase');
fpCheck($event['distinct_hashes'] >= 12 && $event['matched_hashes'] >= $event['distinct_hashes']
    && $event['matched_duration_ms'] >= 500, 'independent temporal evidence');
fpCheck($event['match_score'] >= 0.60 && $event['match_score'] <= 1, 'score range');
fpCheck($d->push($pcm) === null && $d->metrics()['matches_found'] === 1, 'exactly one event');

$d->reset();
$shifted = fpSilence(407) . fpTone(800, true) . fpScale($pcm, 0.57, 20);
$event = fpFeed($d, $shifted, [301, 641, 5, 177]);
fpCheck($event !== null && $event['fingerprint_id'] === 'known'
    && abs($event['alignment_offset_ms'] - 1207) <= 40 && $event['match_start_ms'] >= 1160,
    'off-grid silence, ringback, gain and small additive noise');

$d->reset();
$withLoss = substr_replace($pcm, fpSilence(20), 300 * 16, 20 * 16);
fpCheck(fpFeed($d, $withLoss, [320]) !== null, 'short interruption with time preserved');
foreach ([fpSequence(61277), fpSilence(2000), fpTone(2000), fpTone(2400, true), fpNoise(2000)] as $negative) {
    $d->reset();
    fpCheck($d->push($negative) === null && $d->metrics()['matches_found'] === 0, 'negative control');
}
$speech = file_get_contents(__DIR__ . '/acoustic-fixtures/speech.pcm');
fpCheck(is_string($speech), 'repository speech fixture available');
$d->reset();
fpCheck(fpFeed($d, $speech, [240000]) === null, 'unregistered synthetic speech');

$overlap = 10 * 480 * 2;
$similar = substr($pcm, 0, $overlap) . substr(fpSequence(823), $overlap);
$bank = new AcousticFingerprintDatabase();
$bank->add('first', $pcm, ['classification' => 'voicemail']);
$bank->add('similar', $similar, ['classification' => 'announcement']);
$bank->seal();
$d = new AcousticFingerprintDetector($bank, options: ['min_match_ms' => 1000]);
fpCheck($d->push($pcm)['fingerprint_id'] === 'first', 'resolves a similar competing signature');

$bank = new AcousticFingerprintDatabase();
$bank->add('a', $pcm, ['classification' => 'voicemail']);
$bank->add('b', $pcm, ['classification' => 'announcement']);
$bank->seal();
$d = new AcousticFingerprintDetector($bank);
fpCheck($d->push($pcm) === null && $d->metrics()['ambiguous_matches'] > 0, 'cross-class tie');
foreach ([['A', 'voicemail', true], ['B', 'voicemail', false], ['A', 'announcement', false]] as [$group, $class, $compatible]) {
    $bank = new AcousticFingerprintDatabase();
    $bank->add('one', $pcm, ['group' => 'A', 'classification' => 'voicemail']);
    $bank->add('two', $pcm, ['group' => $group, 'classification' => $class]);
    $bank->seal();
    fpCheck(((new AcousticFingerprintDetector($bank))->push($pcm) !== null) === $compatible, 'explicit semantic group');
}
// Low fundamental with two weak changing bands. The three-peak path rejects every window.
$voice = '';
$seed = 119;
for ($symbol = 0; $symbol < 40; ++$symbol) {
    $low = 4 + (fpRandom($seed) >> 8) % 5;
    $mid = 13 + (fpRandom($seed) >> 8) % 10;
    $high = 28 + (fpRandom($seed) >> 8) % 15;
    $amplitude = 1000 + 1000 * ((fpRandom($seed) >> 8) % 3);
    for ($i = 0; $i < 480; ++$i) {
        $phase = 2 * M_PI * $i / 256;
        $sample = 9000 * sin($low * $phase) + $amplitude * sin($mid * $phase) + 1800 * cos($high * $phase);
        $voice .= pack('v', (int) (min(1.0, $i / 36, (479 - $i) / 36) * $sample));
    }
}
$d = new AcousticFingerprintDetector(fpBank($voice));
$event = fpFeed($d, fpSilence(407) . fpScale($voice, .7), [320]);
fpCheck($event !== null && $d->metrics()['valid_spectra'] === 0 && $d->metrics()['band_anchors'] > 0,
    'band trajectories recognize speech-like spectra after an off-grid prefix');
echo "fingerprint evidence OK\n";
?>
--EXPECT--
fingerprint evidence OK

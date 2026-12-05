--TEST--
Acoustic fingerprint streaming fragmentation, budgets and media boundaries
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';
$pcm = fpSequence(341);
$bank = fpBank($pcm);
$audio = fpSilence(200) . $pcm;
$single = new AcousticFingerprintDetector($bank);
$expected = $single->push($audio);
fpCheck($expected !== null, 'baseline match');

foreach ([10, 20, 30, 40, 60] as $ms) {
    $d = new AcousticFingerprintDetector($bank, frameDurationMs: $ms);
    fpCheck(fpFeed($d, $audio, [$ms * 16]) === $expected, "nominal $ms ms chunks");
    fpCheck($d->metrics()['samples_processed'] === $single->metrics()['samples_processed'], 'same final sample');
    fpCheck($d->metrics()['frames_processed'] === intdiv($d->metrics()['samples_processed'], 8 * $ms), 'nominal counter');
}
$d = new AcousticFingerprintDetector($bank);
fpCheck(fpFeed($d, $audio, [1, 3, 102, 511, 1601, 2, 9]) === $expected, 'irregular odd chunks');
$d->reset();
fpCheck(fpFeed($d, $audio, [2, 642, 400, 26], true) === $expected, 'PcmBuffer parity');
$d->reset();
fpCheck($d->push($audio[0]) === null && $d->state()['pending_bytes'] === 1, 'partial sample');
$before = $d->state();
fpCheck($d->push('') === null && $d->state() === $before, 'empty push');
$d->push(substr($audio, 1, 510));
fpCheck($d->state()['pending_bytes'] === 1 && $d->metrics()['fft_windows_processed'] === 0, 'no FFT at 255 samples');
$d->push($audio[511]);
fpCheck($d->metrics()['fft_windows_processed'] === 1 && $d->state()['window_samples'] === 96,
    'FFT at 256 samples with 96 overlap');
$d->push(substr($audio, 512, 320));
fpCheck($d->metrics()['fft_windows_processed'] === 2, 'hop at 416 samples');
$d->reset();
fpCheck($d->push(fpSilence(15000)) === null && $d->metrics()['samples_processed'] === 120000,
    'full 240000-byte push');

$d->reset();
$cut = 367 * 16 + 1;
fpCheck($d->push(substr($pcm, 0, $cut)) === null && $d->state()['pending_bytes'] === 1, 'pending across answer');
$d->markAnswered();
$d->markAnswered();
$event = fpFeed($d, substr($pcm, $cut), [303, 400, 17]);
fpCheck($event !== null && $event['phase'] === 'post_answer' && $d->state()['pre_answer_ms'] === 367
    && $d->state()['match_start_ms'] < 367 && $event['post_answer_ms'] > 0, 'cross-answer match and clocks');

$d = new AcousticFingerprintDetector($bank, options: ['max_pre_answer_ms' => 210, 'max_post_answer_ms' => 2400]);
fpCheck($d->push($pcm) === null && $d->state()['status'] === 'exhausted', 'pre-answer cap');
fpCheck($d->state()['elapsed_ms'] === 210 && $d->state()['window_samples'] === 0, 'pre cap discards overlap');
$before = $d->metrics();
fpCheck($d->push($pcm) === null && $d->metrics() === $before, 'exhaustion is stable');
$d->markAnswered();
$event = $d->push($pcm);
fpCheck($event !== null && $event['phase'] === 'post_answer' && $event['match_start_ms'] >= 210,
    'fresh post-answer budget');
$d = new AcousticFingerprintDetector($bank, options: ['max_post_answer_ms' => 125]);
$d->markAnswered();
fpCheck($d->push($pcm) === null && $d->state()['status'] === 'exhausted'
    && $d->state()['post_answer_ms'] === 125, 'post-answer cap');
$d->markAnswered();
fpCheck($d->state()['status'] === 'exhausted', 'repeated answer never resets budgets');

$d = new AcousticFingerprintDetector($bank);
$cut = 390 * 16;
$d->push(substr($pcm, 0, $cut + 1));
$d->markAnswered();
$d->discontinuity();
fpCheck($d->state()['post_answer_ms'] === 0 && $d->state()['pending_bytes'] === 0
    && $d->state()['window_samples'] === 0 && $d->metrics()['active_candidates'] === 0, 'clear partial state');
fpCheck($d->push(substr($pcm, $cut, 390 * 16)) === null, 'no cross-discontinuity match');
fpCheck($d->metrics()['discontinuities'] === 1 && $d->state()['elapsed_ms'] === 780, 'preserve clocks');
$d->discontinuity();
fpCheck($d->push($pcm) !== null, 'fresh segment can match');
$d->reset();
fpCheck($d->state()['status'] === 'searching' && !$d->state()['answered']
    && $d->metrics()['samples_processed'] === 0 && $d->metrics()['discontinuities'] === 0, 'full reset');
echo "fingerprint streaming OK\n";
?>
--EXPECT--
fingerprint streaming OK

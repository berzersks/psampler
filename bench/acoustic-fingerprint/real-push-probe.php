<?php
declare(strict_types=1);
require_once __DIR__ . '/real-data.php';

$bank = AcousticFingerprintDatabase::load($argv[1]);
$chunks = str_split(file_get_contents($argv[2]), 320);
$d = new AcousticFingerprintDetector($bank);
fwrite(STDERR, "FP_BEGIN\n");
foreach ($chunks as $chunk) {
    if ($d->push($chunk) !== null) {
        throw new RuntimeException('probe requires continuous no-event processing');
    }
}
fwrite(STDERR, "FP_END\n");
$m = $d->metrics();
fpCheck($m['index_lookups'] > 0 && $m['samples_processed'] * 2 === strlen(implode('', $chunks)),
    'probe did not process all input');
echo json_encode($m, JSON_THROW_ON_ERROR), "\n";

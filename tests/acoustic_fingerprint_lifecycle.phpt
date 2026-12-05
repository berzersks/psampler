--TEST--
Acoustic fingerprint Zend ownership, immutable database and object restrictions
--EXTENSIONS--
psampler
--FILE--
<?php
require __DIR__ . '/acoustic_fingerprint_fixtures.php';
$pcm = fpSequence(341);
$bank = fpBank($pcm);
$a = new AcousticFingerprintDetector($bank);
$b = new AcousticFingerprintDetector($bank);
$weak = WeakReference::create($bank);
foreach ([$bank, $a] as $object) {
    fpCheck((new ReflectionClass($object))->isFinal(), 'final class');
    fpThrows(Error::class, fn() => clone $object);
    fpThrows(Exception::class, fn() => serialize($object));
    fpThrows(Error::class, function () use ($object) { $object->dynamic = 1; });
}
unset($object);
fpThrows(Error::class, fn() => $bank->__construct());
fpThrows(Error::class, fn() => $a->__construct($bank));
foreach ([AcousticFingerprintDatabase::class => 'count', AcousticFingerprintDetector::class => 'state'] as $class => $method) {
    try {
        $raw = (new ReflectionClass($class))->newInstanceWithoutConstructor();
    } catch (ReflectionException) {
        continue;
    }
    fpThrows(Error::class, fn() => $raw->$method());
}
$metrics = $a->metrics();
fpCheck($metrics['shared_database_bytes'] === $bank->stats()['memory_bytes']
    && $metrics['memory_bytes'] <= 32768, 'shared index and own state');
unset($bank);
fpCheck($weak->get() !== null, 'detectors retain bank');
$a->markAnswered();
fpCheck($a->push($pcm)['phase'] === 'post_answer' && $b->metrics()['samples_processed'] === 0, 'independent state');
unset($a);
gc_collect_cycles();
fpCheck($weak->get() !== null && $b->push($pcm)['phase'] === 'pre_answer', 'remaining detector is valid');
unset($b);
fpCheck($weak->get() === null, 'last detector released bank');
echo "fingerprint ownership OK\n";
?>
--EXPECT--
fingerprint ownership OK

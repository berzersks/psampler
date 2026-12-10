--TEST--
Frozen native AMD model ownership, PCM ingress, batching and fail-open decisions
--EXTENSIONS--
psampler
--SKIPIF--
<?php
if (!class_exists('NativeAmdModel', false)) {
    echo 'skip native AMD is disabled';
}
?>
--FILE--
<?php
function amdCheck(bool $condition, string $message): void
{
    if (!$condition) {
        throw new RuntimeException($message);
    }
}

function amdRejects(callable $operation, string $exceptionClass): void
{
    try {
        $operation();
    } catch (Throwable $exception) {
        amdCheck($exception instanceof $exceptionClass, get_class($exception));
        return;
    }
    throw new RuntimeException("Expected $exceptionClass");
}

amdCheck(NativeAmdModel::PROFILE === '53762aede5c8' && NativeAmdModel::ABI_VERSION === 1, 'identity');
$model = new NativeAmdModel();
$scalar = new NativeAmdSession($model);
$batched = new NativeAmdSession($model);
$batch = new NativeAmdBatch($model, 2);
amdRejects(fn () => $scalar->__construct($model), Error::class);
amdRejects(fn () => new NativeAmdBatch($model, 33), ValueError::class);
amdRejects(fn () => clone $scalar, Error::class);
amdRejects(fn () => serialize($batch), Exception::class);
unset($model);

$frame = str_repeat("\0", 320);
$tail = str_repeat("\0", 34);
amdRejects(fn () => $scalar->submit(substr($frame, 0, 319)), ValueError::class);
amdRejects(fn () => $scalar->finish($frame), ValueError::class);
amdRejects(fn () => $scalar->finish("\0"), ValueError::class);
amdRejects(fn () => $scalar->work(-1), ValueError::class);
amdCheck($scalar->work() === NativeAmdSession::BUSY, 'empty queue');
amdCheck($scalar->snapshot()['label'] === NativeAmdSession::PENDING, 'independent pending session');

$buffer = new PcmBuffer(8000, 1);
$buffer->append($frame);
$wrong = new PcmBuffer(16000, 1);
$wrong->append($frame);
amdRejects(fn () => $batched->submitBuffer($wrong), ValueError::class);
amdCheck($batched->submitBuffer($buffer, true) === NativeAmdSession::OK, 'tagged buffer');
$buffer->clear();
amdCheck($scalar->submit($frame, true) === NativeAmdSession::OK, 'tagged scalar');
amdCheck($batch->tick([$batched, $batched]) === NativeAmdSession::INVALID, 'duplicate entry');
amdRejects(fn () => $batch->tick([$batched, 42]), TypeError::class);
amdCheck($batched->snapshot()['backlog'] === 1, 'invalid batch advanced the session');
amdCheck($scalar->finish($tail) === NativeAmdSession::OK, 'scalar finish');
amdCheck($batched->finish($tail) === NativeAmdSession::OK, 'batch finish');
for ($i = 0; $i < 3; $i++) {
    $scalar->work();
    $batch->tick([$batched]);
}
$finished = $scalar->snapshot();
amdCheck($finished === $batched->snapshot(), 'tagged scalar and batch parity');
amdCheck($finished['complete'] && $finished['label'] === NativeAmdSession::HUMAN
    && $finished['reason'] === NativeAmdSession::REASON_WINDOW_END
    && $finished['decision_samples'] === 177, 'partial EOF clock');
amdCheck($scalar->submit($frame) === NativeAmdSession::DONE, 'terminal decision');
amdCheck($scalar->reset() === NativeAmdSession::OK && !$scalar->snapshot()['complete'], 'reset');
amdCheck($scalar->discontinuity() === NativeAmdSession::DONE
    && $scalar->snapshot()['reason'] === NativeAmdSession::REASON_DISCONTINUITY, 'declared gap');
amdCheck($scalar->reset() === NativeAmdSession::OK, 'reset after gap');
for ($i = 0; $i < 8; $i++) {
    amdCheck($scalar->submit($frame) === NativeAmdSession::OK, 'queue capacity');
}
amdCheck($scalar->submit($frame) === NativeAmdSession::OVERLOAD, 'queue overflow');
$preserved = $scalar->snapshot();
amdCheck($preserved['label'] === NativeAmdSession::HUMAN
    && $preserved['reason'] === NativeAmdSession::REASON_OVERLOAD && $preserved['rejected'] === 1,
    'overflow preserves the call');
echo "native AMD lifecycle OK\n";
?>
--EXPECT--
native AMD lifecycle OK

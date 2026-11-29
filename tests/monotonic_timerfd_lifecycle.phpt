--TEST--
MonotonicTimerFd owns a single descriptor and rejects invalid operations
--EXTENSIONS--
psampler
--SKIPIF--
<?php
if (!class_exists('MonotonicTimerFd')) die('skip Linux timerfd with 64-bit PHP required');
if (!is_dir('/proc/self/fd')) die('skip /proc/self/fd required for descriptor lifecycle');
?>
--FILE--
<?php
declare(strict_types=1);

function check(bool $condition, string $message): void {
    if (!$condition) throw new RuntimeException($message);
}

function rejects(callable $operation, string $class): void {
    try {
        $operation();
    } catch (Throwable $error) {
        if ($error instanceof $class) return;
        throw $error;
    }
    throw new RuntimeException("Expected $class");
}

function isTimerFd(int $fd): bool {
    $path = "/proc/self/fd/$fd";
    clearstatcache(true, $path);
    return @readlink($path) === 'anon_inode:[timerfd]';
}

$timer = new MonotonicTimerFd();
$fd = $timer->fd();
check(isTimerFd($fd), 'Object did not create a timerfd');
rejects(fn() => $timer->armAbsoluteNs(0), ValueError::class);
rejects(fn() => $timer->armAbsoluteNs(-1), ValueError::class);
rejects(fn() => $timer->armAbsoluteNs('1'), TypeError::class);
rejects(fn() => $timer->armAbsoluteNs(), ArgumentCountError::class);
rejects(fn() => $timer->__construct(), Error::class);
rejects(fn() => clone $timer, Error::class);
rejects(fn() => serialize($timer), Exception::class);
rejects(fn() => unserialize('O:16:"MonotonicTimerFd":0:{}'), Exception::class);
rejects(fn() => $timer->extra = 1, Error::class);
check($timer->fd() === $fd && isTimerFd($fd), 'Rejected operation replaced descriptor');

$timer->close();
check(!isTimerFd($fd), 'Explicit close leaked the descriptor');
foreach ([
    fn() => $timer->fd(),
    fn() => $timer->armAbsoluteNs(1),
    fn() => $timer->disarm(),
    fn() => $timer->consume(),
    fn() => $timer->__construct(),
] as $operation) {
    rejects($operation, Error::class);
}
unset($operation);

// Another timer may reuse the closed descriptor number.
$other = new MonotonicTimerFd();
$otherFd = $other->fd();
$timer->close();
unset($timer);
check(isTimerFd($otherFd), 'Double close affected another descriptor');
unset($other);
check(!isTimerFd($otherFd), 'Destructor leaked the descriptor');

echo "ownership, closed state, parameter errors and destructor OK\n";
?>
--EXPECT--
ownership, closed state, parameter errors and destructor OK

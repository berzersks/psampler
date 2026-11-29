--TEST--
MonotonicTimerFd arms absolute one-shot deadlines, drains one expiry and disarms
--EXTENSIONS--
psampler
--SKIPIF--
<?php
if (!class_exists('MonotonicTimerFd')) die('skip Linux timerfd with 64-bit PHP required');
?>
--FILE--
<?php
declare(strict_types=1);

function check(bool $condition, string $message): void {
    if (!$condition) throw new RuntimeException($message);
}

$timer = new MonotonicTimerFd();
check($timer->fd() >= 0 && $timer->consume() === false, 'New timer is not disarmed');

$timer->armAbsoluteNs(hrtime(true) + 60_000_000_000);
check($timer->consume() === false, 'Future timer expired early');

$deadline = hrtime(true) + 5_000_000;
$timer->armAbsoluteNs($deadline);
$limit = $deadline + 1_000_000_000;
do {
    if ($timer->consume()) {
        $expired = true;
        break;
    }
    usleep(1000);
} while (hrtime(true) < $limit);

check(($expired ?? false) && hrtime(true) >= $deadline, 'Rearmed deadline did not expire');
check($timer->consume() === false, 'Timer emitted more than one expiry');

// A positive deadline in the past is valid and immediately due.
$timer->armAbsoluteNs(1);
$limit = hrtime(true) + 1_000_000_000;
do {
    if ($timer->consume()) {
        $pastExpired = true;
        break;
    }
    usleep(1000);
} while (hrtime(true) < $limit);
check($pastExpired ?? false, 'Past absolute deadline did not expire');

$timer->armAbsoluteNs(1);
$timer->disarm();
$timer->disarm();
check($timer->consume() === false, 'Disarm left a pending timer expiry');
echo "absolute timer, one-shot consumption and disarm OK\n";
?>
--EXPECT--
absolute timer, one-shot consumption and disarm OK

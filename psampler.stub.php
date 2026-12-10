<?php
/** @generate-function-entries */

/** Copy a range from a registered native binary producer into an independent string. */
function psampler_binary_slice(object $source, int $offset = 0, ?int $length = null): string {}

/** Experimental: hydrates RTP fields; returns owned header, or null in legacy malformed mode. */
function psampler_rtp_parse(object $source, int $packetLength, object $target, bool $strict = true): ?string {}

#if defined(PSAMPLER_HAVE_TIMERFD) && SIZEOF_ZEND_LONG == 8
/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class MonotonicTimerFd
{
    public function __construct() {}

    /** Borrow the descriptor while this object owns it. */
    public function fd(): int {}

    /** Arm a one-shot CLOCK_MONOTONIC deadline in nanoseconds. */
    public function armAbsoluteNs(int $deadlineNs): void {}

    public function disarm(): void {}

    /** Drain a pending expiration without waiting. */
    public function consume(): bool {}

    public function close(): void {}
}
#endif

/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class AcousticFingerprintDatabase
{
    public function __construct(array $options = []) {}
    public function add(string $id, string $pcm, array $metadata = []): void {}
    public function seal(): void {}
    public function save(string $path): void {}
    public static function load(string $path): AcousticFingerprintDatabase {}
    public function count(): int {}
    public function stats(): array {}
}

/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class AcousticFingerprintDetector
{
    public function __construct(
        AcousticFingerprintDatabase $database,
        int $sampleRate = 8000,
        int $frameDurationMs = 20,
        array $options = []
    ) {}
    public function push(string $pcm): ?array {}
    public function pushBuffer(PcmBuffer $pcm): ?array {}
    public function markAnswered(): void {}
    public function discontinuity(): void {}
    public function state(): array {}
    public function metrics(): array {}
    public function reset(): void {}
}

#ifdef PSAMPLER_HAVE_NATIVE_AMD
/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class NativeAmdModel
{
    public const PROFILE = '53762aede5c8';
    public const ABI_VERSION = 1;

    public function __construct() {}
}

/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class NativeAmdSession
{
    public const OK = 0;
    public const BUSY = 1;
    public const DONE = 2;
    public const INVALID = -1;
    public const OVERLOAD = -2;
    public const RUNTIME = -3;

    public const PENDING = 0;
    public const HUMAN = 1;
    public const MACHINE = 2;

    public const REASON_NONE = 0;
    public const REASON_EXPRESSION = 2;
    public const REASON_PERIODIC_TONE = 3;
    public const REASON_WINDOW_END = 4;
    public const REASON_DISCONTINUITY = 5;
    public const REASON_OVERLOAD = 6;
    public const REASON_RUNTIME = 7;

    public const SAMPLE_RATE = 8000;
    public const PACKET_SAMPLES = 160;
    public const WINDOW_SAMPLES = 80000;

    public function __construct(NativeAmdModel $model) {}
    public function submit(string $pcm, bool $substituted = false): int {}
    public function submitBuffer(PcmBuffer $pcm, bool $substituted = false): int {}
    public function finish(string $tail = ""): int {}
    public function work(int $phoneticBudget = 8): int {}
    public function snapshot(): array {}
    public function discontinuity(): int {}
    public function reset(): int {}
}

/**
 * @not-serializable
 * @no-dynamic-properties
 */
final class NativeAmdBatch
{
    public const MAX_SESSIONS = 32;

    public function __construct(NativeAmdModel $model, int $capacity = 32) {}
    public function tick(array $sessions, int $phoneticBudget = 8): int {}
}
#endif

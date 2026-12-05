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

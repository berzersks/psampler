<?php

declare(strict_types=1);

function fpCheck(bool $condition, string $message): void
{
    if (!$condition) {
        throw new RuntimeException($message);
    }
}

function fpThrows(string $class, callable $call): void
{
    try {
        $call();
    } catch (Throwable $e) {
        if ($e instanceof $class) {
            return;
        }
        throw $e;
    }
    throw new RuntimeException("Expected $class");
}

function fpRandom(int &$seed): int
{
    return $seed = (25173 * $seed + 13849) & 0xffff;
}

/** Three simultaneous, separated bands with independent 60 ms trajectories. */
function fpSequence(int $seed, int $symbols = 40): string
{
    $pcm = '';
    for ($symbol = 0; $symbol < $symbols; ++$symbol) {
        $low = 12 + 2 * (fpRandom($seed) >> 8) % 20;
        $middle = 44 + 2 * (fpRandom($seed) >> 8) % 20;
        $high = 80 + 2 * (fpRandom($seed) >> 8) % 24;
        for ($i = 0; $i < 480; ++$i) {
            $phase = 2 * M_PI * $i / 256;
            $envelope = min(1.0, $i / 36, (479 - $i) / 36);
            $sample = $envelope * (4800 * sin($low * $phase)
                + 4200 * cos($middle * $phase) + 3800 * sin($high * $phase));
            $pcm .= pack('v', (int) $sample);
        }
    }
    return $pcm;
}

function fpSilence(int $ms): string
{
    return str_repeat("\0", $ms * 16);
}

function fpTone(int $ms, bool $ringback = false): string
{
    $pcm = '';
    for ($i = 0; $i < $ms * 8; ++$i) {
        $value = 7000 * sin(2 * M_PI * 425 * $i / 8000);
        if ($ringback) {
            $value = ($i % 6400 < 3200)
                ? $value + 6000 * sin(2 * M_PI * 475 * $i / 8000) : 0;
        }
        $pcm .= pack('v', (int) $value);
    }
    return $pcm;
}

function fpNoise(int $ms, int $seed = 132): string
{
    $pcm = '';
    for ($i = 0; $i < $ms * 8; ++$i) {
        $pcm .= pack('v', (fpRandom($seed) >> 2) - 8192);
    }
    return $pcm;
}

function fpScale(string $pcm, float $factor, int $noise = 0): string
{
    $result = '';
    $seed = 173;
    for ($i = 0; $i < strlen($pcm); $i += 2) {
        $sample = ord($pcm[$i]) | (ord($pcm[$i + 1]) << 8);
        $signed = $sample >= 32768 ? $sample - 65536 : $sample;
        $perturbation = $noise ? fpRandom($seed) % (2 * $noise + 1) - $noise : 0;
        $result .= pack('v', (int) ($signed * $factor) + $perturbation);
    }
    return $result;
}

function fpBank(string $pcm): AcousticFingerprintDatabase
{
    $bank = new AcousticFingerprintDatabase();
    $bank->add(id: 'known', pcm: $pcm, metadata: ['classification' => 'voicemail', 'group' => 'synthetic']);
    $bank->seal();
    return $bank;
}

function fpFeed(AcousticFingerprintDetector $detector, string $pcm, array $chunks, bool $buffer = false): ?array
{
    $event = null;
    $source = $buffer ? new PcmBuffer(8000, 1) : null;
    for ($offset = $i = 0; $offset < strlen($pcm); $offset += $size, ++$i) {
        $size = $chunks[$i % count($chunks)];
        $chunk = substr($pcm, $offset, $size);
        if ($source) {
            $source->clear();
            $source->append($chunk);
            $result = $detector->pushBuffer($source);
            fpCheck($source->toString() === $chunk, 'borrowed buffer changed');
        } else {
            $result = $detector->push($chunk);
        }
        if ($result !== null) {
            fpCheck($event === null, 'duplicate event');
            $event = $result;
        }
    }
    return $event;
}

function fpCrc(string $payload): string
{
    return $payload . pack('V', crc32($payload));
}

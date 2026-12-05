<?php

declare(strict_types=1);

const BYTES_PER_MS = 16;
const REFERENCE_MIN_MS = 1000;
const REFERENCE_MAX_MS = 30000;
const QUERY_MAX_MS = 120000;
const FRAME_MS = 20;

function readBytes($stream, int $size): string
{
    $bytes = stream_get_contents($stream, $size);
    if ($bytes === false || strlen($bytes) !== $size) {
        throw new RuntimeException('WAV truncado ou ilegível.');
    }
    return $bytes;
}

function seekTo($stream, int $offset): void
{
    if (fseek($stream, $offset) !== 0) {
        throw new RuntimeException('Posição inválida no WAV.');
    }
}

/** @return array{resource, int, int} Stream aberto, posição e tamanho do PCM. */
function openWave(string $path): array
{
    $stream = @fopen($path, 'rb');
    if ($stream === false) {
        throw new RuntimeException('Não foi possível abrir o WAV local.');
    }

    try {
        $header = unpack('a4riff/Vsize/a4wave', readBytes($stream, 12));
        $end = 8 + $header['size'];
        $stat = fstat($stream);
        if ($header['riff'] !== 'RIFF' || $header['wave'] !== 'WAVE'
            || $stat === false || $end < 12 || $end > $stat['size']) {
            throw new RuntimeException('Cabeçalho RIFF/WAVE inválido.');
        }

        $format = $dataOffset = $dataSize = null;
        for ($offset = 12; $end - $offset >= 8; $offset = $next) {
            seekTo($stream, $offset);
            $chunk = unpack('a4id/Vsize', readBytes($stream, 8));
            $start = $offset + 8;
            $size = $chunk['size'];
            $next = $start + $size + ($size % 2);
            if ($next > $end) {
                throw new RuntimeException('Bloco RIFF truncado.');
            }
            if ($chunk['id'] === 'fmt ' && $size >= 16) {
                $format = unpack('vencoding/vchannels/Vrate/VbyteRate/vstride/vbits', readBytes($stream, 16));
            } elseif ($chunk['id'] === 'data') {
                $dataOffset = $start;
                $dataSize = $size;
            }
            if ($format !== null && $dataOffset !== null) {
                break;
            }
        }

        if ($format !== ['encoding' => 1, 'channels' => 1, 'rate' => 8000,
            'byteRate' => 16000, 'stride' => 2, 'bits' => 16]
            || $dataOffset === null || $dataSize % 2 !== 0) {
            throw new RuntimeException('O exemplo aceita WAV PCM16LE mono a 8000 Hz com amostras completas.');
        }
        return [$stream, $dataOffset, $dataSize];
    } catch (Throwable $error) {
        fclose($stream);
        throw $error;
    }
}

function recordingPath(string $root, string $relative): string
{
    $path = realpath($root . $relative);
    if ($path === false || !str_starts_with($path, $root) || !is_file($path)
        || strcasecmp(pathinfo($path, PATHINFO_EXTENSION), 'wav') !== 0) {
        throw new InvalidArgumentException('Informe o caminho relativo de um WAV dentro da pasta de gravações.');
    }
    return $path;
}

function milliseconds(string $value): int
{
    if (!preg_match('/\A[0-9]{1,9}\z/', $value)) {
        throw new InvalidArgumentException('Os tempos do recorte devem ser inteiros em milissegundos.');
    }
    return (int) $value;
}

function usage(): string
{
    return <<<'USAGE'
Uso
  ./php examples/acoustic-fingerprint.php PASTA --list
  ./php examples/acoustic-fingerprint.php PASTA REFERENCIA.wav CONSULTA.wav [INICIO_MS [DURACAO_MS [CLASSE]]]

Use os caminhos relativos exibidos por --list. A referência aceita de 1 a 30 s.
Os valores padrão são início 0, até 30 s de referência e classe unknown.

USAGE;
}

try {
    if ($argc === 2 && $argv[1] === '--help') {
        echo usage();
        exit(0);
    }
    $list = $argc === 3 && $argv[2] === '--list';
    if (!$list && ($argc < 4 || $argc > 7)) {
        fwrite(STDERR, usage());
        exit(1);
    }
    $directory = realpath($argv[1]);
    if ($directory === false || !is_dir($directory)) {
        throw new InvalidArgumentException('Pasta local de gravações indisponível.');
    }
    $root = rtrim($directory, DIRECTORY_SEPARATOR) . DIRECTORY_SEPARATOR;

    if ($list) {
        $files = new RecursiveIteratorIterator(new RecursiveDirectoryIterator($root, FilesystemIterator::SKIP_DOTS));
        $paths = [];
        foreach ($files as $file) {
            if ($file->isFile() && !$file->isLink() && strcasecmp($file->getExtension(), 'wav') === 0) {
                $paths[] = substr($file->getPathname(), strlen($root));
            }
        }
        sort($paths, SORT_STRING);
        foreach ($paths as $path) {
            echo $path, PHP_EOL;
        }
        exit(0);
    }
    if (!class_exists(AcousticFingerprintDetector::class, false)) {
        throw new RuntimeException('Use um binário PHP com a engine de fingerprint do psampler.');
    }

    $referencePath = recordingPath($root, $argv[2]);
    $queryPath = recordingPath($root, $argv[3]);
    $startMs = milliseconds($argv[4] ?? '0');
    $durationMs = isset($argv[5]) ? milliseconds($argv[5]) : null;
    $classification = $argv[6] ?? 'unknown';

    [$reference, $dataOffset, $size] = openWave($referencePath);
    try {
        if ($startMs > intdiv($size, BYTES_PER_MS)
            || ($durationMs !== null && ($durationMs < REFERENCE_MIN_MS || $durationMs > REFERENCE_MAX_MS))) {
            throw new InvalidArgumentException('Recorte fora do WAV ou dos limites de 1 a 30 s.');
        }
        $start = $startMs * BYTES_PER_MS;
        $available = $size - $start;
        $length = $durationMs === null ? min($available, REFERENCE_MAX_MS * BYTES_PER_MS) : $durationMs * BYTES_PER_MS;
        if ($length > $available || $length < REFERENCE_MIN_MS * BYTES_PER_MS) {
            throw new InvalidArgumentException('O recorte precisa conter pelo menos 1 s e caber no WAV.');
        }
        seekTo($reference, $dataOffset + $start);
        $database = new AcousticFingerprintDatabase();
        $database->add('referencia', readBytes($reference, $length), ['classification' => $classification]);
        $database->seal();
    } finally {
        fclose($reference);
    }

    $detector = new AcousticFingerprintDetector($database, options: ['max_pre_answer_ms' => QUERY_MAX_MS]);
    $block = new PcmBuffer(8000, 1);
    $event = null;
    [$query, $dataOffset, $remaining] = openWave($queryPath);
    try {
        seekTo($query, $dataOffset);
        $remaining = min($remaining, QUERY_MAX_MS * BYTES_PER_MS);
        while ($remaining > 0 && $event === null) {
            $size = min($remaining, FRAME_MS * BYTES_PER_MS);
            $block->clear();
            $block->append(readBytes($query, $size));
            $event = $detector->pushBuffer($block);
            $remaining -= $size;
        }
    } finally {
        fclose($query);
    }

    echo json_encode([
        'mode' => $referencePath === $queryPath ? 'self_check' : 'comparison',
        'reference_start_ms' => $startMs,
        'reference_duration_ms' => intdiv($length, BYTES_PER_MS),
        'event' => $event,
        'state' => $detector->state(),
        'metrics' => $detector->metrics(),
    ], JSON_THROW_ON_ERROR | JSON_PRETTY_PRINT), PHP_EOL;
} catch (Throwable $error) {
    fwrite(STDERR, $error->getMessage() . PHP_EOL);
    exit(1);
}

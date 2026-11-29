<?php

/**
 * Script de Simulação de Streaming VoIP Real
 * 
 * Este script simula a transmissão de áudio em um cenário VoIP:
 * 1. Lê áudio de alta qualidade (audio.wav)
 * 2. Faz o resampling para uma taxa comum de VoIP (ex: 8kHz ou 16kHz)
 * 3. Envia os chunks em tempo real para o ffplay via pipe
 */

if (!extension_loaded('psampler')) {
    fwrite(STDERR, "Carregue a extensão com php -d extension=./modules/psampler.so test_voip_stream.php\n");
    exit(1);
}

// Configurações
$INPUT_FILE = 'audio.wav';
$TARGET_SAMPLE_RATE = 8000; // Taxa de telefonia narrowband
$CHANNELS = 1;               // VoIP é geralmente mono
$CHUNK_SAMPLES = 320;        // 40 ms de áudio na saída a 8 kHz

if (!file_exists($INPUT_FILE)) {
    die("Erro: Arquivo de entrada $INPUT_FILE não encontrado.\n");
}

echo "=== Simulação de Streaming VoIP Real ===\n";
echo "Entrada: $INPUT_FILE\n";
echo "Saída Simulada: $TARGET_SAMPLE_RATE Hz, Mono, PCM 16-bit\n";
echo "Pressione Ctrl+C para parar.\n\n";

// Abre o ffplay para reprodução em tempo real
// Parâmetros:
// -f s16le: Formato PCM 16-bit Little Endian
// -ar: Sample rate
// -ac: Canais
// -nodisp: Não abre janela de vídeo/ondas (opcional)
// -autoexit: Sai quando o pipe fecha
$ffplayCmd = sprintf(
    "ffplay -f s16le -ar %d -ac %d -nodisp -autoexit -i pipe:0 2>/dev/null",
    $TARGET_SAMPLE_RATE,
    $CHANNELS
);

$descriptorspec = [
    0 => ["pipe", "r"], // stdin
];

$process = proc_open($ffplayCmd, $descriptorspec, $pipes);

if (!is_resource($process)) {
    die("Erro: Não foi possível iniciar o ffplay.\n");
}

// Inicializa Resampler
// O arquivo original audio.wav é 44100Hz Stereo
$resampler = new Resampler(44100, $TARGET_SAMPLE_RATE);

// Abre o arquivo de entrada
$fp = fopen($INPUT_FILE, 'rb');

// Pula o cabeçalho WAV (44 bytes simplificado)
fseek($fp, 44);

$bytesPerSampleInput = 2 * 2; // 16-bit stereo
$readSize = (int)($CHUNK_SAMPLES * (44100 / $TARGET_SAMPLE_RATE) * $bytesPerSampleInput);

$startTime = microtime(true);
$samplesSent = 0;

while (!feof($fp) && is_resource($process)) {
    $data = fread($fp, $readSize);
    if (empty($data)) break;

    $monoData = stereoToMono($data);

    // Resampling
    $resampled = $resampler->process($monoData);

    if (strlen($resampled) > 0) {
        // Envia para o ffplay
        fwrite($pipes[0], $resampled);
        
        $outputSamplesCount = strlen($resampled) / 2;
        $samplesSent += $outputSamplesCount;

        // Simulação de tempo real (VoIP)
        // Calcula quanto tempo de áudio já foi enviado e espera se estiver adiantado
        $elapsedAudioTime = $samplesSent / $TARGET_SAMPLE_RATE;
        $actualElapsedTime = microtime(true) - $startTime;

        if ($elapsedAudioTime > $actualElapsedTime) {
            $sleepUs = (int)(($elapsedAudioTime - $actualElapsedTime) * 1000000);
            if ($sleepUs > 0) {
                usleep($sleepUs);
            }
        }
    }
}

fclose($fp);
fclose($pipes[0]);
proc_close($process);

echo "\nStreaming concluído.\n";

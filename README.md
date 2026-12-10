# psampler — processamento de áudio PCM para PHP

Extensão PHP para reamostragem, conversão e análise de áudio PCM, com buffers
binários nativos e utilitários para fluxos de áudio em tempo real.

A versão atual é **0.8.0**. Esta versão adiciona [`MonotonicTimerFd`](#monotonictimerfd)
e a função experimental [`psampler_rtp_parse()`](#leitura-binária-e-rtp).
O build estático do PCG729 também oferece [AMD nativo](#amd-nativo-experimental)
para detectar atendimento automatizado em telefonia.

## API pública

A extensão registra `Resampler`, `LPCM`, `ByteBuffer`, `PcmBuffer`,
`PCMAnalyzer` e `AcousticStreamAnalyzer`. Em builds Linux com suporte a timerfd
e inteiros PHP de 64 bits, também registra `MonotonicTimerFd`. A engine
experimental desta árvore registra `AcousticFingerprintDatabase` e
`AcousticFingerprintDetector`. Quando compilada com AMD nativo, a extensão
também registra `NativeAmdModel`, `NativeAmdSession` e `NativeAmdBatch`.

As funções globais são `interleavePcmStereo()`, `monoToStereo()`,
`stereoToMono()`, `psampler_binary_slice()` e `psampler_rtp_parse()`.
Consulte `php --ri psampler` para ver as assinaturas e os recursos disponíveis
no binário carregado.

### PcmBuffer

```php
final class PcmBuffer {
    public function __construct(int $sampleRate, int $channels);
    public function append(string $pcm): void;
    public function size(): int;
    public function capacity(): int;
    public function sampleRate(): int;
    public function channels(): int;
    public function clear(): void;
    public function flush(): PcmBuffer;
    public function reset(int $sampleRate, int $channels): void;
    public function toString(): string;
    public function toMono(): PcmBuffer;
    public function toStereo(): PcmBuffer;
    public function resample(int $sampleRate): PcmBuffer;
    public function canInvoke(string $operation): bool;
    public function invoke(string $operation, mixed ...$args): mixed;
}
```

## PCM nativo: PcmBuffer e stereoToMono

`stereoToMono(string $pcmData): string` converte PCM16LE stereo intercalado
para mono com `(int32_t(left) + int32_t(right)) / 2`, truncando em direção a
zero. Aceita vazio; frames incompletos (comprimento não múltiplo de 4) geram
`ValueError`.

```php
$pcm = new PcmBuffer(sampleRate: 44100, channels: 2);
$pcm->append($pcm16leStereo);
$pcm->toMono()->resample(8000);
$output = $pcm->toString();
```

`PcmBuffer` guarda PCM16LE contíguo e metadados nativos. Oferece `append()`,
`size()`, `capacity()`, `sampleRate()`, `channels()`, `clear()`, `flush()`,
`reset()`, `toString()`, `toMono()`, `toStereo()`, `resample()`, `canInvoke()`
e `invoke()`.
Transformações mutam e retornam o mesmo objeto, sem strings PHP intermediárias.
Aceita taxas positivas que caibam em `uint32_t`/inteiro PHP e canais 1 ou 2;
append exige frames completos. É final, não clonável e não serializável.
`ByteBuffer` mantém sua API e semântica de fila genérica de bytes.

Resampling usa o DSP existente com estado contínuo por stream e canal; blocos
curtos podem produzir vazio. `flush()` emite uma vez a cauda final do filtro,
e `reset()` inicia uma nova stream com taxa e número de canais informados.
`invoke()` despacha handlers C registrados por extensões no startup. Operações
ausentes geram `ValueError`.

O contrato de ownership, lifecycle/ZTS e API PHP/C está em
[docs/pcm-buffer.md](docs/pcm-buffer.md).

## PCMAnalyzer

```php
$analyzer = new PCMAnalyzer(sampleRate: 8000, frameDurationMs: 20);
$features = $analyzer->analyze($pcm16leMono);
```

`analyze()` aceita uma string binária PCM signed 16-bit, mono, little-endian,
8 kHz. O construtor aceita somente 8 kHz e quadros de 20 ms nesta versão.
O limite é 15 segundos (240.000 bytes) e 64 regiões ativas. Tamanho ímpar,
áudio acima do limite, configuração não suportada e excesso de regiões lançam
`ValueError`. Um quadro final incompleto é ignorado sem ler além da string;
`duration_ms` ainda reflete a duração total recebida em amostras completas.

O resultado contém `duration_ms`, `active_audio_ms`, `silence_ms`, `voice_ms`,
`longest_segment_ms`, `segment_count`, `first_voice_segment_ms`, `pause_count`,
`mean_pause_ms`, `started_at_ms`, `last_voice_ms`,
`tone_ms`, `noise_ms`, `music_ms`, `voice_ratio`, `silence_ratio`, `signal`,
`signal_features`, `segments` e `ring`. Cada segmento tem início, fim, duração,
`signal`, métricas acústicas e, quando é `voice_like`, duração de quadros
ativos e maior trecho contínuo. `signal_features` inclui RMS, cruzamentos,
diferença normalizada e estatísticas espectrais. O módulo descreve áudio;
qualquer limiar operacional ou decisão de telefonia pertence à aplicação.

`ring` contém `duration_ms` da análise em janelas completas de 500 ms,
`pulse_count`, `matched_pulse_count`, `has_ring_pattern`, `has_valid_cadence`,
`ring_from_start_to_end`, `disturbance_at_ms` (`null` quando ausente),
`disturbance_duration_ms`, `confidence`, `reason`, `pulses`, `matched_pulses`,
`periods_ms` e `frames`. Um pulso exige dois quadros tonais de 500 ms; a
cadência usa inícios separados por 5000 ± 600 ms. Cada quadro usa Hann,
compara candidatos de 395 a 460 Hz a dez frequências de fundo e refina
a frequência do pico entre os bins.
As janelas também exigem pelo menos 1,5 dB de pureza tonal em relação ao RMS
AC, para rejeitar voz, música de dois tons e picos aleatórios de ruído que a
implementação anterior confundia com ring. A classificação de silêncio usa
RMS AC para não confundir deslocamento DC com perturbação.
`ring_from_start_to_end` indica pelo menos um pulso e ausência de perturbação
sustentada fora das bordas protegidas dos pulsos.

O processamento lê diretamente os bytes da `zend_string`. O scan de quadros
de 20 ms alimenta RMS, cruzamentos, diferença e os acumuladores de ring na
mesma decodificação PCM. A janela de ring é de 500 ms porque a análise de
20 ms sem Hann não produz a mesma evidência de frequência. A análise acústica
mantém sondas espectrais Goertzel nas regiões selecionadas, com nova leitura
dessas amostras para preservar seus resultados anteriores. O algoritmo usa
memória limitada por 750 quadros e 64 segmentos; tempo O(n), memória O(1)
para a janela máxima fixa. Cada objeto guarda seus próprios coeficientes e
scratch buffers. `analyze()` reinicia o estado por chamada e não usa globals
mutáveis, inclusive em builds ZTS. O mesmo objeto pode ser reutilizado entre
jobs; chamadas simultâneas ao **mesmo** objeto exigem sincronização pelo
chamador.

Teste de carga do analisador com a extensão recém-compilada.

```sh
php -d extension="$PWD/modules/psampler.so" tests/pcm_analyzer_stress.php
```

As comparações C/Go e as medições do núcleo unificado estão no
[relatório da versão 0.6.0](docs/pcm-ring-unified-report.md).

## AcousticStreamAnalyzer

`AcousticStreamAnalyzer` recebe PCM16LE mono a 8 kHz em blocos variáveis e mantém
estado entre chamadas a `push()`. Emite eventos de ring, cadência, perturbação,
fala provável e mudança de sinal. `state()` expõe `frame_signal`, a classificação
candidata do último quadro, e `signal`, a classificação estável.

```php
$analyzer = new AcousticStreamAnalyzer(sampleRate: 8000, frameDurationMs: 20);
$analyzer->on('ring.started', function (array $event): void { var_dump($event); });
$analyzer->on('speech.started', function (array $event): void { var_dump($event); });
$analyzer->push($pcm);
$state = $analyzer->state();
$analyzer->reset(); // preserva callbacks
```

Veja [a API e os testes](docs/acoustic-stream-analyzer.md) e
[a validação acústica com gravações](docs/acoustic-rec2.md).

## Acoustic Fingerprint Engine V2

Reconhecimento incremental de assinaturas cadastradas em PCM16LE mono a 8 kHz.
O banco selado pode ser carregado uma vez por worker e compartilhado entre
detectores independentes. A aplicação recebe evidência de correspondência e
decide como utilizá-la.

```php
$database = AcousticFingerprintDatabase::load(__DIR__ . '/acoustic.psdb');
$detector = new AcousticFingerprintDetector($database);
$event = $detector->push($earlyMediaPcm);
$detector->markAnswered();
$event ??= $detector->pushBuffer($postAnswerPcmBuffer);
```

Use o [exemplo CLI](examples/acoustic-fingerprint.php) para cadastrar um
recorte de um WAV e consultar outro WAV da mesma pasta. Passe `--help` para
ver os argumentos. O banco é criado em memória e o resultado sai em JSON.
Veja [cadastro, algoritmo, streaming, persistência e limites](docs/acoustic-fingerprint.md).

## ByteBuffer

`ByteBuffer` é uma fila circular mutável. Ao consumir bytes, o buffer avança
a posição de leitura sem deslocar os dados restantes.

```php
$buffer = new ByteBuffer(4096);
$buffer->append($pcm);

while ($buffer->has($frameBytes)) {
    $frame = $buffer->pop($frameBytes);
    // codifica e envia $frame
}
```

A classe oferece:

- `append(string $data): void`: acrescenta bytes ao final;
- `appendBuffer(object $source, int $offset = 0, ?int $length = null): void`:
  copia de um produtor nativo diretamente para a fila;
- `static supportsNativeBuffer(object $source): bool`: consulta se a classe da
  origem está registrada como produtora nativa;
- `length(): int`: informa quantos bytes podem ser lidos;
- `has(int $bytes): bool`: verifica se uma quantidade está disponível;
- `pop(int $bytes): string`: copia e remove os primeiros bytes;
- `peek(int $bytes): string`: copia sem remover;
- `discard(int $bytes): void`: remove sem criar uma string de retorno;
- `clear(): void`: esvazia preservando a alocação para reutilização;
- `capacity(): int`: informa a capacidade atualmente alocada.

Quantidades negativas e leituras maiores que `length()` lançam `ValueError`.
A capacidade cresce geometricamente quando necessário. A classe é final e
não permite clone ou serialização, porque seu estado reside em memória nativa.

### Leitura binária e RTP

`psampler_binary_slice(object $source, int $offset = 0, ?int $length = null): string`
copia a faixa solicitada em uma string independente. `null` copia os bytes
restantes, e a origem continua disponível para novas leituras.

`psampler_rtp_parse(object $source, int $packetLength, object $target, bool $strict = true): ?string`
lê um pacote a partir do início do buffer, preenche os campos RTP em `$target`
e retorna o cabeçalho. No modo padrão, um pacote RTP malformado lança
`ValueError`. O cabeçalho e o payload permanecem válidos após a reutilização
do buffer. Veja [campos, exemplos e modo de compatibilidade](docs/native-buffers.md#parser-rtp-experimental).

As duas funções aceitam `ByteBuffer` e outros produtores registrados.
`Swoole\Buffer` é aceito quando a ponte opcional encontra a ABI de leitura
Swoole v1 no startup. Veja [o contrato binário](docs/native-buffers.md) e
[os testes da ponte Swoole](docs/swoole-bridge-validation.md).

## API do Resampler

### `__construct()` e `sample()`

```php
$resampler = new Resampler(48000, 44100);
$output = $resampler->process($pcm16leMono);
```

As taxas de entrada e saída são informadas em Hz. É possível instanciar sem
taxas e fornecê-las juntas em `sample()`. Cada par corresponde a um contexto
com seu próprio estado de reamostragem. Ao voltar a um par, o processamento
retoma o contexto correspondente.

```php
$resampler = new Resampler();
$part1 = $resampler->sample($pcm16leMono, 48000, 16000);
$part2 = $resampler->process($nextPcm16leMono);
```

### process(string $pcm): string

Processa PCM16LE mono no contexto atual. O retorno contém as amostras prontas
e pode ser vazio em blocos curtos. Uma entrada de tamanho ímpar lança
`ValueError`.

### returnEmpty(): string|false

Método legado que consulta o contador de amostras de saída. Com pelo menos
512 amostras no contador, retorna `false` e zera a contagem. Abaixo do limiar,
retorna `''`. Leia o áudio no retorno de `process()` ou `sample()`. Para montar
pacotes de tamanho fixo, acumule essa saída em um `ByteBuffer`.

### reset(): bool

Descarta todos os contextos e retorna `true`. Forneça um novo par de taxas
em `sample()` antes de voltar a usar `process()`.

```php
$resampler->reset();
$output = $resampler->sample($pcm16leMono, 48000, 44100);
```

## Exemplo Completo

```php
<?php

// Cria resampler de 48kHz para 44.1kHz
$resampler = new Resampler(48000, 44100);

// Lê arquivo de áudio PCM 16-bit
$inputFile = fopen('input_48k.pcm', 'rb');
$outputFile = fopen('output_44.1k.pcm', 'wb');

while (($chunk = fread($inputFile, 8192)) !== false && $chunk !== '') {
    fwrite($outputFile, $resampler->process($chunk));
}

fclose($inputFile);
fclose($outputFile);

echo "Resampling concluído!\n";
```

Para obter também a cauda final do filtro, use `PcmBuffer::flush()` depois
de processar o último bloco com `PcmBuffer::resample()`.

## Características técnicas

O DSP usa filtro sinc polifásico com janela Kaiser, 64 taps e 256 fases.
O cache FIR guarda bancos de coeficientes para até 16 pares de taxas.
O buffer interno de 8192 amostras é processado em blocos e aceita entradas
maiores. As taxas suportadas vão de 1.000 a 768.000 Hz, com limite de saída
estimada de 64 MiB por chamada.

Veja os cenários, comandos e medições nos guias de [benchmark de PCM](README-pcm-benchmark.md)
e [benchmark de voz e ByteBuffer](README-benchmark.md).

---

### Análise de Qualidade em Tempo Real

O script `test_audio_analysis.php` permite visualizar as ondas do áudio processado e detectar chiados em tempo real no terminal.

**Características:**
- Visualização gráfica em tempo real no terminal
- Detecção automática de clipping e artefatos de alta frequência
- Cores: **Verde** (Normal), **Vermelho** (Possível Chiado/Artefato)
- Estatísticas detalhadas de SNR, RMS e detecção de problemas

**Como usar:**
```bash
php -d extension="$PWD/modules/psampler.so" test_audio_analysis.php
```

O script espera `music_mono_8000.wav` no diretório atual. Forneça um WAV
PCM16LE mono para usar a configuração padrão.

---

## Simulação de VoIP em Tempo Real

O script `test_voip_stream.php` simula um cenário real de transmissão de áudio VoIP:

1. **Processamento em blocos**: Processa cerca de 40 ms por bloco nas configurações padrão.
2. **Resampling e mixagem**: Converte áudio estéreo de 44,1 kHz para mono de 8 kHz.
3. **Reprodução com ffplay**: Envia o áudio processado via pipe para o `ffplay` para ouvir o resultado em tempo real.
4. **Sincronização**: Controla o fluxo para garantir que a reprodução ocorra na velocidade real.

**Como usar:**
```bash
php -d extension="$PWD/modules/psampler.so" test_voip_stream.php
```

Requer `ffplay` e um `audio.wav` PCM16LE estéreo de 44,1 kHz com cabeçalho
WAV simples de 44 bytes no diretório atual.

---

## Classe LPCM - Encoder/Decoder

A classe LPCM fornece funcionalidades completas de codificação e decodificação de áudio LPCM (Linear Pulse Code Modulation) para mono e stereo.

### 🎯 Características

- **Suporte a Mono e Stereo**: Encode/decode para 1 ou 2 canais
- **Múltiplos Bit Depths**: 8, 16, 24 e 32 bits
- **Endianness Configurável**: Little-endian ou big-endian
- **Validação Automática**: Clipping e validação de parâmetros
- **Interleaving Stereo**: Formato padrão L/R interleaved

### API da Classe LPCM

#### Construtor

```php
$lpcm = new LPCM(int $channels, int $bitDepth, bool $isBigEndian = false);
```

**Parâmetros:**
- `$channels`: Número de canais (1 = mono, 2 = stereo)
- `$bitDepth`: Profundidade de bits (8, 16, 24 ou 32)
- `$isBigEndian`: Endianness (false = little-endian, true = big-endian)

**Exemplo:**
```php
// LPCM mono 16-bit little-endian (padrão WAV)
$lpcm = new LPCM(1, 16, false);

// LPCM stereo 24-bit big-endian
$lpcm = new LPCM(2, 24, true);
```

#### encodeMono(array $samples): string

Codifica um array de samples para bytes LPCM mono.

**Parâmetros:**
- `$samples`: Array de inteiros representando as amostras

**Retorno:**
- String binária contendo os dados LPCM codificados

**Exemplo:**
```php
$lpcm = new LPCM(1, 16, false);
$samples = [0, 1000, -1000, 32767, -32768];
$pcmData = $lpcm->encodeMono($samples);

// Salvar em arquivo
file_put_contents('audio_mono.pcm', $pcmData);
```

#### decodeMono(string $pcmData): array

Decodifica bytes LPCM mono para um array de samples.

**Parâmetros:**
- `$pcmData`: String binária contendo dados LPCM

**Retorno:**
- Array de inteiros representando as amostras

**Exemplo:**
```php
$lpcm = new LPCM(1, 16, false);
$pcmData = file_get_contents('audio_mono.pcm');
$samples = $lpcm->decodeMono($pcmData);

echo "Total de amostras: " . count($samples) . "\n";
```

#### encodeStereo(array $leftSamples, array $rightSamples): string

Codifica dois arrays (L/R) para bytes LPCM stereo interleaved.

**Parâmetros:**
- `$leftSamples`: Array de inteiros do canal esquerdo
- `$rightSamples`: Array de inteiros do canal direito (mesmo tamanho)

**Retorno:**
- String binária contendo os dados LPCM stereo interleaved

**Exemplo:**
```php
$lpcm = new LPCM(2, 16, false);
$left = [100, 200, 300, 400];
$right = [-100, -200, -300, -400];
$pcmData = $lpcm->encodeStereo($left, $right);

// Salvar em arquivo
file_put_contents('audio_stereo.pcm', $pcmData);
```

#### decodeStereo(string $pcmData): array

Decodifica bytes LPCM stereo interleaved para dois arrays (L/R).

**Parâmetros:**
- `$pcmData`: String binária contendo dados LPCM stereo

**Retorno:**
- Array com dois elementos: [0] = canal esquerdo, [1] = canal direito

**Exemplo:**
```php
$lpcm = new LPCM(2, 16, false);
$pcmData = file_get_contents('audio_stereo.pcm');
list($left, $right) = $lpcm->decodeStereo($pcmData);

echo "Amostras L: " . count($left) . "\n";
echo "Amostras R: " . count($right) . "\n";
```

### Exemplos Completos

#### Exemplo 1: Conversão Mono 8-bit para 16-bit

```php
<?php
// Lê arquivo 8-bit
$lpcm8 = new LPCM(1, 8, false);
$data8 = file_get_contents('audio_8bit.pcm');
$samples = $lpcm8->decodeMono($data8);

// Converte para 16-bit (escala os valores)
$samples16 = array_map(function($s) {
    return $s * 256; // Escala de 8-bit para 16-bit
}, $samples);

// Salva como 16-bit
$lpcm16 = new LPCM(1, 16, false);
$data16 = $lpcm16->encodeMono($samples16);
file_put_contents('audio_16bit.pcm', $data16);
```

#### Exemplo 2: Separação de Canais Stereo

```php
<?php
// Lê arquivo stereo
$lpcm = new LPCM(2, 16, false);
$stereoData = file_get_contents('audio_stereo.pcm');
list($left, $right) = $lpcm->decodeStereo($stereoData);

// Salva canais separados como mono
$lpcmMono = new LPCM(1, 16, false);
file_put_contents('left_channel.pcm', $lpcmMono->encodeMono($left));
file_put_contents('right_channel.pcm', $lpcmMono->encodeMono($right));
```

#### Exemplo 3: Mixagem de Canais Mono para Stereo

```php
<?php
// Lê dois arquivos mono
$lpcmMono = new LPCM(1, 16, false);
$leftData = file_get_contents('vocal.pcm');
$rightData = file_get_contents('instrumental.pcm');

$left = $lpcmMono->decodeMono($leftData);
$right = $lpcmMono->decodeMono($rightData);

// Ajusta tamanhos se necessário
$minLen = min(count($left), count($right));
$left = array_slice($left, 0, $minLen);
$right = array_slice($right, 0, $minLen);

// Cria arquivo stereo
$lpcmStereo = new LPCM(2, 16, false);
$stereoData = $lpcmStereo->encodeStereo($left, $right);
file_put_contents('mixed_stereo.pcm', $stereoData);
```

#### Exemplo 4: Conversão de Endianness

```php
<?php
// Lê arquivo little-endian
$lpcmLE = new LPCM(1, 16, false);
$dataLE = file_get_contents('audio_le.pcm');
$samples = $lpcmLE->decodeMono($dataLE);

// Salva como big-endian
$lpcmBE = new LPCM(1, 16, true);
$dataBE = $lpcmBE->encodeMono($samples);
file_put_contents('audio_be.pcm', $dataBE);
```

### Tabela de Formatos Suportados

| Bit Depth | Range de Valores | Bytes por Sample | Uso Comum |
|-----------|------------------|------------------|-----------|
| 8-bit | -128 a 127 | 1 | Áudio de baixa qualidade, telefonia |
| 16-bit | -32768 a 32767 | 2 | CD Audio, streaming padrão |
| 24-bit | -8388608 a 8388607 | 3 | Gravação profissional |
| 32-bit | -2147483648 a 2147483647 | 4 | Processamento de alta precisão |

### Validações e Comportamento

- **Clipping Automático**: Valores fora do range são automaticamente limitados
- **Validação de Canais**: Métodos mono/stereo validam a configuração
- **Validação de Tamanho**: encodeStereo requer arrays de mesmo tamanho
- **Extensão de Sinal**: Decodificação preserva valores negativos corretamente

## MonotonicTimerFd

Em builds Linux com timerfd e inteiros PHP de 64 bits, `MonotonicTimerFd`
oferece um temporizador não bloqueante com prazo absoluto na mesma escala de
`hrtime(true)`. O objeto é dono do descritor retornado por `fd()`. Ele pode ser
monitorado pelo loop de eventos e a expiração é drenada com `consume()`.
Veja [uso, ciclo de vida e tratamento de erros](docs/monotonic-timerfd.md).

## AMD nativo experimental

O AMD pós-atendimento usa as decisões e os recursos do perfil congelado
`53762aede5c8` (ABI C v1). Ele processa o áudio recebido após o SIP 200 OK
e classifica a sessão como `MACHINE` ou `HUMAN`. A aplicação decide como agir
ao receber `MACHINE`. Silêncio e ausência de evidência de automação preservam
a chamada.

### PHP estático com AMD

O PHP da pré-release foi compilado com musl para Linux x86-64 com AVX2 e
FMA. O executável contém os pesos e os bancos fonéticos e os carrega
diretamente da memória. A inferência funciona offline, sem arquivos de modelo
externos, Python ou ONNX Runtime.
[Pré-release do PCG729](https://github.com/spechshop/pcg729/releases/tag/amd-native-musl-test-20261210)

Baixe o executável e o `SHA256SUMS` para o mesmo diretório. Confira a
integridade antes de rodar o PHP.

```bash
sha256sum -c SHA256SUMS
PHP_BIN=./pcg729-linux-x86_64-zts-php8.5.12-amd-native-musl-test-20261210
chmod +x "$PHP_BIN"
"$PHP_BIN" -n --ri psampler
```

O build com AMD lista `Native AMD (experimental)` com o perfil aprovado,
`Native AMD assets` como `embedded (memory)` e as três classes da API.

Para recompilar, use o SPC do PCG729 com suporte a AMD. No perfil musl, o
SPC baixa `psampler` da branch `master` e `libamd` da branch `main` do
repositório independente. O nome da fonte para `download` é `libamd`. O
alvo de biblioteca `libamd-embedded` produz `libamd_embedded.a`, que entra
no link estático do PHP.
[Instruções de preparação do SPC](https://github.com/spechshop/pcg729/blob/40105bce50d30c61cb8ca584385251c6ca8dea4f/README.md#exemplo-de-compilação)

```bash
bin/spc download psampler
bin/spc download libamd
bin/spc build --build-cli 'bcg729,psampler,opus,swoole,sockets,filter,standard' --enable-zts --no-strip
buildroot/bin/php -n --ri psampler
```

### Uso em PHP

Crie um `NativeAmdModel` por worker e compartilhe-o entre as sessões do worker.
Crie um `NativeAmdSession` por chamada. Entregue o PCM já decodificado em
PCM16LE mono a 8 kHz, com 160 amostras (320 bytes) por bloco de 20 ms.

```php
$model = new NativeAmdModel();
$session = new NativeAmdSession($model);

// Execute a cada bloco PCM recebido do decodificador.
$status = $session->submit($pcm16le, substituted: $usedPlc);
if ($status === NativeAmdSession::OK || $status === NativeAmdSession::DONE) {
    $session->work();
}

$result = $session->snapshot();
if ($result['complete']) {
    $label = $result['label'] === NativeAmdSession::MACHINE ? 'MACHINE' : 'HUMAN';
    $decisionMs = $result['decision_samples'] * 1000 / NativeAmdSession::SAMPLE_RATE;
}
```

- Use PLC para pacotes perdidos e marque os blocos com amostras substituídas
  com `substituted: true`. Declare uma lacuna sem substituto com
  `discontinuity()`.
- Ao encerrar a entrada, use `finish()` com zero a 159 amostras originais
  restantes e prossiga com `work()` até `snapshot()['complete']`. O retorno
  `DONE` de `submit()` também pode indicar que a janela de entrada fechou e
  a decisão ainda precisa ser processada.
- Use `NativeAmdBatch::tick()` para processar em conjunto sessões distintas
  do mesmo modelo. A capacidade padrão é de 32 sessões por lote.

Consulte [o contrato da API e o build local alternativo](docs/native-amd.md).

## Compilação

Use `phpize`, `php-config` e o PHP CLI do mesmo build, com os headers de
desenvolvimento instalados. Na raiz do projeto, compile e confira a extensão.

```bash
phpize
./configure --enable-psampler --with-php-config="$(command -v php-config)"
make
PHP_BIN="$(php-config --php-binary)"
"$PHP_BIN" -n -d extension="$PWD/modules/psampler.so" --ri psampler
```

O teste acima carrega diretamente o módulo recém-compilado. Para instalar no
PHP configurado, execute `make install` com permissão para escrever no diretório
de extensões e adicione ao `php.ini`.

```ini
extension=psampler.so
```

Para usar um PHP com psampler já carregada, omita `-d extension=...` nos
exemplos. `buildspc.sh` é o fluxo local de build estático ZTS para pcg729.
Ele usa caminhos locais, recria as fontes de psampler e Swoole na árvore de
build do pcg729 e copia o binário resultante para `./php`.

## Testes da extensão

```bash
TEST_PHP_EXECUTABLE="$PHP_BIN" REPORT_EXIT_STATUS=1 \
  "$PHP_BIN" -n run-tests.php -n -d extension="$PWD/modules/psampler.so" tests/*.phpt
```

Alguns PHPTs exigem a [fixture nativa](tests/native_binary_provider/README.md),
[Swoole com a ABI de leitura](docs/swoole-bridge-validation.md), timerfd ou
[gravações externas](tests/acoustic-fixtures/recordings.md).

## Teste de Simulação de Stream

O script `test_stream_simulation.php` processa `audio.wav` em diferentes
frequências e configurações de canais. Forneça um WAV PCM16LE mono ou
estéreo no diretório atual.

### 🎯 Características do Teste

- **Simulação de Streaming Real**: Processa áudio em chunks de 4096 samples, simulando streaming ao vivo
- **Múltiplas Frequências**: Testa 7 sample rates diferentes (8kHz, 11.025kHz, 16kHz, 22.05kHz, 32kHz, 44.1kHz, 48kHz)
- **Conversões de Canais**: Testa conversões mono e stereo
- **Opção de Salvamento**: Permite salvar ou apenas processar os resultados
- **Estatísticas Detalhadas**: Mostra tempo de processamento, fator tempo real, bytes processados, etc.

### 📋 Configurações

Edite as variáveis no início do script:

```php
// Define se deve salvar os arquivos WAV ou apenas processar
$SAVE_OUTPUT = true; // false = apenas processa, true = salva arquivos

// Sample rates para testar
$TEST_SAMPLE_RATES = [
    8000,    // 8 kHz - Telefonia
    11025,   // 11.025 kHz - Baixa qualidade
    16000,   // 16 kHz - Wideband
    22050,   // 22.05 kHz - Média qualidade
    32000,   // 32 kHz - Broadcast
    44100,   // 44.1 kHz - CD Quality
    48000,   // 48 kHz - Professional
];

// Tamanho do chunk para simular streaming (em samples por canal)
$CHUNK_SIZE = 4096;
```

### 🚀 Como Executar

#### Modo 1: Apenas Processamento (sem salvar arquivos)

```bash
# Edite o script e defina: $SAVE_OUTPUT = false;
php -d extension="$PWD/modules/psampler.so" test_stream_simulation.php
```

Este modo é útil para:
- Testar a performance do resampler
- Validar que tudo funciona corretamente
- Medir velocidade de processamento
- Não ocupa espaço em disco

#### Modo 2: Com Salvamento de Arquivos WAV

```bash
# Edite o script e defina: $SAVE_OUTPUT = true;
php -d extension="$PWD/modules/psampler.so" test_stream_simulation.php
```

Este modo gera 14 arquivos WAV:
- `output_8000hz_mono.wav` e `output_8000hz_stereo.wav`
- `output_11025hz_mono.wav` e `output_11025hz_stereo.wav`
- `output_16000hz_mono.wav` e `output_16000hz_stereo.wav`
- `output_22050hz_mono.wav` e `output_22050hz_stereo.wav`
- `output_32000hz_mono.wav` e `output_32000hz_stereo.wav`
- `output_44100hz_mono.wav` e `output_44100hz_stereo.wav`
- `output_48000hz_mono.wav` e `output_48000hz_stereo.wav`

### 🎵 Conversões Realizadas

O script realiza automaticamente:

1. **Stereo → Mono**: Mix down (média dos dois canais)
2. **Mono → Stereo**: Duplicação do canal mono
3. **Resampling**: Conversão da taxa de entrada para a taxa de destino
4. **Processamento por Canal**: Cada canal é processado independentemente através do resampler

O script informa blocos processados, bytes lidos e escritos, duração de saída
e fator de tempo real. O fator é a duração do áudio dividida pelo tempo de
processamento e varia conforme a entrada, o build e a máquina.

### 🔧 Personalização

Você pode personalizar o script para:

- Adicionar ou remover sample rates da lista `$TEST_SAMPLE_RATES`
- Alterar o tamanho do chunk com `$CHUNK_SIZE`
- Modificar o arquivo de entrada alterando `$inputFile`
- Adicionar filtros ou processamentos adicionais no loop principal

### ✅ Validação dos Arquivos

Para verificar os arquivos gerados:

```bash
# Lista todos os arquivos gerados
ls -lh output_*.wav

# Verifica o header de um arquivo específico
file output_48000hz_stereo.wav

# Toca um arquivo (se tiver player instalado)
ffplay output_48000hz_stereo.wav
```

## Licença

Veja o arquivo [LICENSE](LICENSE).

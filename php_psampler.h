/*
 * ==========================================================================
 * psampler - Extensao PHP para reamostragem (resampling) e manipulacao de
 *            audio PCM linear (LPCM)
 * ==========================================================================
 *
 * VISAO GERAL
 * -----------
 * A extensao expoe oito classes PHP, mais MonotonicTimerFd quando disponivel.
 * Oferece tres funcoes PCM e duas funcoes de leitura binaria.
 * O DSP trabalha com PCM signed 16-bit little-endian.
 *
 *   1) class Resampler  -> reamostragem de alta qualidade (filtro polyphase
 *                          sinc + janela Kaiser, remocao de DC offset e soft
 *                          clipping), com suporte a streaming continuo via
 *                          buffer interno e multiplos contextos de taxa.
 *
 *   2) class LPCM       -> codificacao/decodificacao de PCM linear bruto
 *                          (mono e estereo) com largura de bits (8/16/24/32),
 *                          numero de canais e endianness configuraveis.
 *
 *   3) class ByteBuffer -> fila mutavel de bytes com armazenamento circular,
 *                          crescimento geometrico e remocao sem copiar o
 *                          restante dos dados.
 *
 *   4) class PCMAnalyzer -> extracao de features acusticas e ring sobre
 *                           PCM16LE mono 8 kHz em quadros de 20 ms.
 *
 *   5) class PcmBuffer -> PCM16LE contiguo nativo, metadados, DSP mutavel
 *                         e despacho de operacoes nativas via handle opaco.
 *
 *   6) class AcousticStreamAnalyzer -> analise incremental de PCM16LE mono
 *                                      8 kHz com eventos e estado por quadro.
 *
 *   7) class MonotonicTimerFd -> timer de prazo absoluto em Linux com timerfd
 *                                e inteiros PHP de 64 bits.
 *
 *   8) function interleavePcmStereo(string $leftPcm, string $rightPcm): string|false
 *                       -> intercala dois canais PCM 16-bit (L e R) em um
 *                          unico stream estereo intercalado.
 *
 *   9) function monoToStereo(string $pcmData): string
 *                       -> duplica cada amostra PCM 16-bit mono nos canais
 *                          esquerdo e direito de um stream estereo.
 *
 *   10) function stereoToMono(string $pcmData): string
 *                       -> media L/R com acumulador int32_t e divisao por 2
 *                          truncada em direcao a zero.
 *
 *   11) psampler_binary_slice() -> copia uma faixa de um produtor nativo.
 *   12) psampler_rtp_parse() -> le cabecalho e payload RTP (experimental).
 *
 *   AcousticFingerprintDatabase e AcousticFingerprintDetector reconhecem
 *   assinaturas cadastradas de PCM16LE mono 8 kHz em streaming.
 *
 *   Contratos: docs/acoustic-stream-analyzer.md, docs/native-buffers.md,
 *              docs/monotonic-timerfd.md e docs/acoustic-fingerprint.md.
 *
 * --------------------------------------------------------------------------
 * API: class Resampler
 * --------------------------------------------------------------------------
 *   __construct([int $srcRate, int $dstRate])
 *       Cria o resampler. As taxas podem ser informadas aqui ou depois em
 *       sample(). Internamente mantem uma lista encadeada de contextos, um
 *       por par (srcRate, dstRate), permitindo trocar de taxa sem perder o
 *       estado dos demais.
 *
 *   reset(): bool
 *       Descarta todos os contextos e retorna true. Informe um par de taxas
 *       em sample() para iniciar um novo contexto.
 *
 *   sample(string $pcm [, int $srcRate, int $dstRate]): string
 *       Reamostra o bloco PCM informado. Se as taxas forem passadas, troca/
 *       cria o contexto correspondente. Trabalha em streaming: acumula
 *       amostras em buffer interno, aplica o filtro polyphase e devolve
 *       somente as amostras prontas; o restante fica retido para a proxima
 *       chamada. Retorna string PCM 16-bit (pode ser vazia se ainda nao ha
 *       amostras suficientes).
 *
 *   process(string $pcm): string
 *       Alias de conveniencia que chama sample() usando as taxas do contexto
 *       atual (sem troca de taxa).
 *
 *   returnEmpty(): string|false
 *       Indica/consulta o estado de saida pendente do ultimo processamento.
 *
 * --------------------------------------------------------------------------
 * API: class LPCM
 * --------------------------------------------------------------------------
 *   __construct(int $channels, int $bitDepth, bool $isBigEndian = false)
 *       channels: 1 (mono) ou 2 (stereo); bitDepth: 8, 16, 24 ou 32;
 *       isBigEndian: ordem de bytes do PCM.
 *
 *   encodeMono(array $samples): string
 *       Converte um array de amostras inteiras em PCM bruto mono.
 *
 *   decodeMono(string $pcmData): array
 *       Converte PCM bruto mono em array de amostras inteiras (com extensao
 *       de sinal de acordo com bitDepth).
 *
 *   encodeStereo(array $leftSamples, array $rightSamples): string
 *       Intercala dois arrays de amostras (L/R) em PCM bruto estereo.
 *
 *   decodeStereo(string $pcmData): array
 *       Decodifica PCM estereo em [arrayEsquerdo, arrayDireito].
 *
 * --------------------------------------------------------------------------
 * API: class ByteBuffer
 * --------------------------------------------------------------------------
 *   __construct(int $initialCapacity = 4096)
 *   append(string $data): void
 *   appendBuffer(object $source, int $offset = 0, ?int $length = null): void
 *   static supportsNativeBuffer(object $source): bool
 *   length(): int
 *   has(int $bytes): bool
 *   pop(int $bytes): string
 *   peek(int $bytes): string
 *   discard(int $bytes): void
 *   clear(): void
 *   capacity(): int
 *   Integracao binaria C: psampler_binary.h; docs/native-buffers.md.
 *
 * --------------------------------------------------------------------------
 * API: class PcmBuffer (final, nao clonavel/serializavel)
 * --------------------------------------------------------------------------
 *   __construct(int $sampleRate, int $channels) // 1 ou 2 canais
 *   append(string $pcm): void // somente frames completos PCM16LE
 *   size(): int; capacity(): int; sampleRate(): int; channels(): int
 *   clear(): void; flush(): PcmBuffer
 *   reset(int $sampleRate, int $channels): void; toString(): string
 *   toMono(): PcmBuffer; toStereo(): PcmBuffer
 *   resample(int $sampleRate): PcmBuffer
 *   canInvoke(string $operation): bool
 *   invoke(string $operation, mixed ...$args): mixed // args posicionais
 *   Transformacoes mutam o proprio objeto, sem zend_string intermediaria.
 *   Integracao C publica: psampler_native.h; contrato: docs/pcm-buffer.md.
 *
 * --------------------------------------------------------------------------
 * API: funcao global stereoToMono
 * --------------------------------------------------------------------------
 *   stereoToMono(string $pcmData): string
 *   PCM16LE stereo intercalado -> mono; tamanho multiplo de 4 bytes ou
 *   ValueError. Vazio -> vazio; saida tem exatamente metade dos bytes.
 *
 * --------------------------------------------------------------------------
 * API: funcao global interleavePcmStereo
 * --------------------------------------------------------------------------
 *   interleavePcmStereo(string $leftPcm, string $rightPcm): string|false
 *       Intercala dois canais PCM 16-bit (L e R) em um stream estereo.
 *       Regras:
 *         1) left/right devem ter tamanho multiplo de 2 bytes (16-bit);
 *            caso contrario retorna false (E_WARNING).
 *         2) usa o maior numero de samples entre L e R; o lado que acabar
 *            antes e preenchido com 0 (silencio).
 *         3) saida = max_samples * 4 bytes (2 bytes L + 2 bytes R).
 *         4) sample_rate NAO e responsabilidade desta funcao (deve ser
 *            tratado por quem chama).
 *         5) string vazia e tratada como silencio.
 *
 * --------------------------------------------------------------------------
 * API: funcao global monoToStereo
 * --------------------------------------------------------------------------
 *   monoToStereo(string $pcmData): string
 *       Converte PCM 16-bit mono em estereo intercalado, duplicando cada
 *       amostra nos canais L/R. Uma entrada de tamanho impar lanca ValueError,
 *       pois contem uma amostra PCM16 incompleta.
 *
 * --------------------------------------------------------------------------
 * DETALHES INTERNOS DE DSP
 * --------------------------------------------------------------------------
 *   - Filtro: sinc janelado por Kaiser (FILTER_LENGTH=64, KAISER_BETA=8.6),
 *     dividido em 256 fases polyphase para interpolacao suave.
 *   - Buffer de streaming interno limitado a MAX_BUFFER_SIZE (8192) amostras.
 *   - Pos-processamento: remocao de DC offset (passa-alta de 1 polo) e soft
 *     clipping para evitar distorcao em [-32768, 32767].
 *   - Gerenciamento de memoria via emalloc/efree (pool do Zend) para os
 *     contextos/buffers; o adapter Resampler produz zend_string e o adapter
 *     PcmBuffer produz storage nativo com posse transferida ao objeto.
 *   - Resampler e streaming mono. PcmBuffer mantem estado DSP por canal
 *     entre blocos e flush() emite a cauda final uma vez por stream.
 *
 * --------------------------------------------------------------------------
 * BUILD
 * --------------------------------------------------------------------------
 *   Como extensao dinamica:  phpize && ./configure && make
 *   Como extensao estatica:  ver buildspc.sh (linka no binario PHP, util
 *                            quando o PHP local nao suporta dynamic loading).
 * ==========================================================================
 */

#ifndef PHP_PSAMPLER_H
#define PHP_PSAMPLER_H

extern zend_module_entry psampler_module_entry;
#define phpext_psampler_ptr &psampler_module_entry

/*
 * Versionamento (SemVer: MAJOR.MINOR.PATCH)
 *   0.1.0 - Versao inicial: classes Resampler e LPCM.
 *   0.2.0 - Adicionada a funcao global interleavePcmStereo() e registro da
 *           tabela de funcoes do modulo.
 *   0.3.0 - Adicionada a funcao global monoToStereo().
 *   0.4.0 - Adicionada a classe ByteBuffer com armazenamento circular.
 *   0.5.0 - Adicionada a classe PCMAnalyzer para features acústicas PCM16.
 *   0.6.0 - Adicionada evidencia nativa de ring ao scan de PCMAnalyzer.
 *   0.6.1 - Cache LRU process-wide dos bancos FIR sinc-Kaiser.
 *   0.7.0 - AcousticStreamAnalyzer incremental orientado a eventos.
 *   0.8.0 - MonotonicTimerFd no Linux e funcao experimental psampler_rtp_parse().
 */
#define PHP_PSAMPLER_VERSION "0.8.0"

#ifdef PHP_WIN32
#   define PHP_PSAMPLER_API __declspec(dllexport)
#elif defined(__GNUC__) && __GNUC__ >= 4
#   define PHP_PSAMPLER_API __attribute__ ((visibility("default")))
#else
#   define PHP_PSAMPLER_API
#endif

#ifdef ZTS
#include "TSRM.h"
#endif

#endif /* PHP_PSAMPLER_H */

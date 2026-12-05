# Acoustic Fingerprint Engine V2

A engine reconhece trechos de assinaturas cadastradas de PCM16LE mono a 8 kHz.
`classification` é um metadado do cadastro. O consumidor avalia o evento em
conjunto com as demais evidências e toma as decisões de telefonia. A versão
pretendida da extensão é **0.9.0** após homologação. A versão declarada nesta
árvore continua **0.8.0**.

## API PHP

```php
final class AcousticFingerprintDatabase
{
    public function __construct(array $options = []);
    public function add(string $id, string $pcm, array $metadata = []): void;
    public function seal(): void;
    public function save(string $path): void;
    public static function load(string $path): AcousticFingerprintDatabase;
    public function count(): int;
    public function stats(): array;
}

final class AcousticFingerprintDetector
{
    public function __construct(
        AcousticFingerprintDatabase $database,
        int $sampleRate = 8000,
        int $frameDurationMs = 20,
        array $options = []
    );
    public function push(string $pcm): ?array;
    public function pushBuffer(PcmBuffer $pcm): ?array;
    public function markAnswered(): void;
    public function discontinuity(): void;
    public function state(): array;
    public function metrics(): array;
    public function reset(): void;
}
```

`add()` aceita referências entre 1 e 30 segundos com amostras completas. O
identificador tem 1 a 128 bytes, é case-sensitive e aceita letras ASCII, dígitos,
ponto, hífen e sublinhado. Os metadados são uma tabela plana de strings, com
até 32 chaves de 1 a 64 bytes usando os mesmos caracteres, valores de até 1024
bytes e um total codificado de até 4096 bytes por assinatura. Os valores gerais
são bytes opacos. `classification`, quando presente, é um identificador de até
64 bytes. O default é `unknown`. Exemplos incluem `voicemail`, `announcement`,
`automatic_screening`, `human`, `ringback`, `music` e `silence`. A mesma
validação acústica vale para todas as classes. Silêncio e tons estacionários
servem como controles negativos.

`seal()` é idempotente. Depois da finalização, o banco fica imutável e pode
ser usado por qualquer detector no mesmo contexto Zend. `load()` retorna um
banco selado. Um banco vazio pode ser selado e nunca confirma eventos.
O construtor do banco reserva `options` para futuras versões e aceita apenas
o array vazio.

Entradas inválidas, IDs duplicados e referências sem informação suficiente
lançam `ValueError`. O PHP aplica `TypeError` para tipos incompatíveis.
Erros de arquivo, de formato, de recursos do banco e operações incompatíveis
com o estado do banco lançam `RuntimeException`. Uma instância ainda sem
inicialização ou a segunda chamada ao seu construtor lança `Error`.
As classes são finais, sem clonagem, serialização PHP ou propriedades dinâmicas.

| Opção do detector | Default | Faixa |
| --- | ---: | --- |
| `max_pre_answer_ms` | 45000 | Inteiro de 1 a 120000 |
| `max_post_answer_ms` | 10000 | Inteiro de 1 a 120000 |
| `min_match_ms` | 500 | Inteiro de 500 a 2000 |
| `min_match_score` | 0,60 | Número finito em (0, 1] |

Chaves desconhecidas geram `ValueError`. `sampleRate` aceita 8000.
`frameDurationMs` aceita 10, 20, 30, 40 ou 60 e define a unidade do contador
de quadros nominais.

### Cadastro offline

```php
<?php
declare(strict_types=1);

$database = new AcousticFingerprintDatabase();
$database->add(
    id: 'voicemail_001',
    pcm: file_get_contents(__DIR__ . '/voicemail_001.s16le'),
    metadata: ['classification' => 'voicemail', 'group' => 'operator_a'],
);
$database->add(
    id: 'announcement_001',
    pcm: file_get_contents(__DIR__ . '/announcement_001.s16le'),
    metadata: ['classification' => 'announcement'],
);
$database->seal();
$database->save(__DIR__ . '/acoustic.psdb');
```

Os dois arquivos de referência do exemplo contêm amostras brutas, sem
cabeçalho WAV. Cadastre recortes representativos e guarde a relação de origem
em metadados para reproduzir a homologação.

### Worker e sessão

```php
<?php
declare(strict_types=1);

// Uma vez no contexto PHP do worker.
$database = AcousticFingerprintDatabase::load(__DIR__ . '/acoustic.psdb');

// Uma instância para cada chamada.
$detector = new AcousticFingerprintDetector(
    database: $database,
    sampleRate: 8000,
    frameDurationMs: 20,
    options: ['max_pre_answer_ms' => 45000, 'max_post_answer_ms' => 10000],
);

$onMedia = static function (string|PcmBuffer $pcm) use ($detector): ?array {
    return $pcm instanceof PcmBuffer ? $detector->pushBuffer($pcm) : $detector->push($pcm);
};
$onAnswer = $detector->markAnswered(...);
$onDiscontinuity = $detector->discontinuity(...);

// Adapte a ordem ao fluxo RTP real da sessão.
$evidence = $onMedia($earlyMediaPcm);
$onAnswer();
$evidence ??= $onMedia($postAnswerPcm);
$metrics = $detector->metrics();
```

Para usar também `AcousticStreamAnalyzer`, mantenha uma instância por sessão
e entregue a ela os mesmos blocos PCM. Seus callbacks têm o contrato padrão,
independente do detector. `pushBuffer()` usa os getters de `psampler_native.h`
no thread chamador. Valida o objeto, inicialização, PCM16LE, mono, taxa e
tamanho. A análise lê a memória emprestada apenas durante o processamento
nativo síncrono, antes de construir o resultado PHP. Nenhum callback,
mutação do buffer ou conversão para string ocorre nesse caminho.

## Extração espectral e índice

O extrator em `acoustic_fingerprint_spectrum.c` usa marcos espectrais. Os
marcos permitem consultar apenas as ocorrências de cada padrão local e votar
no alinhamento mesmo com áudio anterior à assinatura. O código reaproveita a
leitura PCM16LE de `pcm_core.h`. A FFT e a seleção de picos são próprias desta
engine. O plano de FFT radix-2, coeficientes Hann e permutação bit-reversal
pertencem ao banco. As duas APIs de análise PCM existentes continuam disponíveis
independentemente.

1. Cada janela tem 256 amostras (32 ms). O passo é de 160 amostras (20 ms).
   Remova a média e descarte a janela se seu RMS AC for inferior a 64 unidades
   de PCM16. Aplique Hann e calcule as potências da FFT.
2. Use os bins 10 a 108, inclusive, correspondentes a 312,5–3375 Hz. Resolução
   nominal de 31,25 Hz. Exija pelo menos 35% da energia espectral na banda.
   Descarte concentração superior a 62% da banda em um único bin.
3. Retenha três máximos locais, separados por pelo menos quatro bins. Cada
   pico deve superar 5,5% da potência do bin dominante. Os três juntos devem
   atingir pelo menos 27% da energia dentro da banda.
4. Quantize cada frequência com `floor(bin / 2)`, em passos de 62,5 Hz.
   Combine o quadro âncora com alvos a 2, 4 e 6 hops (40, 80 e 120 ms). Cada
   extremo deve ter um pico sem equivalente a ±1 bin quantizado no outro.
   Forme todas as combinações de dois picos ordenados em cada extremo.
   Cada código de 26 bits contém os quatro bins e a distância temporal.
   Há no máximo 9 códigos por distância e 27 por âncora.
   Quando esse caminho não gera hashes, a V2 compara quatro bandas delimitadas
   pelos bins 3, 11, 23, 46 e 109 (extremo superior exclusivo). Em cada banda,
   guarda o máximo local à banda e a energia relativa ao espectro inteiro.
   Exige um máximo acima de 7,5% do total e menos de 95% nos três bins
   centrados no dominante. Cada par temporal com variação acumulada de pelo
   menos dois níveis de energia pode gerar seis projeções de duas bandas.
   A marca 3 nos dois bits superiores distingue os códigos alternativos.
5. O cadastro exige ao menos 12 hashes distintos em posições espaçadas por
   40 ms, com pelo menos 500 ms de extensão e cobertura mínima de 40% nesse
   trecho. A busca da região informativa admite até 600 ms entre créditos e
   encerra a evidência acumulada ao atingir 4 s desde o primeiro crédito.
6. `seal()` ordena os postings por hash, assinatura e posição de referência.
   Um diretório de 65.536 prefixos (1.048.576 a partir de 524.288 postings) aponta para subintervalos contíguos
   ordenados. Haverá busca binária local por hash. Ocorrências acima de 24
   posições ou distribuídas por mais de 12 assinaturas são comuns e excluídas
   de toda votação. As ocorrências ficam no arquivo para reproduzir a regra
   no carregamento.

## Evidência, pontuação e ambiguidade

Cada hash consultado vota em pares de assinatura e posição de referência. Um
novo candidato requer pelo menos três hashes do mesmo par numa âncora. O
candidato congela o deslocamento `âncora_da_consulta - âncora_da_referência`.
Âncoras posteriores buscam sua posição prevista e toleram um hop em cada
direção. A posição prevista tem prioridade. A posição da consulta e a da
referência devem avançar pelo menos dois hops desde o último crédito. Um
crédito exige três hashes locais coincidentes, incluindo um hash ainda
inédito para aquele candidato. Apenas um hash novo conta por crédito.

Um candidato com apenas um crédito expira após mais de cinco hops (100 ms)
sem corroboração. A partir do segundo crédito mantém a tolerância de 30
hops (600 ms) sem novo crédito. Todos expiram ao chegar a 200 hops desde o
primeiro crédito. A confirmação só ocorre na âncora de um novo crédito
quando os três limites da tabela forem atendidos.

| Medida | Definição |
| --- | --- |
| `distinct_hashes` | Quantidade de créditos. Cada crédito representa um hash diferente e posições independentes. Exige pelo menos 12. |
| `matched_hashes` | Soma dos hashes locais que corroboraram âncoras creditadas. Pode incluir ocorrências repetidas de um hash para diagnóstico. |
| `matched_duration_ms` | `(última_âncora - primeira_âncora + 1) * 20` na consulta. Exige `min_match_ms`. |
| `match_score` | `distinct_hashes / (1 + floor((última_âncora - primeira_âncora) / 2))`. Mede cobertura temporal em `[0, 1]` e exige `min_match_score`. |

O detector prefere maior score, mais créditos, mais créditos na posição
exata e, em empate, a ordem de cadastro seguida pelo menor offset. Uma
assinatura concorrente torna o resultado ambíguo quando tem crédito nos
últimos cinco hops (100 ms), pelo menos 75% dos créditos e do intervalo do melhor
candidato e score a até 0,10 abaixo dele. IDs diferentes com o mesmo metadado `group` explícito e não vazio e a mesma
classificação competem apenas pela escolha da referência representativa.
Sem grupo explícito, ou com grupos ou classes distintos, aplica-se a regra de ambiguidade. Os alinhamentos concorrentes do mesmo ID
participam da escolha do melhor alinhamento. Em caso ambíguo, o processamento
continua e o método retorna `null`. A pontuação é uma medida de evidência
local experimental.

A única emissão é um array com `event` igual a `fingerprint.matched` e
`final` igual a `true`. Além das quatro medidas da tabela, inclui
`fingerprint_id`, `classification`, `match_start_ms`,
`alignment_offset_ms`, `elapsed_ms`, `post_answer_ms` e `phase` da
confirmação. `match_start_ms` é o início da primeira âncora creditada na
consulta. `alignment_offset_ms` é o deslocamento estimado da origem da
referência no eixo de áudio do detector. Pode ser negativo em um recorte.
`elapsed_ms` conta amostras até a confirmação.

## Streaming e ciclo de vida

`push()` aceita fragmentação arbitrária, incluindo blocos de um byte, e
retém no máximo um byte PCM pendente. Ambos os caminhos têm limite de
240.000 bytes por chamada, validado antes de mutar o estado. Um buffer PCM
válido contém amostras completas. `push('')` e um `PcmBuffer` vazio são
operações sem efeito. A análise não preenche lacunas nem janelas incompletas
com zeros.

Em cada segmento contínuo, a primeira FFT ocorre ao receber a amostra 256.
Preserva 96 amostras, de modo que as seguintes ocorrem nas amostras 416, 576
e assim por diante. A janela de índice `n` começa na amostra
`segment_start + n * 160`, na escala acumulada da sessão. Os hashes de sua
âncora são processados quando termina a janela `n + 6`. Isso representa
152 ms entre o início da âncora e os seus votos, incluindo os 32 ms da
última janela. As posições são quantizadas por hop a partir de cada segmento.
Os milissegundos exibidos truncam frações em direção a zero.

Ao confirmar uma correspondência, o processamento para na amostra que
completou a FFT decisiva e ignora o restante do bloco. O estado fica terminal
até `reset()`. Chamadas válidas posteriores retornam `null`. Ao esgotar
o orçamento vigente, o detector ignora os bytes seguintes da fase e descarta
byte pendente, sobreposição, picos e votos. Com os mesmos bytes e marcações nas
mesmas fronteiras, o evento e a amostra final independem da fragmentação.

`markAnswered()` abre a fase `post_answer` uma única vez. Se o orçamento
prévio ainda estava aberto, mantém a continuidade, os votos, os picos, a
sobreposição e o byte pendente. Se uma amostra começou antes do atendimento
e termina depois, ela conta na fase em que se completa. Se a fase anterior
esgotou o orçamento, o pós-atendimento começa limpo, com um orçamento próprio.
As duas fases limitam **tempo de áudio aceito**, não relógio de parede.
A aplicação pode usar `MonotonicTimerFd` para deadlines reais.

`discontinuity()` descarta byte pendente, sobreposição, picos, votos e
ambiguidade. A primeira janela do próximo segmento recomeça em 256 amostras.
Os contadores, o orçamento, a fase e uma correspondência final são preservados.
Não se imputa o tempo de pacotes ausentes. A aplicação pode entregar amostras
de concealment como PCM se a continuidade temporal ainda fizer sentido.
`reset()` reinicia sessão, orçamento, fase, estado final e métricas,
mantendo banco e configuração.

`state()` retorna `status` (`searching`, `ambiguous`, `exhausted` ou
`matched`), `answered`, `phase`, `elapsed_ms`, `pre_answer_ms`,
`post_answer_ms`, `pending_bytes` e `window_samples`. No estado final
inclui `match_start_ms` e `match_phase`. A fase presente pode mudar após
uma confirmação pré-atendimento. A fase da confirmação fica registrada.

Cada detector guarda uma referência Zend forte ao banco. O GC enxerga essa
referência. A destruição dos detectores e do banco pode ocorrer em qualquer
ordem no mesmo request ou contexto PHP de vida longa. Coroutines da mesma
thread podem compartilhar o banco selado. Cada chamada RTP possui seu próprio
detector. Em ZTS e NTS, carregue um banco em cada contexto que tenha seu próprio
ciclo de vida de objetos. Processos distintos carregam cópias próprias. Nenhum
objeto Zend é armazenado em globais de sessão ou transferido entre threads.

## Formato PSDB v1

O formato é 1 e o algoritmo é 2. Reconstrua bancos do algoritmo 1 a partir do PCM original. Os campos numéricos
do disco são little-endian e não usam layouts C. O arquivo contém cabeçalho de
64 bytes, referências em ordem de cadastro, postings ordenados e CRC-32 IEEE
de quatro bytes sobre todo o conteúdo anterior.

| Offset no cabeçalho | Campo |
| ---: | --- |
| 0 | 8 bytes `PSDB\r\n\x1a\n` |
| 8, 10 | Versões do formato e do algoritmo, u16 |
| 12, 16 | Comprimento do cabeçalho e taxa PCM, u32 |
| 20, 22, 24, 26 | Janela, hop, picos e lookahead, u16 |
| 28, 30 | Bins por passo quantizado e limite de postings por hash, u16 |
| 32, 36, 40, 44 | Contagens de assinaturas e postings, bytes da seção de referências e bytes da seção de postings, u32 |
| 48, 50, 52, 54, 56 | Limite de assinaturas por hash, menor e maior bin FFT, passo do pareamento em hops e picos em cada extremo do hash, u16 |
| 58–63 | Reservados, zero |

Uma referência começa com tamanho do ID, tamanho dos metadados, quantidade de
janelas completas e um reservado zero, todos u16. Seguem os bytes do ID e os
registros de metadados, cada qual com tamanho da chave u8, tamanho do valor
u16, chave e valor. Um posting tem 8 bytes, contendo hash u32, ordinal da
assinatura (base zero) u16 e posição da âncora (base zero) u16. Na chave, os
bits 0–5 e 6–11 são os dois bins quantizados da âncora, 12–17 e 18–23 são
os dois bins do alvo e 24–25 indicam qual distância foi usada, em ordem
40, 80 e 120 ms. O arquivo guarda hashes e metadados, sem o áudio original.
Metadados usam o próprio formato em bytes, sem desserialização genérica PHP.

`load()` valida tamanho real, magic, versões, parâmetros e tamanhos
declarados e faz uma passagem de CRC antes de alocar as seções maiores.
Na leitura efetiva verifica limites por registro, IDs e chaves duplicados,
ordem estrita, hashes, referências, posições, diversidade mínima estrutural
e CRC novamente. O CRC detecta corrupção acidental. Use arquivos de origem
confiável. A API aceita caminhos locais POSIX, respeita `open_basedir` no
binding e só carrega arquivos regulares. `save()` grava num temporário
exclusivo do mesmo diretório com permissões restritas, sincroniza o arquivo
e publica com `rename()` atômico. Quem abre o destino vê um arquivo completo.
A confirmação de durabilidade da entrada de diretório após queda de energia
fica fora do contrato. Diretórios de implantação devem estar sob controle
da aplicação.

## Limites, custo e métricas

| Recurso | Limite da V2 |
| --- | ---: |
| Arquivo | 40 MiB |
| Assinaturas e postings brutos por banco | 4096 e 4.000.000 |
| Metadados por referência / por banco | 4096 bytes / 4 MiB |
| PCM síncrono por chamada | 240.000 bytes |
| Histórico PCM e espectral | 256 amostras de trabalho, 96 de sobreposição após cada FFT, 7 conjuntos de 3 picos |
| Hashes e postings por âncora de consulta | 27 e até 648 visitas a postings |
| Candidatos simultâneos / créditos por candidato | 88 / 64 |
| Tabela de votos / sondagens por operação | 1024 slots / 16 |
| Tempo de áudio analisável | Até 120.000 ms por fase |

A FFT custa `O(N log N)` por janela. O trabalho de correspondência é
`O(H log P + H L (S + C) + C (S + H U))` no pior caso, com `H` hashes por
âncora, `P` postings no maior bucket, `L` postings aceitos por hash,
`S` sondagens no mapa, `C` alinhamentos ativos e `U` créditos guardados
por candidato. A busca nunca varre todas as assinaturas por quadro. Quando
um limite de votos ou candidatos é atingido, a âncora inteira e a evidência
ativa são descartadas e a busca continua a partir de âncoras posteriores.
`seal()` custa uma ordenação de postings seguida de passagem linear pelo
índice e pelos buckets. `load()` valida o arquivo já ordenado, verifica
unicidade dos IDs e monta o diretório.

`memory_bytes` do detector é o `sizeof` real da estrutura alocada,
estruturalmente cerca de 24 KiB em LP64 e limitado por asserção estática
a 32 KiB. `zend_object_bytes` informa separadamente o tamanho do wrapper,
e `shared_database_bytes` informa a memória residente reservada pelo
núcleo do banco. Os tamanhos excluem overhead do alocador. A tabela de votos
e lista de slots ocupados são automáticas e somam cerca de 9,3 KiB por
chamada ativa. A FFT usa cerca de 2,6 KiB de temporários automáticos
separadamente da votação. As pilhas não ficam retidas por sessão.

`stats()` retorna `sealed`, `signatures`, `postings` (inclui os comuns),
`indexed_hashes`, `common_hashes`, `metadata_bytes`, `memory_bytes`,
`format_version` e `algorithm_version`. A memória estrutural do núcleo
do banco é de aproximadamente 39,2 MiB no limite em LP64, incluindo a
capacidade de postings de 8 bytes cada, dados de referência, ponteiros e
o diretório de até cerca de 4 MiB. Durante cadastro, finalização e leitura
existem reservas transitórias. O carregamento pode usar cerca de 6 MiB de
contadores de âncoras além da estrutura final. O alocador nativo do banco
tem limites por instância e sua reserva fica fora de `memory_limit` do Zend.
Assim, RSS e número de bancos carregados devem ser medidos no worker.

`metrics()` inclui:

- `frames_processed` e `samples_processed` contabilizam quadros nominais
  completos e amostras aceitas. O primeiro é a divisão inteira global
  pela duração configurada do quadro.
- `fft_windows_processed` conta tentativas espectrais completas, incluindo
  janelas rejeitadas pela energia. `hashes_generated` e `hashes_discarded`
  contam hashes criados e hashes comuns descartados na consulta.
- `index_lookups` conta chaves consultadas. `candidate_comparisons` conta
  visitas a postings admitidos para votação. `active_candidates` e
  `peak_active_candidates` são o número atual e o máximo de alinhamentos.
- `matches_found`, `ambiguous_matches`, `discontinuities` e
  `work_limit_hits` contam resultado final, entradas em estado ambíguo,
  marcações explícitas de descontinuidade e âncoras descartadas por saturação.
- `memory_bytes`, `zend_object_bytes` e `shared_database_bytes` separam
  o detector nativo, seu wrapper e o armazenamento compartilhado.

O processamento faz zero I/O, zero threads adicionais e zero alocações
PHP no caminho válido sem evento. A validação mede CPU por quadro de 20 ms e memória residente por sessão. A meta de CPU depende do hardware e da diversidade do banco.

Na validação com nove referências e score de 0,60, o banco reconheceu a
família correta nos 39 áudios completos. Quatro gravações T05 continham
quase cópias de trechos cadastrados. A contagem independente ficou em
24/24 para T03, 8/8 para T12 e 3/7 para T05, totalizando 35/39 ante a
meta de 36. Outras nove mensagens com grupos textuais distintos também
geraram correspondência. A homologação foi reprovada. O validador gera
o relatório detalhado em `validation/fingerprint-real/REPORT.md`.

## Testes e homologação

A suíte PHPT prepara cadastros e persistência válidos e inválidos, lifecycle,
fragmentação e paridade com `PcmBuffer`, entrada desconhecida, silêncio,
tom, ringback, ganho, ruído, deslocamento, perda curta, orçamento, transição
de fase, ambiguidade e saturação. Usa sequências determinísticas de três
bandas simultâneas e a fala sintética existente como áudio desconhecido.
Essas fixtures exercitam o contrato técnico.

Para reproduzir os testes, execute os PHPT novos e a suíte existente
em builds NTS e ZTS, incluindo compartilhado e estático, e verifique
`php --ri psampler`. O teste C independente pode ser executado com ASan
e UBSan, com fuzzing determinístico de PCM e PSDB.

```bash
cc -std=c11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
  tests/acoustic_fingerprint_asan.c acoustic_fingerprint.c \
  acoustic_fingerprint_spectrum.c fingerprint_database.c -lm -o /tmp/psampler-fingerprint-asan
/tmp/psampler-fingerprint-asan
```

Os [benchmarks](../bench/acoustic-fingerprint/README.md) comparam o detector
individual e 10, 100, 300 e 500 sessões, bancos com 10, 100 e 1.000 assinaturas
e a combinação com `AcousticStreamAnalyzer`.

Na homologação do acoustic-lab, deduplique acusticamente e separe cadastro e
teste por tentativa de chamada e origem do áudio. Mantenha todas as variantes
da mesma gravação no mesmo conjunto. Comece pelas três maiores famílias de
caixa postal, verifique a equivalência acústica dentro delas e use rótulos
semânticos como auxílio para revisão auditiva. Compare áudio completo e
recortado, incluindo trechos pré e pós-200, mensagens de famílias
desconhecidas, competição entre classes e controles de silêncio, ringback e
fala humana. Meça confirmação progressiva nas janelas de 250, 500, 1000,
1500, 2000, 3000 e 5000 ms. As duas menores incluem o efeito do intervalo
mínimo e do lookahead. Registre taxas de reconhecimento, falsos positivos,
ambiguidade, latência e saturação por classe e condição do áudio.

Transcodificação, clipping, variações de ganho, ruído e perda podem alterar os
picos ou a sequência temporal. Alterações de velocidade, drift acumulado,
voz esparsa ou espectros dominados por poucas frequências podem reduzir
substancialmente a correspondência. Valide essas condições com áudio
representativo antes de escolher parâmetros operacionais.

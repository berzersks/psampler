# Benchmark de fingerprint

Execute com um CLI PHP que carregue a extensão local, usando a mesma configuração
de build em toda a comparação.

```bash
./php bench/acoustic-fingerprint/run.php --sessions=300 --signatures=1000 --mode=fingerprint --composition=diverse --seconds=15
./php bench/acoustic-fingerprint/run.php --sessions=300 --signatures=1000 --mode=both --composition=common --seconds=600
PSAMPLER_BENCH_PHP=./php bash bench/acoustic-fingerprint/run-matrix.sh
```

Cada execução mede a alimentação sequencial de sessões independentes e emite
um objeto JSON. A matriz usa um processo por cenário. A composição `common`
repete uma referência em metade das assinaturas para exercitar o filtro de
postings, a concorrência de evidência e a falta de confirmação. A composição
`diverse` registra sequências diferentes. O modo `stream` mede apenas o
`AcousticStreamAnalyzer`, `fingerprint` mede apenas o detector e `both`
alimenta os dois com os mesmos blocos.

O tempo de CPU vem de `getrusage()` e inclui o loop PHP. Os percentis de
parede são de chamadas amostradas com `hrtime()` e incluem o custo do relógio.
O throughput usa todos os blocos intercalados. Compare cenários na mesma
máquina, com o mesmo binário, e repita as medições. O custo por quadro
representa processamento em burst, sem pacing de RTP.

O custo do índice cobre os cadastros e a finalização e exclui a geração de
fixtures. O tempo de carregamento pode se beneficiar do cache do sistema.
RSS, quando disponível, inclui o processo inteiro. Bytes Zend incluem o
runtime PHP e o array de amostras. A estimativa estrutural do banco usa a
capacidade nativa reservada. Para uma execução prolongada use `--seconds=600`
ou mais e compare as amostras de memória a cada 120 segundos de áudio. As
métricas são coletadas e os detectores reiniciados entre esses blocos, fora
da janela cronometrada, para reabrir o orçamento de áudio.

O probe separado informa a primeira confirmação de uma referência com
silêncio anterior e ganho alterado. Ausência de evento é representada por
`null`. Em áudio desconhecido, a contagem de eventos, os hashes e as
comparações vêm do detector. Um falso positivo congela a sessão correspondente
até o reset seguinte e deve ser considerado ao interpretar o throughput.
O controle de áudio desconhecido usa a semente `15137`. Ela compartilha no
máximo 120 ms de bandas idênticas consecutivas com as referências da matriz.
A semente anterior, `61277`, compartilhava 660 ms de PCM idêntico com uma
referência no banco de 1.000 assinaturas.

## Validação do dataset real

A compilação copia as fontes para uma pasta de build local e gera um wrapper
PHP que carrega somente a extensão compartilhada compilada ali. O script de
build aceita um diretório de destino, `PHP_CONFIG`, `PHPIZE`, `CFLAGS` e
`JOBS`. O padrão local usa PHP 8.5 e otimização para a CPU da máquina.

```bash
out="$PWD/validation/fingerprint-real"
mkdir -p "$out"
bench/acoustic-fingerprint/build-real.sh > "$out/build.log" 2>&1
data=/home/lotus/Downloads/05-12-2026_10_21_17/recordings/2026/12
cmake-build-debug/fingerprint-real/php bench/acoustic-fingerprint/validate-real-dataset.php \
  --dataset="$data/dataset.jsonl" --labels="$data/labels-fingerprint-v1.jsonl" --output="$out"
```

A auditoria offline de cópias usa Python 3 com NumPy. Selecione o interpretador
com `--python=/caminho/para/python3` ou `FP_PYTHON`. As sondas locais usam
GDB, nm e strace. Os testes de codecs usam FFmpeg com libopus e a biblioteca
compartilhada libbcg729. O compilador C precisa oferecer ASan e UBSan.
O validador roda os PHPT em uma cópia temporária dos testes. Para cobrir toda
a matriz opcional, forneça os mesmos módulos da ABI do PHP usado no build:

- `FP_PHPT_MODULES` contém os caminhos de curl, Swoole com Buffer e
  psampler_binary_test separados por dois-pontos.
- `FP_PHPT_ABI` aponta ao fixture psampler_binary_test compilado em modo de
  emulação da ABI. `FP_PHPT_UPSTREAM` aponta ao Swoole sem Buffer.
  `FP_PHPT_CURL` contém o caminho de curl para esse processo.
- `FP_PHPT_NO_BRIDGE` aponta ao build da mesma extensão configurado com
  `--disable-psampler-swoole-bridge`. `PSAMPLER_REC2_8K` aponta à gravação
  externa preparada conforme tests/acoustic-fixtures/recordings.md.

O código de saída é 1 se faltar uma verificação obrigatória ou alguma meta
falhar. `queries.jsonl` identifica as duas modalidades de consulta e os 41
WAVs avulsos. `split.json` identifica as cópias entre partições, inclusive
recortes registrados reproduzidos dentro de outra chamada. `benchmark.jsonl`
separa capturas reais e trajetórias sintéticas. `robustness.jsonl` mantém as
variantes ligadas à gravação original. O banco temporário e o PCM da sonda
são removidos ao final.

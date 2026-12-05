# Benchmark de fingerprint

Execute com um CLI PHP que carregue a extensão V1, usando a mesma configuração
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

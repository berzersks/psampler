<?php
declare(strict_types=1);

function validationReport(array $s, string $out): void
{
    $q = $s['queries'];
    $refs = json_decode(file_get_contents("$out/references.json"), true, flags: JSON_THROW_ON_ERROR);
    $split = json_decode(file_get_contents("$out/split.json"), true, flags: JSON_THROW_ON_ERROR);
    $rows = readRows("$out/queries.jsonl");
    $checks = $s['criteria'];
    $ok = count(array_filter($checks, fn($v) => $v['status'] !== 'PASS')) === 0;
    $md = ['# Homologação da Acoustic Fingerprint Engine com áudio real', '',
        '**Resultado global ' . ($ok ? 'PASS' : 'FAIL') . '.** No áudio completo, o banco reconheceu a família correta em '
            . array_sum($q['raw']) . '/39 gravações. A auditoria de cópias deixa '
            . array_sum($q['hits']) . '/39 acertos contabilizáveis sob a meta original de 36.',
        '', '## Reconhecimento', '',
        '| Família | Desenvolvimento | Referências | Teste completo bruto | Recortado bruto | Acertos independentes / total previsto |',
        '|---|---:|---:|---:|---:|---:|'];
    $groups = array_count_values(array_column($refs['candidates'], 'group'));
    $registered = array_count_values($refs['selected']);
    foreach (['T03', 'T12', 'T05'] as $g) {
        $cropped = array_filter($rows, fn($r) => $r['mode'] === 'cropped' && $r['partition'] === 'test'
            && $r['group'] === $g && $r['match'] === $g);
        $md[] = sprintf('| %s | %d | %d | %d/%d | %d/%d | %d/%d |', $g, $groups[$g], $registered[$g] ?? 0,
            $q['raw'][$g] ?? 0, $q['counts'][$g], count($cropped), $q['counts'][$g], $q['hits'][$g] ?? 0, $q['counts'][$g]);
    }
    $passSelf = count(array_filter($refs['candidates'], fn($v) => $v['self']));
    $md[] = '';
    $md[] = "No cadastro individual, $passSelf/53 confirmaram o próprio recorte. No banco conjunto, "
        . "{$q['self']}/9 confirmaram a família no áudio completo e {$q['selfId']}/9 emitiram o próprio ID. "
        . 'O seletor usa somente a matriz de consultas completas de desenvolvimento. Escolhe cobertura adicional por família, '
        . 'penaliza correspondências entre os três grupos e desempata por cobertura total e latência. '
        . 'A matriz acústica direcionada de cada candidata está em references.json.';
    $md[] = '';
    $md[] = '| Desenvolvimento | Reconhecimentos entre gravações distintas / pares direcionados |';
    $md[] = '|---|---:|';
    foreach ($groups as $g => $n) {
        $pairHits = 0;
        foreach ($refs['coverage'] as $id => $targets) {
            foreach ($targets as $qid => $latency) {
                $pairHits += $id !== $qid && $refs['candidates'][$id]['group'] === $g && $refs['candidates'][$qid]['group'] === $g;
            }
        }
        $md[] = "| $g | $pairHits/" . ($n * ($n - 1)) . ' |';
    }
    $md[] = '';
    $devFull = array_filter($rows, fn($r) => $r['mode'] === 'full' && $r['partition'] === 'dev' && isset($refs['candidates'][$r['id']]));
    $devHits = count(array_filter($devFull, fn($r) => $r['match'] === $r['group']));
    $md[] = 'Cada par usa uma única referência e o áudio completo da outra tentativa. A cobertura menor de T05 evidencia variabilidade dentro desse grupo textual. '
        . "Com as nove referências juntas, $devHits/" . count($devFull) . ' gravações dev completas confirmaram a família. '
        . 'Dois registros T03 têm primeira palavra após o teto de 45 s.';
    $md[] = '';
    $md[] = '## Integridade e independência';
    $md[] = '';
    $md[] = 'Foram validados os dois SHA-256 dos manifestos e o SHA-256 do payload PCM de cada WAV, com nomes únicos. '
        . 'Os 532 registros de 299 tentativas incluem 299 pré e 233 pós. Há 41 WAVs sem entrada no manifesto. '
        . 'A divisão usa os primeiros 32 bits de SHA-256 da tentativa. As referências vieram exclusivamente de dev. '
        . 'Teste de regressão previamente observado. O banco e os parâmetros foram fixados antes da consulta às gravações de teste.';
    $pairCounts = array_count_values(array_column($split['duplicate_pairs'], 'kind'));
    $md[] = '';
    $md[] = 'A auditoria encontrou estes **pares** entre partições: `' . json_encode($pairCounts) . '`. '
        . 'O script compara o PCM completo e também procura cada recorte registrado no áudio de teste. '
        . 'Após uma busca em 2 kHz, refina o atraso em 8 kHz. Exige cosseno absoluto de 0,98, cobertura de tempo e energia de 90%, '
        . 'e cosseno de 0,90 em pelo menos 90% das janelas ativas de 40 ms. A busca estima um ganho e atraso constantes. '
        . 'Cópias com drift, edição ou distorção forte podem escapar. Cada teste ligado a uma referência sai uma vez da contagem independente. '
        . 'Os pares, correlações e motivos de exclusão estão em split.json.';
    $md[] = '';
    $md[] = '## Extrator e banco';
    $md[] = '';
    $md[] = 'A V2 conserva os landmarks de três picos e, nas âncoras em que eles não produzem pares, '
        . 'usa trajetórias de máximos e energia relativa em quatro bandas, a partir de 93,75 Hz. '
        . 'A normalização pelo espectro da janela reduz a dependência de ganho. A variação entre quadros, os hashes distintos, '
        . 'o alinhamento, o lookahead de 120 ms e o score padrão de 0,60 continuam necessários. '
        . 'IDs com o mesmo group explícito e a mesma classification podem corroborar a mesma família. '
        . 'A versão do algoritmo no PSDB é 2. Arquivos da V1 precisam ser reconstruídos.';
    $before = "$out/before/extractor-diagnostics.jsonl";
    $md[] = '';
    $md[] = '| Coorte e versão | Janelas | Energia baixa | Banda baixa | Concentradas | Poucos picos | Espaçamento | Difusas | Três picos válidos | Âncoras alternativas | Hashes |';
    $md[] = '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|';
    foreach (['V1' => $before, 'V2' => "$out/extractor-diagnostics.jsonl"] as $version => $file) {
        if (!is_file($file)) {
            continue;
        }
        $logs = readRows($file);
        foreach (['53 candidatas', 'fixture de três bandas', 'fixture de fala'] as $type => $label) {
            $selected = array_filter($logs, fn($r) => match ($type) {
                0 => $r['family'] !== null, 1 => $r['id'] === 'synthetic', 2 => $r['id'] === 'synthetic_speech'
            });
            $m = array_column($selected, 'crop_metrics');
            $totals = [];
            foreach (['fft_windows_processed','low_energy','low_phone_band','concentrated','too_few_peaks',
                'peak_spacing','diffuse','valid_spectra','band_anchors','hashes_generated'] as $k) {
                $totals[] = array_sum(array_column($m, $k));
            }
            $md[] = "| $label $version | " . implode(' | ', $totals) . ' |';
        }
    }
    $md[] = '';
    $md[] = 'A V1 aceitou 1/53 candidatas com este recorte e 0/53 confirmaram o próprio áudio. '
        . 'O binário original com a única candidata admitida emitiu 0 eventos nos 39 testes completos (before/). '
        . 'Na homologação anterior informada, com 265 variantes e score reduzido a 0,40, o resultado foi 5/24 em T03. '
        . 'Os contadores espectrais descrevem o caminho de três picos. A V2 pode aproveitar a mesma janela no caminho por bandas. '
        . 'Os arquivos de diagnóstico incluem também âncoras estacionárias, ausência de pares, pressão de candidatos, '
        . 'falta de alinhamento, evidência, duração, score e hashes comuns. As métricas de auto-consulta param no evento.';
    $md[] = '';
    $md[] = 'Após o congelamento, a otimização de CPU ampliou o diretório para bancos grandes e guardou o comprimento das listas no índice. '
        . 'post-freeze.diff identifica também a instrumentação adicional e o recorte diagnóstico por PCM. frozen.sha256 e validated.sha256 identificam as duas revisões. '
        . 'O score, o conteúdo do banco, a seleção e as regras de evidência permaneceram os mesmos.';
    $md[] = '';
    $md[] = '## Latência e controles';
    $md[] = '';
    $md[] = 'A latência usa a entrega do pacote de 320 bytes que confirmou o evento menos o timestamp absoluto da primeira palavra. '
        . 'O detector recebe apenas PCM e sinalização de fase. O recorte diagnóstico delimita a primeira e a última âncora por análise do PCM com banco vazio. Somente o cadastro e o cálculo offline da latência usam palavras temporizadas. '
        . 'Mediana e P95 dos acertos independentes, pelo posto mais próximo, foram '
        . percentile($q['latency'], .5) . ' e ' . percentile($q['latency'], .95) . ' ms.';
    $md[] = '';
    $md[] = '| Desde a primeira palavra (ms) | Acertos independentes acumulados / 39 |';
    $md[] = '|---:|---:|';
    foreach ($s['cumulative_correct'] as $ms => $n) {
        $md[] = "| $ms | $n/39 |";
    }
    $md[] = '';
    $md[] = 'Os controles e denominadores constam na tabela de critérios. Cada fase indexada passou por uma consulta completa com seu próprio '
        . 'orçamento. robustness.jsonl também contém o replay das tentativas com ambas as fases no mesmo detector. '
        . 'O único humano provável limita qualquer inferência sobre falsos positivos em produção.';
    $md[] = '';
    $md[] = '### Correspondências fora das três coortes elegíveis';
    $md[] = '';
    $md[] = '| Gravação | Rótulo | Grupo textual | Família detectada | Entrega (ms) |';
    $md[] = '|---|---|---|---|---:|';
    foreach ($q['review'] as [$id,$class,$group,$pred,$at]) {
        $md[] = "| $id | $class | " . ($group ?? '—') . " | $pred | $at |";
    }
    $md[] = '';
    $md[] = 'Toda divergência com outro grupo textual identificado entra no critério estrito de família incorreta. '
        . 'Mensagens com prefixos gravados em comum podem atravessar grupos textuais. Isso requer revisão auditiva das referências e dos trechos alinhados. '
        . 'Eventos em material inconclusivo ou sem rótulo ficam pendentes de revisão.';
    $md[] = '';
    $aligned = $s['cross_group_alignments'];
    $high = count(array_filter($aligned, fn($r) => $r['confidence'] === 'alta'));
    $correlated = count(array_filter($aligned, fn($r) => $r['waveform_cosine'] >= .9));
    $md[] = "Entre as divergências de grupo, $high têm confiança alta. Em $correlated de " . count($aligned)
        . ' trechos confirmados, o cosseno absoluto entre os PCM supera ou iguala 0,90 ao refinar o alinhamento em ±20 ms. '
        . 'summary.json traz a duração e a correlação de cada trecho. A concordância local precisa ser avaliada juntamente com o restante da mensagem.';
    $md[] = '';
    $md[] = '## Desempenho';
    $md[] = '';
    $md[] = 'CPU de processo por getrusage, incluindo o laço PHP. P95 e P99 medem cada push por relógio monotônico. '
        . 'As sessões processam frames sequenciais em um único worker e reiniciam após eventos. '
        . 'O benchmark verifica janelas FFT efetivas e consultas ao índice. real usa recortes das candidatas dev e real_full usa as gravações completas. '
        . 'A matriz sintética usa trajetórias distintas. O número de assinaturas reais mede capturas, com prioridade a grupos textuais diversos.';
    $md[] = '';
    $md[] = '| Entrada | Banco | Sessões | CPU média µs | P95 µs | P99 µs | Saturações |';
    $md[] = '|---|---:|---:|---:|---:|---:|---:|';
    foreach (readRows("$out/benchmark.jsonl") as $b) {
        if (isset($b['status'])) {
            $md[] = "| {$b['kind']} | {$b['signatures']} | NOT_RUN | disponíveis {$b['available_informative_dev_captures']} | — | — | — |";
        } else {
            $md[] = sprintf('| %s | %d | %d | %.3f | %.3f | %.3f | %d |', $b['kind'], $b['signatures'],
                $b['sessions'], $b['cpu_mean_us'], $b['push_p95_us'], $b['push_p99_us'], $b['work_limit_hits']);
        }
    }
    $md[] = '';
    $md[] = 'A memória do detector é o sizeof do estado nativo residente. O wrapper Zend, índice compartilhado e temporários da pilha são separados. '
        . 'O strace cobriu o intervalo de push marcado no worker. O GDB contou entradas nos alocadores Zend durante consultas sem evento. '
        . 'hot-path.log registra os limites da sonda, contadores e processamento efetivo. Os resultados de CPU dependem do compilador, hardware e carga.';
    $md[] = '';
    $runtime = $s['runtime'];
    $md[] = "PHP {$runtime['php']}, CFLAGS `{$runtime['cflags']}`, CPU {$runtime['cpu']}, "
        . "afinidade lógica `{$runtime['cpu_affinity']}`. "
        . 'benchmark-portable.jsonl preserva a medição anterior à otimização do índice.';
    $md[] = '';
    $md[] = '## Robustez';
    $md[] = '';
    $md[] = '| Condição | Acertos brutos / avaliados | Família errada | Saturações |';
    $md[] = '|---|---:|---:|---:|';
    foreach ($s['robustness'] as $condition => $v) {
        $skipped = empty($v['not_run']) ? '' : " (NOT_RUN: {$v['not_run']})";
        $md[] = "| $condition | {$v['correct']}/{$v['n']}$skipped | {$v['wrong']} | {$v['work_limit_hits']} |";
    }
    $md[] = '';
    $md[] = 'A perda substitui um frame a cada 17 por silêncio. Os ganhos saturam em PCM16. O deslocamento acrescenta 0–19 ms de silêncio. '
        . 'A transição artificial marca atendimento na metade da gravação e impõe o limite de 10 s a partir desse ponto. '
        . 'PCMA, PCMU e Opus usam FFmpeg local. G.729 usa libbcg729 sem VAD. As variantes compartilham a gravação de origem.';
    $md[] = '';
    $md[] = '## Critérios e reprodução';
    $md[] = '';
    $md[] = '| Critério | Estado | Medição |';
    $md[] = '|---|---|---|';
    foreach ($checks as $name => $c) {
        $md[] = "| $name | {$c['status']} | `" . json_encode($c['value'], JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE) . '` |';
    }
    $md[] = '';
    $md[] = 'O manifesto de referências contém os hashes de origem e dos recortes. O SHA-256 do PSDB congelado é `'
        . $s['freeze']['bank_sha256'] . '`. O build local, os pré-requisitos e o comando do validador estão em bench/acoustic-fingerprint/README.md. '
        . 'Os logs dos sanitizadores cobrem o núcleo C, o leitor PSDB, fuzzing determinístico e replay dos 532 PCM, comparando ID e instante de confirmação. A suíte PHPT cobre a integração Zend.';
    $md[] = '';
    $md[] = 'Para uma nova avaliação independente, obter tentativas T05 com formas de onda distintas das referências e reservar o conjunto antes de novo ajuste. '
        . 'Revisar as correspondências entre grupos divergentes por escuta e comparar a evolução após o prefixo compartilhado. '
        . 'Uma avaliação posterior pode testar confirmação adicional quando famílias ainda compartilham a abertura. '
        . 'A aplicação como AMD requer uma amostra representativa de humanos, outras mensagens e condições de telefonia.';
    file_put_contents("$out/REPORT.md", implode("\n", $md) . "\n");
}

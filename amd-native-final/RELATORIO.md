# Integração do AMD nativo congelado

**Perfil `53762aede5c8`, ABI C v1, Linux x86-64 com AVX2 e FMA.** Na avaliação retrospectiva dos cinco canais sem perda injetada, detectou 132–134 de 136 caixas comuns e 31 de 34 triagens por canal, com zero decisões `MACHINE` nas 130 referências humanas. A biblioteca é C++ nativa, com interface C e pesos locais. A classificação em operação depende de preservar a ordem e a sinalização das perdas do áudio recebido.

## Contrato da integração

- Carregue um modelo compartilhado fora do caminho de áudio com `amd_model_create`. Passe a raiz dos recursos em `lab_root` e o prefixo `model/model.ort` em `model_file`, resolvidos a partir do pacote. A versão nativa lê os três arquivos `model.ort.*.bin` e os recursos fonéticos. O prefixo pode não corresponder a um arquivo. Passe `NULL` como `runtime_file`. A inicialização prepara os pesos e verifica AVX2 e FMA. Sessões e lotes retêm o modelo compartilhado; o destruidor do handle do modelo libera a sua própria referência. Mantenha o handle enquanto ainda for criar sessões ou lotes.
- Crie uma sessão por chamada. Reserve um único produtor por sessão para `submit`, `submit_tagged`, `finish` e `discontinuity`. Essas operações podem coexistir com um único trabalhador que consome a sessão. O produtor entrega PCM assinado de 16 bits, mono a 8 kHz, em blocos de 160 amostras e em ordem. A ABI copia o bloco antes de retornar. O chamador decodifica o codec, reordena os pacotes, decide sobre perdas e mantém o relógio. Cada sessão tem uma fila de ingressão de oito blocos e janela de 80.000 amostras, equivalentes a 10 s.
- O trabalhador usa `amd_session_work` em modo escalar ou `amd_batch_tick` em lote, sem combinar os dois na mesma sessão durante o processamento. O lote tem dono exclusivo, capacidade de 1–32 e aceita sessões distintas que retêm o mesmo modelo. Cada chamada consome até um bloco por sessão. O orçamento fonético é partilhado no mesmo ciclo e devolve o saldo ao chamador. A passagem de `NULL` libera oito créditos por chamada escalar ou oito para o lote inteiro. O progresso de uma chamada depende de reservar ciclos de trabalho e créditos suficientes.
- Em fim de entrada, chame `amd_session_finish` no produtor, com zero amostras ou um resto de 1–159. O trabalhador drena o áudio admitido até `snapshot.complete`. Uma submissão com `AMD_DONE` pode indicar que o horizonte já foi admitido antes da publicação da decisão, portanto continue consultando o estado e drenando se necessário. Pare de submeter ao concluir. O chamador sincroniza todo acesso, incluindo leitores de snapshot, antes de resetar ou destruir. Faça criação, reset, destruição e preparação de lote fora da rotina de recebimento.
- Use `amd_session_snapshot` de qualquer thread enquanto a sessão estiver viva. Classe, motivo, amostra de decisão e conclusão vêm do mesmo veredito atômico. Os demais contadores são observações concorrentes. Converta `decision_samples` em milissegundos dividindo por 8. `AMD_OK` indica aceitação ou progresso, `AMD_BUSY` indica falta de trabalho naquele ciclo e os códigos negativos indicam argumento inválido, sobrecarga ou falha de execução. Em caso de sobrecarga, descontinuidade declarada ou falha interna, uma sessão pendente é preservada como `HUMAN` com motivo específico. Uma decisão publicada é terminal.
- Trate `PENDING=0` e `HUMAN=1` como chamada elegível para atendimento. `MACHINE=2` é evidência positiva de expressão automatizada ou de tom terminal qualificado. `HUMAN` com motivo `WINDOW_END` indica ausência de confirmação até o limite ou o fim do áudio. Duração de fala, silêncio e ruído por si sós não publicam `MACHINE` neste perfil.

| Campo | Valores da ABI v1 |
|---|---|
| Status | `OK=0`, `BUSY=1`, `DONE=2`, `INVALID=-1`, `OVERLOAD=-2`, `RUNTIME=-3` |
| Motivo | `NONE=0`, `LONG_SPEECH=1`, `EXPRESSION=2`, `PERIODIC_TONE=3`, `WINDOW_END=4`, `DISCONTINUITY=5`, `OVERLOAD=6`, `RUNTIME=7` |

`LONG_SPEECH` permanece definido na ABI, mas está desativado como motivo de emissão no perfil congelado.

### Perda e arquivos de teste

Quando qualquer parte de um bloco de 20 ms tiver sido sintetizada para substituir áudio ausente, envie o bloco inteiro com `amd_session_submit_tagged(..., AMD_PCM_SUBSTITUTED)`. A flag preserva o relógio do bloco e invalida evidência afetada nas rotas que dependem de continuidade. Em uma lacuna sem bloco válido ou substituto, use `amd_session_discontinuity` e preserve a elegibilidade para atendimento. Descartar uma lacuna e juntar os vizinhos, ou enviar PCM de PLC sem marcação, muda a evidência que o detector recebe.

As CLIs leem WAV RIFF PCM16 little-endian, mono a 8 kHz. A variante `amd-wav-plc` exige, por WAV, um arquivo `<nome>.wav.plc` com índices de blocos de 20 ms a partir de zero, um por linha. O mapa vazio corresponde a entrada sem substituições conhecidas. A saída CSV traz classe, motivo, amostra da decisão, blocos consumidos, rejeições e status. O exemplo C usa PCM16 little-endian bruto em stdin. [Verificações da ABI e dos binários](evidence/verification.json)

A partir da raiz, use `bin/amd-wav . model/model.ort - --batch /caminho/arquivo.wav` ou a mesma chamada com `bin/amd-wav-plc` para validar os mapas de perda. `./build.sh DIRETORIO_NOVO` recompila as fontes congeladas no contêiner local sem rede. `./verify.sh` confere a entrega e aceita opcionalmente o caminho da recompilação. [Build aprovado](evidence/approved-build.json)

## Evidência operacional

| Canal sem perda injetada | Caixas comuns antes → depois | Caixas até 5 s | Triagens antes → depois | Triagens até 5 s | Referências humanas marcadas |
|---|---:|---:|---:|---:|---:|
| PCM | 54 → 134/136 | 122/136 | 20 → 31/34 | 29/34 | 0/130 |
| PCMA | 54 → 134/136 | 122/136 | 20 → 31/34 | 29/34 | 0/130 |
| PCMU | 54 → 134/136 | 123/136 | 21 → 31/34 | 29/34 | 0/130 |
| G.729 | 44 → 132/136 | 117/136 | 20 → 31/34 | 29/34 | 0/130 |
| Opus | 47 → 132/136 | 121/136 | 20 → 31/34 | 29/34 | 0/130 |

Os denominadores são os rótulos congelados. A comparação com `bfe28b088f47` usou 2.061 WAVs por canal, incluindo 936 originais dos lotes. Foram preservadas as detecções anteriores e as referências protegidas R015, N066 e X002. Os 130 humanos correspondem a 124 grupos. Uma família postal de uma origem e um componente de 26 triagens cadastradas contribuem para a cobertura. Os cinco canais recodificam os mesmos originais, e o resultado é retrospectivo. R190 continua no denominador postal congelado, embora a auditoria auxiliar indique aviso de operadora. R667 segue sem confirmação. [Matriz por canal](evidence/results.json)

A publicação por expressão usa apenas o prefixo já recebido. Cinco provas de recorte em PCM verificaram que o último bloco necessário mudou o veredito de preservação por fim de entrada para `MACHINE` por expressão. O tom terminal estreito requer uma janela causal de 200 ms após fala e reinicia a série em bloco marcado como substituído. Os bipes iniciais N030, N031 e N038 permaneceram preservados no ensaio pós-atendimento. No WAV de acompanhamento, medido separadamente e sem rótulo de referência, o novo perfil emitiu `MACHINE` aos 2,96 s. [Provas de prefixo](evidence/verification.json) · [Recibo isolado](evidence/isolated-result.json)

No painel ampliado de 303 originais, a perda simulada com flags gerou 129/136 caixas em G.729 com rajadas e 128/136 em Opus com perda aleatória. As triagens ficaram em 20/34 e os humanos em 0/130 `MACHINE` nas duas condições. Um painel de 29 originais cobriu ainda jitter, perda nos dois codecs, ruído e ganho. Isso verifica o uso de flags nos cenários ensaiados. A sensibilidade limpa da triagem não se mantém sob as perdas testadas. [Resultados de transporte](evidence/results.json)

Em 32 sessões, com oito fases de chegada, lote de 32 e 512 créditos por ciclo, o trabalhador consumiu 0,189% e 0,196% de um núcleo por sessão nos dois braços de 14 s. Incluindo o produtor da bancada, o processo chegou a 0,204% e 0,211%. RSS máximo de 21,32 MiB e 224.960 bytes de armazenamento inline por sessão, além dos recursos preparados. O P95 entre submissão e processamento foi de até 0,30 ms, com zero pacotes acima de 20 ms. No ensaio separado concentrado em tom terminal, o trabalhador chegou a 0,207% por sessão. A meta de 0,2% foi atingida na carga mista medida. [Medições cadenciadas](evidence/results.json)

## Identidade dos artefatos e pesos

| Artefato | SHA-256 |
|---|---|
| `lib/libamd_native.a` | `1f8cfcd4d62a04807c1910336294e9d3048c31b1f352e90a3c922a8e22fbec46` |
| `bin/amd-wav` | `53762aede5c84119fda365db2d86183733da2d19ca80286de17a1eb84cdc0010` |
| `bin/amd-wav-plc` | `41f85dd1c2a6b31da69472aec5b096bd1be5f7c7ea9ed35572b14558d48622f6` |
| `model/model.ort.stft.bin` | `70eff04bcca52fd878cf8b91368b3f475e0968847a544d485973741dda953569` |
| `model/model.ort.encoder.bin` | `4f4da86d0e885f842ea42cf1f735f0d4b3212cb9588785efb0d68586d0babd09` |
| `model/model.ort.decoder.bin` | `34f70ff706e65b82623cd7a649b646667e05ab568972ea9f0f1fcc81bb56317f` |
| `reports/offline-ctc-v2/fold-0/model.txt` | `bbea198975ebd1f27176cff73ec22ce307f6aa3f4ddbf45c9aaac24b91f3444f` |
| `reports/offline-ctc-fusion/fold-0/profile-ctc.txt` | `1dc4e4b20236f79f38c1567bc3f3906e66203d78fd57c176a611131e7a408c39` |
| `reports/offline-compact/fold-0/model/cuts.txt` | `b6d94ade17012bfbda474e0461af3ec7d3077c808804e31e64aa6cfe573b6f79` |
| `reports/offline-compact/fold-0/model/kws-acoustic.txt` | `d81361103c76ae67796462b23a6b8d03601881db85ba5c9f569508156d61b77b` |
| `reports/offline-compact/fold-0/model/model.txt` | `afd5d3533feb92e9734bb910fb7280e2ab9e8019dd42655d9ff65420b8dc5987` |
| `reports/offline-compact/fold-0/model/templates-noisy.bin` | `4b5e5d87ac9377b0b5b848e24682c84e15354b9e9d1a4f88ad8e0e14e7c5b8b3` |
| `reports/offline-compact/fold-0/model/templates.bin` | `cee3ce52fb9c3102dcb8e114ac312454e158c3106452918184cc667ffae3f9f0` |
| `experiments/discriminative/open-context-v2-runs/fold-0-regression.txt` | `9a541434ac4aa749b8c79fdb0fd2cabfa695c37c904949f3b1c3542bf41f6bf2` |
| `experiments/discriminative/open-context-v2-runs/fold-0-vocabulary.txt` | `8e13e20805965a0974a2fe7ac030c3c21d4c3d187c48ae56c7feb4208701a11a` |
| `experiments/discriminative/open-hybrid-runs/fold-0-hybrid-cuts.txt` | `904c87a9e99721c67570da1b9b94896ea5fd6fe9fb991c05fead693961b77a40` |

Os bancos fonéticos operacionais incorporados à biblioteca têm vínculo no recibo de build. O manifesto do pacote cobre também os cabeçalhos, o exemplo C e as licenças. [Build aprovado](evidence/approved-build.json) · [Proveniência e hashes](evidence/source-receipts.json)

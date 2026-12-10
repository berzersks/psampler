# AMD nativo experimental

O perfil `53762aede5c8` classifica o áudio recebido após o atendimento. O build
estático de psampler usa o pacote local como fonte dos pesos, bancos fonéticos e
objeto de decisão aprovado. O PHP resultante roda em Linux x86-64 com AVX2 e FMA.

## Build estático

Quando `amd-native-final/` estiver ao lado de `buildspc.sh`, execute
`./buildspc.sh` para usar o pacote local. Você pode indicar outro pacote com
`PSAMPLER_AMD_PACKAGE` ou desativar o AMD com `PSAMPLER_AMD_PACKAGE=`.

O script usa o perfil musl padrão do SPC para gerar o PHP CLI ZTS com psampler,
Swoole e AMD embutidos. Quando `SPC_LIBC=glibc` é definido, as árvores
`source-amd-glibc` e `buildroot-amd-glibc` separam os artefatos desse build.

Para chamar o configure da árvore PHP diretamente, acrescente
`--with-psampler-amd` com o caminho absoluto do pacote.

O configure confere o manifesto SHA-256 aprovado. A etapa de integração usa
Python 3.11 ou posterior, `patch`, os compiladores C/C++ e o Binutils do build.
Ela recompila os dois leitores com os parâmetros da receita congelada. Em musl,
também compila o objeto de decisão a partir do fonte aprovado. Em glibc, usa o
`core.o` original. Os recursos verificados entram na seção somente leitura do
executável. A biblioteca final do PHP tem hash próprio.

`NativeAmdModel` carrega diretamente os pesos e bancos embutidos, sem extração.
Para levar o PHP compilado a outro host compatível, basta copiar o executável.
O pacote `amd-native-final` serve de entrada para recompilar o PHP e continua
sendo a referência independente do AMD.

## Fluxo de uma chamada

Prepare um `NativeAmdModel` por configuração de trabalhador e um
`NativeAmdSession` por chamada. Sessões e lotes retêm o modelo nativo. A
destruição de um objeto PHP de modelo libera a referência dele.

- Entregue ao `submit()` 320 bytes de PCM16LE mono a 8 kHz. Use
  `submitBuffer()` para um `PcmBuffer` com o mesmo formato e exatamente 160
  amostras. Os dois métodos copiam o bloco para a fila nativa.
- Passe `substituted: true` se qualquer amostra do bloco veio de PLC ou de
  substituição do jitter buffer. Declare uma lacuna sem substituto via
  `discontinuity()`.
- Chame `work()` para consumir até um bloco. Em processamento por lote, crie um
  `NativeAmdBatch` fora do caminho do áudio e use `tick()` com sessões
  distintas daquele modelo. Cada sessão tem um produtor e um trabalhador.
  O orçamento fonético de `tick()` vale para todas as sessões do ciclo.
- Ao terminar a entrada, `finish()` aceita zero a 159 amostras originais.
  Envie blocos de PLC completos com a flag antes de fechar. Continue o trabalho
  até `snapshot()['complete']`. `DONE` na submissão também pode indicar que a
  janela de entrada fechou antes de publicar a decisão.
- Faça `reset()` com a sessão ociosa, após sincronizar seus acessos. O estado
  `HUMAN` preserva a chamada. A integração que consome a decisão define como
  usar `MACHINE`.

```php
$model = new NativeAmdModel();
$session = new NativeAmdSession($model);

// Cada iteração representa um bloco recebido do decodificador.
$status = $session->submit($pcm16le, substituted: $usedPlc);
if ($status === NativeAmdSession::OK || $status === NativeAmdSession::DONE) {
    $session->work();
}
$snapshot = $session->snapshot();
```

`snapshot()` retorna os contadores do detector, a classe, o motivo e
`decision_samples`. Divida `decision_samples` por 8 para obter milissegundos.
Sobrecarga e descontinuidade preservam chamadas ainda sem decisão, com o motivo
correspondente. As classes aparecem apenas quando o build habilita AMD.

# AMD nativo final · 53762aede5c8

Referência congelada para a próxima etapa de integração experimental. Biblioteca estática em C++17 com ABI C v1. Linux x86-64 com AVX2 e FMA. Consulte o [contrato de integração e os resultados](RELATORIO.md) para regras de concorrência, propriedade dos recursos e sinalização de perdas.

## Recompilar e conferir

Execute a partir da raiz do pacote. Escolha um diretório novo para a saída.

```sh
sha256sum --check --strict SHA256SUMS
./build.sh /tmp/amd-rebuild-53762
./verify.sh /tmp/amd-rebuild-53762
```

A receita verifica quatro artefatos contra os hashes aprovados, incluindo a biblioteca, as duas CLIs e o exemplo C. O contêiner de referência usa a imagem local `sha256:3af540bbaae3e2326dff095e87e77cdc6d5d9bf3011822d48230a90427ce1c1a`, GCC Debian 12.2.0-14+deb12u1, Binutils 2.40 e glibc 2.36. O comando monta somente esta pasta em leitura e o diretório de saída, com rede desligada. Em uma instalação equivalente do toolchain com Python 3.11 ou posterior, `./build.sh --host DIRETORIO_NOVO` usa o mesmo recipe e confere os mesmos hashes.

`./verify.sh` executa as duas provas existentes da ABI C. `--smoke-wav WAV_X012_EXISTENTE` repete a prova positiva já registrada, com verificação prévia do SHA-256 do WAV. A prova inclui o exemplo C, o replay em lote e as exigências do mapa PLC. O [recibo](evidence/verification.json) reúne a verificação de entrega e o vínculo com a prova de prefixos registrada antes do congelamento.

## Analisar áudio local

```sh
bin/amd-wav . model/model.ort - --batch /caminho/chamada.wav
bin/amd-wav-plc . model/model.ort - --batch /caminho/chamada.wav
bin/amd-example . model/model.ort - < /caminho/chamada.pcm16le
```

Use PCM16 mono de 8 kHz. A CLI com PLC lê ao lado do WAV o arquivo `chamada.wav.plc`, que contém índices de blocos de 20 ms começando em zero. Um mapa vazio descreve uma entrada sem substituição conhecida. Na ABI C, todo bloco que contenha substituição do decodificador ou do buffer de jitter deve ser enviado com `AMD_PCM_SUBSTITUTED`.

Para ligar a biblioteca a um programa C, use a mesma ABI e a biblioteca C++ de suporte.

```sh
cc -std=c11 -Iinclude -c examples/example.c -o /tmp/amd-example.o
c++ -static-libstdc++ -static-libgcc /tmp/amd-example.o lib/libamd_native.a -pthread -o /tmp/amd-example
```

`model/model.ort` é o prefixo dos três arquivos binários Silero. Os caminhos relativos sob `reports/` e `experiments/` contêm os recursos fonéticos que o binário lê durante o carregamento. Os bancos operacionais adicionais estão incorporados nos cabeçalhos em `src/overlay/`. Mantenha essa estrutura ao mover a pasta.

## Fontes e rastreabilidade

- `src/frozen/` e `src/overlay/` formam a árvore de dependências da versão compilada. Um include do cabeçalho gerado guarda o endereço lógico usado durante a pesquisa. A receita resolve esse include para a cópia interna verificada por SHA-256 em um diretório temporário.
- O cabeçalho de encoder Silero foi reconstituído a partir da versão mais recente encontrada no laboratório, revertendo as mudanças posteriores à compilação aprovada. A prova de origem é a recompilação idêntica do objeto, da biblioteca e das CLIs. [Receita dos dois objetos](build/backend-recipe.json)
- `include/`, `lib/`, `bin/`, `examples/` e `tests/` contêm a ABI, os artefatos aprovados, o exemplo e as provas mínimas reutilizadas.
- `evidence/` registra os parâmetros congelados, os hashes de origem e os resultados condensados. Os originais da pesquisa ficam no acervo do laboratório. `licencas/` preserva os avisos aplicáveis.

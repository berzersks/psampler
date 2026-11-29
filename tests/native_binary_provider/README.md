# Fixture isolada da ABI binária

Módulo exclusivamente de teste, fora da lista de sources da psampler. Depois
de compilar/instalar a psampler e os headers públicos, construa esta extensão
separadamente com `--enable-psampler-binary-test` e carregue-a após psampler.
A fixture também inclui um consumidor da ABI PCM v1 em `pcm_lifecycle.inc`.

Os includes públicos são `ext/psampler/psampler_binary.h` e
`ext/psampler/psampler_native.h`; a extensão exige dependência
Zend/build de psampler. Para bibliotecas dinâmicas, psampler deve estar
carregada antes da fixture para resolver os símbolos. Em builds estáticos,
inclua a fixture como extensão separada e respeite a dependência declarada.
Não é um módulo para instalar em produção. Configuração Windows não fornecida.

## Build compartilhado para testes

Depois de [compilar a psampler](../../README.md#compilação), rode a partir da
raiz do checkout com o mesmo `phpize` e `php-config`.

```sh
PSAMPLER_ROOT="$PWD"
PHP_BIN="$(php-config --php-binary)"
FIXTURE_ROOT="$(mktemp -d)"
FIXTURE_DIR="$FIXTURE_ROOT/tests/native_binary_provider"
mkdir -p "$FIXTURE_DIR/include/ext/psampler"
cp tests/native_binary_provider/config.m4 tests/native_binary_provider/*.c \
  tests/native_binary_provider/*.inc "$FIXTURE_DIR/"
cp swoole_buffer_c_api.h "$FIXTURE_ROOT/"
cp psampler_binary.h psampler_native.h "$FIXTURE_DIR/include/ext/psampler/"

(
    cd "$FIXTURE_DIR"
    phpize
    CPPFLAGS="-I$FIXTURE_DIR/include" ./configure --enable-psampler-binary-test \
      --with-php-config="$(command -v php-config)"
    make
)

TEST_PHP_EXECUTABLE="$PHP_BIN" REPORT_EXIT_STATUS=1 \
  "$PHP_BIN" -n run-tests.php -n \
  -d extension="$PSAMPLER_ROOT/modules/psampler.so" \
  -d extension="$FIXTURE_DIR/modules/psampler_binary_test.so" \
  tests/binary_provider_read.phpt tests/pcm_buffer_native_lifecycle.phpt
```

## Contrato da fixture

`PsamplerBinaryTestBuffer` guarda uma alocação nativa contígua copiada da string
de seed recebida pelo construtor. Reconstruir o objeto permite reutilizá-lo e
mudar o modo. Não contém uma segunda implementação de ring buffer. O modo
`split` apresenta duas regiões da mesma alocação apenas para testar a ABI.
`second-only` deixa a primeira região NULL/vazia e usa somente a segunda.
`stats()` retorna contadores por objeto `[acquired, released, reading]`.

Modos inválidos `null`, `capacity`, `second-overflow`, `overflow`, `capacity-overflow` e `source`
retornam descritores deliberadamente inconsistentes para verificar a validação
antes da leitura. `failure` falha sem exceção; `busy` simula receive pendente.
`exception-success` adquire o guard e retorna SUCCESS com exceção pendente.
`empty-null` retorna regiões vazias com ponteiros NULL.
**`huge` mente sobre o tamanho da alocação e só pode ser usado com um destino
já não vazio para testar a rejeição de overflow em appendBuffer; nunca deve
ser entregue a um leitor ou copiado para um destino vazio.**

`psampler_binary_test_read(source, hook=null, outcome="success")` examina
diretamente as regiões e retorna comprimento, soma módulo 65521 e número de
regiões não vazias. Não exporta ponteiros nem cria uma string de payload.
O hook existe só no módulo de teste e reentra PHP sincronamente para verificar
guards; não deve suspender a execução. Outcomes `failure`, `exception` e
`exception-success` exercitam a limpeza após falhas.

`psampler_binary_test_pin()` cria uma origem cujo único dono é um zval C,
adquire a view e destrói esse dono dentro do callback. A leitura subsequente
testa a referência mantida pelo dispatcher; a origem deve morrer no retorno.
Rodar esse caminho posteriormente com ASan/UBSan.

`psampler_binary_test_pin_source(object &$source)` permite o mesmo teste com
um produtor real: zera o zval do último dono PHP durante o empréstimo, lê os
spans e retorna o checksum. A WeakReference deve morrer após release/unpin.
O helper não cria referências adicionais ao objeto nem strings de payload.

`psampler_binary_test_uninitialized(prototype)` aloca um objeto da classe do
protótipo registrado sem chamar o construtor, exclusivamente para testar esse
estado. Reflection proíbe esse bypass em classes internas finais com
create_object customizado; por isso essa cobertura exige a fixture C.

MINIT verifica versões/tamanhos inválidos, NULLs e registro duplicado;
também remove e registra novamente o produtor durante startup.
`psampler_binary_test_registry_locked()` verifica que registro/remoção são
recusados durante requests. MSHUTDOWN remove o produtor antes de seu código
ser descarregado.

Os PHPTs `binary_provider_{read,validation,guards}.phpt` exigem a fixture via
`--EXTENSIONS--`. Os testes de guards/lifecycle Swoole usam a ponte incorporada
na psampler e objetos reais da ABI C v1. Não há módulo adicional de produção.
Execute separadamente o cenário sem Swoole; ele usa SKIPIF quando Swoole está
carregado.

A opção alternativa `--enable-psampler-binary-test-swoole-abi` reutiliza o único
module_entry da fixture como módulo `swoole`, sem dependência de startup da
psampler e sem registrar diretamente nenhum provider. Serve exclusivamente para
testar a detecção/validação de ABI no MINIT da própria psampler. Não carregar
com Swoole real. A classe interna simulada aceita string de seed, como a fixture
normal, e não é usada como substituto dos testes UDP reais. A variável de
ambiente `PSAMPLER_SWOOLE_TEST_ABI_MODE` seleciona os contratos incompatíveis
ou `valid`. Comandos e matriz em
[swoole-bridge-validation.md](../../docs/swoole-bridge-validation.md).

`psampler.test.lifecycle` é uma operação PCM registrada apenas por esta fixture.
Os modos `success`, `failure`, `exception`, `exception-success`, `bailout` e
`oom` exercitam retorno, resultado parcial e interrupções. `inspect` verifica
getters/identidade/registro; `hook`, `hook-failure` e `hook-bailout` permitem
reentrada PHP síncrona e criação de resultados cujo destrutor será observado.

`psampler_pcm_test_catch(pcm, operation, ...args)` chama o método interno real
em um frame de teste e intercepta o bailout em C. Retorna `[capturado,
resultado_null]`; libera os argumentos desse frame e restaura o executor.
Use somente com bailouts nativos diretos ou callbacks PHP que já retornaram:
não serve para recuperar execução após saltar frames PHP arbitrários.
`psampler_test_bailout()` serve exclusivamente aos testes fatais isolados.

`psampler_binary_test_catch(source)` intercepta bailout de acquire/leitor e
retorna `[capturado, refcount_preservado]`. O modo de produtor
`acquire-bailout` interrompe antes de adquirir o guard; não deve chamar release.
Os modos normais adquirem a view e provocam bailout no leitor, exigindo release
exatamente uma vez. A responsabilidade do produtor por desfazer uma aquisição
incompleta continua sendo a mesma; o dispatcher libera sua referência à origem.

Os PHPTs `pcm_buffer_native_lifecycle`, `pcm_buffer_invoke_{bailout,fatal,
cleanup_bailout,oom}`, `binary_provider_bailout` e `byte_buffer_native_oom`
verificam guards, ownership, destruição e integridade. Execute-os com o runner
PHPT e ambas as extensões carregadas. Os testes fatais/OOM executam em seus
próprios processos e verificam cleanup em shutdown; os testes com captura em C
exigem reutilização e destruição dos objetos, além da propagação do bailout.

Validação de lifecycle em 2026-10-28: PHP 8.5 NTS com módulos compartilhados
e PHP 8.5 ZTS por relink dos objetos existentes, preservando os executáveis
originais. Valgrind com `USE_ZEND_ALLOC=0` cobre buffers, referências e os
caminhos fatais. Isso não afirma cobertura de requests ZTS concorrentes nem
da ponte Swoole futura.

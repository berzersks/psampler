# MonotonicTimerFd

Disponível a partir da psampler 0.8.0 em builds Linux com suporte a timerfd
e inteiros PHP de 64 bits. Use `class_exists('MonotonicTimerFd')` para verificar
a disponibilidade no binário carregado.

| Método | Comportamento |
| --- | --- |
| `__construct()` | Cria um timer desarmado, com descritor não bloqueante e close-on-exec. |
| `fd(): int` | Devolve o número do descritor para monitoramento pelo loop de eventos. |
| `armAbsoluteNs(int $deadlineNs): void` | Substitui o prazo atual por uma única expiração no relógio monotônico, na mesma escala de `hrtime(true)`. Um prazo positivo no passado vence imediatamente. |
| `disarm(): void` | Cancela o prazo e descarta uma expiração pendente. O descritor continua aberto. |
| `consume(): bool` | Drena uma expiração pendente e retorna `true`. Retorna `false` quando o descritor está vazio. |
| `close(): void` | Fecha o descritor. Pode ser chamado mais de uma vez. |

## Exemplo

O exemplo arma uma expiração a 10 ms e usa polling com limite de espera.
Em um loop de eventos, monitore a legibilidade de `fd()` e chame `consume()`
quando houver uma notificação.

```php
$timer = new MonotonicTimerFd();
$deadline = hrtime(true) + 10_000_000;
$limit = $deadline + 1_000_000_000;

try {
    $timer->armAbsoluteNs($deadline);
    while (!$timer->consume()) {
        if (hrtime(true) >= $limit) {
            throw new RuntimeException('O timer não expirou no prazo de espera.');
        }
        usleep(1000);
    }
    echo "Prazo atingido\n";
} finally {
    $timer->close();
}
```

O objeto é o único dono do descritor. Mantenha-o vivo durante o
monitoramento e remova o watcher antes de fechar ou destruir o timer. O
destrutor também fecha o descritor. A aplicação controla a espera e deve
conferir o prazo atual se o callback puder receber uma notificação atrasada
depois de um rearme.

Um prazo não positivo ou fora do intervalo do temporizador gera `ValueError`.
Falhas de criação, configuração ou leitura retornadas pelo sistema geram
`RuntimeException`. Chamar `fd()`, `armAbsoluteNs()`, `disarm()` ou
`consume()` depois de `close()` gera `Error`. A classe é final e proíbe
clonagem, serialização, propriedades dinâmicas e reinicialização do objeto.

## Testes

Use o [runner PHPT](../README.md#testes-da-extensão) com
`tests/monotonic_timerfd.phpt` e `tests/monotonic_timerfd_lifecycle.phpt`.
O teste de ciclo de vida usa `/proc/self/fd` para verificar fechamento e
reutilização de descritores.

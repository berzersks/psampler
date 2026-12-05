--TEST--
ByteBuffer append preserves a wrapped destination when growth exceeds memory_limit
--EXTENSIONS--
psampler
--INI--
memory_limit=24M
display_errors=1
log_errors=0
fatal_error_backtraces=0
--FILE--
<?php
$size = 8 * 1024 * 1024;
$dst = new ByteBuffer($size);
$dst->append(str_repeat('k', $size));
$dst->discard(3);
$dst->append("\0z\xff");
$chunk = str_repeat('k', 64 * 1024);
$tail = str_repeat('k', strlen($chunk) - 3) . "\0z\xff";
$reserve = str_repeat('r', 256 * 1024);
$continued = false;
register_shutdown_function(function () use ($dst, $size, $chunk, $tail, &$reserve, &$continued) {
    $reserve = null;
    if ($continued || $dst->capacity() !== $size || $dst->length() !== $size) {
        throw new RuntimeException('append changed the destination after OOM');
    }
    for ($left = $size; $left > strlen($chunk); $left -= strlen($chunk)) {
        if ($dst->pop(strlen($chunk)) !== $chunk) {
            throw new RuntimeException('append changed the ring contents');
        }
    }
    if ($dst->pop(strlen($tail)) !== $tail || $dst->length() !== 0) {
        throw new RuntimeException('append changed the wrapped tail');
    }
    $dst->append('after');
    if ($dst->pop(5) !== 'after') {
        throw new RuntimeException('buffer could not be reused');
    }
    echo "ByteBuffer append OOM cleanup OK\n";
});
$dst->append('oom');
$continued = true;
?>
--EXPECTF--
Fatal error: Allowed memory size of %d bytes exhausted %s
ByteBuffer append OOM cleanup OK

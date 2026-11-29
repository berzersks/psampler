--TEST--
Experimental native RTP hydration owns bytes and releases views before property hooks
--EXTENSIONS--
psampler
--FILE--
<?php
function check($ok) { if (!$ok) throw new RuntimeException('check failed'); }
$b = new ByteBuffer(64);
$bytes = pack('CCnNN', 0x91, 0x88, 65535, 0xffffffff, 0x87654321)
    . 'csrc' . pack('nn', 0xbede, 1) . 'data' . "a\0b";
$b->append($bytes);
$t = new stdClass;
$header = psampler_rtp_parse($b, strlen($bytes), $t);
check(strlen($header) === 24 && $t->payloadRaw === "a\0b" && $t->timestamp === 0xffffffff);
$b->clear();
check($header . $t->payloadRaw === $bytes);
$b->append($bytes);
// Property handlers run only after release and can safely mutate the source.
$t = new class($b) {
    function __construct(private $buffer) {}
    function __set($name, $value) { $this->buffer->clear(); throw new RuntimeException('hook'); }
};
try { psampler_rtp_parse($b, strlen($bytes), $t); } catch (RuntimeException $e) { check($e->getMessage() === 'hook'); }
$b->append($bytes);
try { psampler_rtp_parse($b, 10000, new stdClass); } catch (ValueError) {}
$b->clear();
check($b->length() === 0);
echo "ownership, bounds and target exception release OK\n";
?>
--EXPECT--
ownership, bounds and target exception release OK

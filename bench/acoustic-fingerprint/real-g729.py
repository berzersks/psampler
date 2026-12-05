"""Local G.729A round-trip (10 ms, Annex B disabled), writing PCM to stdout."""
import ctypes as c
import ctypes.util
import sys
import wave

lib = c.CDLL(ctypes.util.find_library("bcg729") or "libbcg729.so.0")
p, u8, i16 = c.c_void_p, c.c_uint8, c.c_int16
lib.initBcg729EncoderChannel.argtypes = [u8]
lib.initBcg729DecoderChannel.argtypes = []
lib.initBcg729EncoderChannel.restype = lib.initBcg729DecoderChannel.restype = p
lib.bcg729Encoder.argtypes = [p, c.POINTER(i16), c.POINTER(u8), c.POINTER(u8)]
lib.bcg729Decoder.argtypes = [p, c.POINTER(u8), u8, u8, u8, u8, c.POINTER(i16)]
lib.bcg729Encoder.restype = lib.bcg729Decoder.restype = None
lib.closeBcg729EncoderChannel.argtypes = lib.closeBcg729DecoderChannel.argtypes = [p]
lib.closeBcg729EncoderChannel.restype = lib.closeBcg729DecoderChannel.restype = None
enc, dec = lib.initBcg729EncoderChannel(0), lib.initBcg729DecoderChannel()
if not enc or not dec:
    raise MemoryError("bcg729 channel")
try:
    with wave.open(sys.argv[1], "rb") as wav:
        while frame := wav.readframes(80):
            block = (i16 * 80).from_buffer_copy(frame.ljust(160, b"\0"))
            bits, size = (u8 * 10)(), u8()
            lib.bcg729Encoder(enc, block, bits, c.byref(size))
            if size.value != 10:
                raise ValueError("unexpected G.729 packet")
            lib.bcg729Decoder(dec, bits, size, 0, 0, 0, block)
            sys.stdout.buffer.write(bytes(block)[:len(frame)])
finally:
    lib.closeBcg729EncoderChannel(p(enc))
    lib.closeBcg729DecoderChannel(p(dec))

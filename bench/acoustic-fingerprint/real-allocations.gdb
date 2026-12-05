set pagination off
set breakpoint pending on
set debuginfod enabled off
starti
python
import re, subprocess
exe = gdb.current_progspace().filename
symbols = subprocess.check_output(["nm", "-D", "--defined-only", exe], text=True)
alloc = [line.split()[-1] for line in symbols.splitlines()
         if re.match(r"^(_e(malloc|calloc|realloc)|_safe_e(malloc|realloc)|__zend_malloc|zend_mm_(alloc|realloc)|_zend_mm_(alloc|realloc))", line.split()[-1])]
if len(alloc) < 5:
    raise RuntimeError("Zend allocator symbols unavailable")
counter = [0]
class Count(gdb.Breakpoint):
    def stop(self):
        counter[0] += 1
        return False
class Begin(gdb.Breakpoint):
    def stop(self):
        for name in alloc:
            Count(name, internal=True)
        return True
Begin("zim_AcousticFingerprintDetector_push", internal=True)
end
continue
python
# The first push is entered. Disable its breakpoint for the remaining frames.
for bp in gdb.breakpoints():
    if isinstance(bp, Begin):
        bp.enabled = False
end
tbreak fp_detector_metrics
continue
python
if gdb.selected_frame().name() != 'fp_detector_metrics':
    raise RuntimeError("no end marker")
print("FP_ZEND_ALLOCATIONS=%d" % counter[0])
for bp in gdb.breakpoints():
    bp.enabled = False
end
continue

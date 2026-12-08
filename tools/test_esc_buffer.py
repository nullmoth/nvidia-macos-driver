"""sEsc never returns uninitialised kernel heap and refuses a short read.

The escape handler allocated a buffer, read the caller's structure into it without checking how much arrived, and wrote
the whole buffer back. A descriptor that delivered fewer bytes than its length left the rest of the heap block in the
reply. The function is cut out of the kext source and compiled here against a fake descriptor and an allocator that
fills every block with a canary byte."""
import os, re, subprocess, tempfile, unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int IOReturn; typedef uint64_t IOByteCount;
enum { kIOReturnSuccess = 0, kIOReturnNotAttached = 1, kIOReturnBadArgument = 2, kIOReturnNoMemory = 3,
       kIOReturnVMError = 4, kIOReturnUnderrun = 5 };
static void *kern_os_malloc(size_t n) { void *p = malloc(n); if (p) memset(p, 0xCC, n); return p; }   // canary
static void kern_os_free(void *p) { free(p); }
static void nvu_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static void nvu_memset(void *d, int c, size_t n) { memset(d, c, n); }
struct OSObject {};
struct Desc { uint8_t *data; IOByteCount len, deliver;   // deliver: bytes a read/write really moves
  IOReturn prepare() { return 0; } void complete() {} IOByteCount getLength() { return len; }
  IOByteCount readBytes(IOByteCount, void *b, IOByteCount n) { IOByteCount k = n < deliver ? n : deliver; memcpy(b, data, k); return k; }
  IOByteCount writeBytes(IOByteCount, const void *b, IOByteCount n) { IOByteCount k = n < deliver ? n : deliver; memcpy(data, b, k); return k; } };
struct IOExternalMethodArguments { uint64_t scalarInput[4]; Desc *structureInputDescriptor; const void *structureInput;
  uint32_t structureInputSize; Desc *structureOutputDescriptor; void *structureOutput; uint32_t structureOutputSize; };
struct NVRMUserClient { void *fOwner; IOReturn esc(uint32_t, void *d, uint32_t n) { (void)d; (void)n; return 0; }
  static IOReturn sEsc(OSObject *target, void *reference, IOExternalMethodArguments *args); };
#define OSDynamicCast(T, p) ((T *)(p))
#define NV_ABSOLUTE_MAX_IOCTL_SIZE 16384
%s
int main(void) {
  NVRMUserClient c; c.fOwner = (void *)1;
  uint8_t in[64], out[64]; memset(in, 0x11, sizeof in);
  int bad = 0; setbuf(stdout, 0);
  { /* full read, full write: reply equals input */
    Desc di = {in, 64, 64}, dout = {out, 64, 64}; memset(out, 0, 64);
    IOExternalMethodArguments a = {{7}, &di, 0, 0, &dout, 0, 0};
    IOReturn r = NVRMUserClient::sEsc((OSObject *)&c, 0, &a);
    printf("full %%d %%02x\n", r, out[63]); }
  { /* short read: 16 of 64 bytes arrive */
    Desc di = {in, 64, 16}, dout = {out, 64, 64}; memset(out, 0, 64);
    IOExternalMethodArguments a = {{7}, &di, 0, 0, &dout, 0, 0};
    IOReturn r = NVRMUserClient::sEsc((OSObject *)&c, 0, &a);
    int canary = 0; for (int i = 0; i < 64; i++) canary += out[i] == 0xCC;
    printf("short %%d canary %%d\n", r, canary); }
  { /* output smaller than the input: nothing written past it */
    Desc di = {in, 64, 64}, dout = {out, 8, 64}; memset(out, 0, 64);
    IOExternalMethodArguments a = {{7}, &di, 0, 0, &dout, 0, 0};
    NVRMUserClient::sEsc((OSObject *)&c, 0, &a);
    printf("small-out tail %%02x\n", out[8]); }
  { /* inline structure whose declared size disagrees with the buffer: refused */
    IOExternalMethodArguments a = {{7}, 0, in, 0, 0, 0, 0}; a.structureInputSize = 0;
    printf("inline-zero %%d\n", NVRMUserClient::sEsc((OSObject *)&c, 0, &a)); }
  { /* the size ceiling: 16384 bytes pass, one more is refused before anything is allocated */
    static uint8_t big[16385], bo[16385];
    IOExternalMethodArguments a = {{7}, 0, big, 16384, 0, bo, 16385};
    printf("at-ceiling %%d\n", NVRMUserClient::sEsc((OSObject *)&c, 0, &a));
    IOExternalMethodArguments b = {{7}, 0, big, 16385, 0, bo, 16385};
    printf("over-ceiling %%d\n", NVRMUserClient::sEsc((OSObject *)&c, 0, &b)); }
  return bad; }
'''


def run(src_fn):
    with tempfile.TemporaryDirectory() as t:
        s, e = os.path.join(t, "h.cpp"), os.path.join(t, "h")
        open(s, "w").write(HARNESS % src_fn)
        subprocess.run(["xcrun", "clang++", "-w", "-std=c++17", "-o", e, s], check=True)
        return subprocess.run([e], capture_output=True, text=True).stdout   # the old handler may crash on the last arm


def sesc(src):
    i = src.index("IOReturn NVRMUserClient::sEsc(")
    # The function ends at its first closing brace in column 0 (the fork keeps the surface helpers before esc()).
    return src[i:src.index("\n}\n", i) + 3]


class EscBuffer(unittest.TestCase):
    def test_short_read_leaks_nothing(self):
        out = run(sesc(open(os.path.join(ROOT, "kexts/NVRM/NVRM.cpp")).read()))
        self.assertIn("full 0 11", out)
        self.assertRegex(out, r"short 5 canary 0")        # underrun reported, no heap byte in the reply
        self.assertIn("small-out tail 00", out)            # nothing written past the caller's output length
        self.assertIn("inline-zero 2", out)                # bad size refused
        self.assertIn("at-ceiling 0", out)                 # NVIDIA's own 16 KiB ceiling still passes
        self.assertIn("over-ceiling 2", out)               # one byte over is refused

    def test_mutant_with_the_old_ceiling_fails(self):
        fn = sesc(open(os.path.join(ROOT, "kexts/NVRM/NVRM.cpp")).read())
        self.assertEqual(fn.count("size > NV_ABSOLUTE_MAX_IOCTL_SIZE"), 1)
        out = run(fn.replace("size > NV_ABSOLUTE_MAX_IOCTL_SIZE", "size > (1u << 20)"))
        self.assertIn("over-ceiling 0", out)                # 1 MiB ceiling lets it through: the arm detects it

    def test_negative_control_the_old_handler_leaks(self):
        old = """IOReturn NVRMUserClient::sEsc(OSObject *target, void *reference, IOExternalMethodArguments *args)
{
    NVRMUserClient *me = OSDynamicCast(NVRMUserClient, target);
    if (!me || !me->fOwner) return kIOReturnNotAttached;
    uint32_t size = args->structureInputDescriptor ? (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
    void *buf = kern_os_malloc(size);
    args->structureInputDescriptor->prepare();
    args->structureInputDescriptor->readBytes(0, buf, size);
    args->structureInputDescriptor->complete();
    args->structureOutputDescriptor->prepare();
    args->structureOutputDescriptor->writeBytes(0, buf, size);
    kern_os_free(buf); return 0;
}
"""
        self.assertRegex(run(old), r"short 0 canary [1-9]")


if __name__ == "__main__":
    unittest.main()

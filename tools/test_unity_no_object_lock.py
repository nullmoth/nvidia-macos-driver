#!/usr/bin/env python3
"""#150 (Unity 6 hanging on its first frame): an app may hold @synchronized(commandBuffer) or @synchronized(queue) around
-waitUntilCompleted, and the execution queue that completes the buffer must never take either lock or both wait forever. Fix
f761b3c4 (1.14.5): capacity release is an atomic flag; the queue's lazy setup locks the class. It had no host test.

Host test on plugin/NVMTLObjects.m: nvmtlReleaseCapacity takes no lock and exchanges the flag atomically, and the lazy capacity setup
locks the class. The control rebuilds the pre-fix text (@synchronized(self) around the release, @synchronized(self) around the lazy
setup) and the same detector must reject it. The behavioural oracle (lock, commit, wait, 200 times: 0 of 200 before, 200 of 200
after) needs the plugin and a GPU; it is listed at the end.

usage: test_unity_no_object_lock.py [repo root]"""
import pathlib, re, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'plugin/NVMTLObjects.m').read_text()
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)

def problems(text):
    p = []
    m = re.search(r'- \(void\)nvmtlReleaseCapacity \{(.*?)\n\}', text, re.S)
    if not m: return ['nvmtlReleaseCapacity not found']
    body = m.group(1)
    if '@synchronized' in body: p.append('release takes an object lock')
    if '__atomic_exchange_n(&_capacityHeld' not in body: p.append('release is not an atomic exchange')
    for line in text.splitlines():
        if '_capacity = dispatch_semaphore_create' in line and not re.search(r'@synchronized \(\[NVMTLCommandQueue class\]\)', line):
            p.append('lazy capacity setup is not under the class lock')
    return p

arm('the capacity release takes no lock and exchanges the flag atomically; the lazy setup locks the class', not problems(src), '; '.join(problems(src)))
old = src.replace('if (__atomic_exchange_n(&_capacityHeld, NO, __ATOMIC_ACQ_REL)) dispatch_semaphore_signal(_queue->_capacity);',
                  '@synchronized (self) {\n        if (_capacityHeld) { _capacityHeld = NO; dispatch_semaphore_signal(_queue->_capacity); }\n    }')
old = old.replace('@synchronized ([NVMTLCommandQueue class]) { if (!_capacity)', '@synchronized (self) { if (!_capacity)')
arm('control: the pre-fix text is rejected for both reasons', len(problems(old)) >= 2 and old != src, str(problems(old)))
arm('nothing in the capacity path locks the command buffer or the queue object', 'synchronized (_queue)' not in src.split('nvmtlReleaseCapacity')[1][:400])
print('NOT PROVEN offline: that Unity 6 no longer hangs (the lock, commit, wait x200 oracle needs the plugin on a GPU).')
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)

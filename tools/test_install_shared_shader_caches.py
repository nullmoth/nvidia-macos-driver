#!/usr/bin/env python3
"""The installer creates the shared shader caches owned by WindowServer, after the recursive go-w chmod, and keeps their entries (issue 503).

An empty /Library/GPUBundles/nvmtl/aircache after hours of use meant NVMTL_AIRCACHE_DIR never resolved, so every process
compiled into a private cache and the Displays panel waited on translation. The release installer is checked as text: the
two directories are stashed before the bundle swap, created, restored, and the owner and mode come AFTER the recursive chmod; a stash writable by others is not restored. Controls: each
missing step must fail the same check. Whether the Displays panel is fast again needs a
display on real hardware."""
import pathlib
import re
root = pathlib.Path(__file__).resolve().parents[1]

def ok(t):
    try:
        stash = t.index('mv "$GB/nvmtl/$c" "$T/keep-$c"')
        # the fork's recursive chmod also covers its native GLD and NVIDIAShared bundles on the same line
        recursive = re.search(r'chmod -R go-w,a\+rX [^\n]*"\$GB/NVMTLDriver\.bundle"[^\n]*"\$GB/nvmtl"', t).start()
        mk = t.index('mkdir -p "$GB/nvmtl/aircache" "$GB/nvmtl/spvcache"')
        restore = t.index('mv "$T/keep-$c" "$GB/nvmtl/$c"')
        own = t.index('chown -R _windowserver:wheel "$GB/nvmtl/aircache" "$GB/nvmtl/spvcache"')
        mode = t.index('chmod 0755 "$GB/nvmtl/aircache" "$GB/nvmtl/spvcache"')
    except (ValueError, AttributeError):
        return False
    # a stashed cache with entries writable by others is dropped, not restored (a shared cache must not be poisonable)
    return stash < recursive < mk < restore < own < mode and '-perm -o+w -o -perm -g+w' in t

for rel in ('package/install.sh',):
    t = (root / rel).read_text()
    assert ok(t), rel + ': the shared shader caches are not created and restored in order (#503)'
    assert not ok(t.replace('mkdir -p "$GB/nvmtl/aircache" "$GB/nvmtl/spvcache"', 'true')), 'control: no mkdir must fail'
    assert not ok(t.replace('-perm -o+w -o -perm -g+w', '')), 'control: restoring a world-writable cache must fail'
    assert not ok(t.replace('chmod 0755 "$GB/nvmtl/aircache" "$GB/nvmtl/spvcache"', 'true')), 'control: no final mode must fail'
print('PASS: the installer stashes, create, restore and open the shared shader caches after the recursive chmod')

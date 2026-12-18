#!/usr/bin/env python3
"""relocate.py FILE...: test copies only. Rewrites every b"/Library/GPUBundles/" to b"/tmp/bdw/GPUBundles/" (same
length, so no offset moves) so the set can be dlopen'ed from a scratch folder without installing it. Prints the count
per file."""
import sys
OLD, NEW = b"/Library/GPUBundles/", b"/tmp/bdw/GPUBundles/"
assert len(OLD) == len(NEW)
for f in sys.argv[1:]:
    d = open(f, 'rb').read()
    n = d.count(OLD)
    if n:
        open(f, 'wb').write(d.replace(OLD, NEW))
    print(f"{n:5d} {f}")

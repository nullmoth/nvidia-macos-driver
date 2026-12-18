#!/usr/bin/env python3
"""Execute the production constructor and verify default policy and explicit overrides."""
import os
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'plugin/NVMTLDevice.m').read_text()
# The constructor calls the bundle check defined just above it, so they are lifted together. The test binary is a
# plain tool outside any app and loads no ANGLE, so the six cases below are the default-off path.
start = source.index('static bool nvmtl_dir_has_name_ending(const char *dir, const char *ending)')
end = source.index('// Another GPU that offers Metal', start)   # the ANGLE rule ends where the hybrid GPU choice begins
constructor = source[start:end]
with tempfile.TemporaryDirectory() as directory:
    file = pathlib.Path(directory) / 'policy.c'
    exe = pathlib.Path(directory) / 'policy'
    file.write_text('#include <dirent.h>\n#include <libproc.h>\n#include <limits.h>\n#include <mach-o/dyld.h>\n#include <stdbool.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <syslog.h>\n#include <unistd.h>\n' + constructor + '\nint main(void) { const char *v = getenv("ANGLE_FEATURE_OVERRIDES_DISABLED"); puts(v ? v : "<unset>"); return 0; }\n')
    subprocess.run(['cc', str(file), '-o', str(exe)], check=True)
    cases = [(None, None, '<unset>'), ('0', None, '<unset>'), ('0', 'otherRule', 'otherRule'),
             (None, 'otherRule', 'otherRule'), ('1', None, 'disableMetalOnNvidia'),
             ('1', 'otherRule:disableMetalOnNvidia', 'otherRule:disableMetalOnNvidia')]
    for opt, override, expected in cases:
        env = dict(os.environ)
        for key, value in [('NVMTL_ANGLE_METAL', opt), ('ANGLE_FEATURE_OVERRIDES_DISABLED', override)]:
            env.pop(key, None)
            if value is not None:
                env[key] = value
        actual = subprocess.check_output([str(exe)], env=env, text=True).strip()
        assert actual == expected, (opt, override, actual, expected)
print('ANGLE policy: off by default, on with NVMTL_ANGLE_METAL=1, existing overrides kept, in six cases.')

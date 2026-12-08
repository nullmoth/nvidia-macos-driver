#!/usr/bin/env python3
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
text = (ROOT / 'plugin/nvmtl_vk.c').read_text()
block_start = text.index('    { const char *mc = getenv("MESA_SHADER_CACHE_DIR");')
block_end = text.index('    if (nvmtl_vk_vendor() == 0x1002)', block_start)
cache_block = text[block_start:block_end]
once_start = text.index('static void nvmtl_vk_initialize_once(void)')
once_end = text.index('\n}\n', once_start) + 3
once = text[once_start:once_end]

FIXTURE = r'''
#include <limits.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#define nvlog(...) ((void)0)
static bool g_exported_cache_dir;
static const char *seen_during_init;
static int nvmtl_vk_initialize(void)
{
@@BLOCK@@
    const char *now = getenv("MESA_SHADER_CACHE_DIR");
    seen_during_init = now ? strdup(now) : NULL;
    return 0;
}
@@ONCE@@
int main(int argc, char **argv)
{
    nvmtl_vk_initialize_once();
    printf("init=%s\n", seen_during_init ? seen_during_init : "unset");
    fflush(stdout);
    pid_t pid;
    char *child[] = {"/usr/bin/printenv", "MESA_SHADER_CACHE_DIR", NULL};
    if (posix_spawn(&pid, child[0], NULL, NULL, child, environ) != 0) return 2;
    int status = 0;
    waitpid(pid, &status, 0);
    return 0;
}
'''

failures = 0


def arm(name, ok, detail=''):
    global failures
    print(('PASS ' if ok else 'FAIL ') + name + (f' ({detail})' if detail and not ok else ''))
    failures += not ok


def build_and_run(directory, once_source, env):
    source = directory / 'fixture.c'
    binary = directory / 'fixture'
    source.write_text(FIXTURE.replace('@@BLOCK@@', cache_block).replace('@@ONCE@@', once_source))
    subprocess.run(['xcrun', 'clang', '-std=c11', '-Wall', '-Werror', '-Wno-unused-function', str(source), '-o', str(binary)], check=True)
    result = subprocess.run([str(binary)], env=env, capture_output=True, text=True, check=True)
    lines = result.stdout.splitlines()
    return lines[0].removeprefix('init='), lines[1] if len(lines) > 1 else 'unset'


with tempfile.TemporaryDirectory() as d:
    d = Path(d)
    unwritable_home = d / 'home'
    unwritable_home.mkdir(mode=0o555)
    base = {k: v for k, v in os.environ.items() if k not in ('MESA_SHADER_CACHE_DIR', 'XDG_CACHE_HOME', 'NVMTL_NO_MESA_CACHE_DIR')}
    base['HOME'] = str(unwritable_home)

    during, child = build_and_run(d, once, base)
    arm('a process without a writable HOME gets a cache folder while Vulkan starts', during.endswith('nvmtl-mesa'), during)
    arm('a process it starts afterwards does not inherit that folder', child == 'unset', child)

    inherited = dict(base, MESA_SHADER_CACHE_DIR='/var/empty/nvmtl-mesa')
    during, child = build_and_run(d, once, inherited)
    arm('an unwritable inherited folder is replaced while Vulkan starts', during.endswith('nvmtl-mesa') and during != '/var/empty/nvmtl-mesa', during)
    arm('and is not passed on either', child == 'unset', child)

    user_choice = dict(base, MESA_SHADER_CACHE_DIR=str(d))
    during, child = build_and_run(d, once, user_choice)
    arm("a writable folder the user set is kept and passed on", during == str(d) and child == str(d), f'{during} / {child}')

    leaking_once = once.replace('    if (g_exported_cache_dir) unsetenv("MESA_SHADER_CACHE_DIR");\n', '')
    _, child = build_and_run(d, leaking_once, base)
    arm('control: without the unset the child inherits the folder', child.endswith('nvmtl-mesa'), child)
    unwritable_home.chmod(0o755)

raise SystemExit(1 if failures else 0)

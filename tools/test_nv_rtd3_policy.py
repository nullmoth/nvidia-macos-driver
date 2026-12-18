#!/usr/bin/env python3
"""The D3cold rules (kexts/NVRM/nv_rtd3_policy.h): off unless asked for, only when the GPU is idle with its firmware
suspended, no display lit and no client; never touched while its resource is off. Compiled and run on a table.

usage: test_nv_rtd3_policy.py [repo root]"""
import pathlib, shutil, subprocess, sys, tempfile
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0
def check(n, ok, d=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else '')); fails += 0 if ok else 1
hdr = root / 'kexts/NVRM/nv_rtd3_policy.h'
check('the policy header exists', hdr.exists())
if hdr.exists() and shutil.which('cc'):
    src = r'''#include <stdio.h>
#include "nv_rtd3_policy.h"
int main(void) {
 struct nv_rtd3 s = {1, NV_RTD3_ON, 1};
 printf("%d\n", nv_rtd3_may_power_off(&s, 1, 0, 0, 60));
 printf("%d\n", nv_rtd3_may_power_off(&s, 1, 0, 0, 59));
 printf("%d\n", nv_rtd3_may_power_off(&s, 0, 0, 0, 600));
 printf("%d\n", nv_rtd3_may_power_off(&s, 1, 1, 0, 600));
 printf("%d\n", nv_rtd3_may_power_off(&s, 1, 0, 1, 600));
 struct nv_rtd3 off = {0, NV_RTD3_ON, 1}; printf("%d\n", nv_rtd3_may_power_off(&off, 1, 0, 0, 600));
 struct nv_rtd3 nores = {1, NV_RTD3_ON, 0}; printf("%d\n", nv_rtd3_may_power_off(&nores, 1, 0, 0, 600));
 nv_rtd3_off_done(&s, 0); printf("%d\n", s.state == NV_RTD3_ON && nv_rtd3_gpu_reachable(&s));
 nv_rtd3_off_done(&s, 1); printf("%d %d\n", nv_rtd3_gpu_reachable(&s), nv_rtd3_may_power_off(&s, 1, 0, 0, 600));
 nv_rtd3_on_done(&s, 0); printf("%d\n", nv_rtd3_gpu_reachable(&s));
 nv_rtd3_on_done(&s, 1); printf("%d\n", nv_rtd3_gpu_reachable(&s));
 return 0; }
'''
    with tempfile.TemporaryDirectory() as d:
        pathlib.Path(d, 't.c').write_text(src)
        r = subprocess.run(['cc', '-I', str(hdr.parent), '-o', d + '/t', d + '/t.c'], capture_output=True, text=True)
        check('the header compiles', r.returncode == 0, r.stderr[-200:])
        if r.returncode == 0:
            o = subprocess.run([d + '/t'], capture_output=True, text=True).stdout.split('\n')
            check('idle 60 s, firmware suspended, no head, no client: may power off', o[0] == '1')
            check('59 s of idle is not enough', o[1] == '0')
            check('with the firmware not suspended it never powers off', o[2] == '0')
            check('a lit display head blocks it', o[3] == '0')
            check('an open client blocks it', o[4] == '0')
            check('without the nvrtd3 switch it never powers off', o[5] == '0')
            check('without a power resource path it never powers off', o[6] == '0')
            check('a failed _OFF leaves the GPU on and reachable', o[7] == '1')
            check('after _OFF the GPU is unreachable and cannot be powered off again', o[8] == '0 0')
            check('a failed _ON keeps the GPU marked unreachable', o[9] == '0')
            check('after _ON the GPU is reachable again', o[10] == '1')

if hdr.exists() and shutil.which('cc'):
    seq = r"""#include <stdio.h>
#include <string.h>
#include "nv_rtd3_policy.h"
static char log[256]; static int heads, clients, off_ok = 1, on_ok = 1;
static void add(const char *w) { strcat(log, w); strcat(log, " "); }
static int h(void *c) { (void)c; return heads; } static int cl(void *c) { (void)c; return clients; }
static void su(void *c) { (void)c; add("suspend"); } static void re(void *c) { (void)c; add("resume"); }
static int off(void *c) { (void)c; add("acpi_off"); return off_ok; } static int on(void *c) { (void)c; add("acpi_on"); return on_ok; }
int main(void) {
 struct nv_rtd3_ops o = { 0, h, cl, su, re, off, on };
 struct nv_rtd3 s = {1, NV_RTD3_ON, 1}; unsigned idle = 0; int r = 0;
 for (int i = 0; i < 59; i++) r |= nv_rtd3_tick(&s, &o, &idle, 1);
 printf("A %d [%s]\n", r, log);
 r = nv_rtd3_tick(&s, &o, &idle, 1); printf("B %d [%s] state %d\n", r, log, s.state);
 log[0] = 0; r = nv_rtd3_tick(&s, &o, &idle, 1); printf("C %d [%s]\n", r, log);
 clients = 1; r = nv_rtd3_tick(&s, &o, &idle, 1); printf("D %d [%s] state %d\n", r, log, s.state);
 clients = 0; log[0] = 0; for (int i = 0; i < 60; i++) nv_rtd3_tick(&s, &o, &idle, 1); printf("E [%s] state %d\n", log, s.state);
 log[0] = 0; on_ok = 0; heads = 1; r = nv_rtd3_tick(&s, &o, &idle, 1); printf("F %d [%s] state %d\n", r, log, s.state);
 on_ok = 1; log[0] = 0; r = nv_rtd3_tick(&s, &o, &idle, 1); printf("G %d [%s] state %d\n", r, log, s.state);
 heads = 0; off_ok = 0; log[0] = 0; for (int i = 0; i < 60; i++) r = nv_rtd3_tick(&s, &o, &idle, 1); printf("H %d [%s] state %d\n", r, log, s.state);
 struct nv_rtd3 d = {0, NV_RTD3_ON, 1}; unsigned i2 = 0; log[0] = 0; for (int i = 0; i < 600; i++) nv_rtd3_tick(&d, &o, &i2, 1); printf("I [%s]\n", log);
 return 0; }
"""
    with tempfile.TemporaryDirectory() as d:
        pathlib.Path(d, 's.c').write_text(seq)
        r = subprocess.run(['cc', '-I', str(hdr.parent), '-o', d + '/s', d + '/s.c'], capture_output=True, text=True)
        check('the call-sequence harness compiles', r.returncode == 0, r.stderr[-200:])
        if r.returncode == 0:
            o = {l[0]: l[2:] for l in subprocess.run([d + '/s'], capture_output=True, text=True).stdout.strip().split('\n')}
            check('59 idle seconds do nothing', o['A'] == '0 []')
            check('the 60th suspends the driver, then switches the resource off, in that order', o['B'] == '1 [suspend acpi_off ] state 1')
            check('while off and idle nothing is called', o['C'] == '0 []')
            check('a client while off switches the resource on first and resumes after it', o['D'] == '2 [acpi_on resume ] state 0')
            check('after waking, another 60 idle seconds powers off again', o['E'] == '[suspend acpi_off ] state 1')
            check('a failed _ON leaves the GPU off and does not resume it', o['F'] == '-2 [acpi_on ] state 1')
            check('the next try that works resumes', o['G'] == '2 [acpi_on resume ] state 0')
            check('a failed _OFF resumes the driver at once and keeps the GPU on', o['H'].startswith('-1') and 'suspend acpi_off resume' in o['H'] and o['H'].endswith('state 0'))
            check('with the switch off nothing is ever called', o['I'] == '[]')
# Issue #672: a client that opened the accelerator but never allocated a GPFIFO channel must not keep an idle GPU awake; one
# that did must. The mark comes from the escape the client sends (nvrm_work_mark.h); the idle test counts marked clients.
wm = hdr.parent / 'nvrm_work_mark.h'
if hdr.exists() and wm.exists() and shutil.which('cc'):
    prog = r"""#include <stdio.h>
#include <string.h>
#include "nvrm_work_mark.h"
#include "nv_rtd3_policy.h"
struct cl { const char *name; int has_work; };
static struct cl cs[8]; static int ncl;
static char log[256];
static void add(const char *w) { strcat(log, w); strcat(log, " "); }
static int h(void *c) { (void)c; return 0; }
static int all(void *c) { (void)c; return ncl; }
static int active(void *c) { (void)c; int w = 0; for (int i = 0; i < ncl; i++) w += cs[i].has_work; return nv_rtd3_clients_active(w, 0); }
/* the rejected design: a fixed list of process names that are ignored whatever they do */
static int namelist(void *c) { (void)c; int w = 0; for (int i = 0; i < ncl; i++) { const char *n = cs[i].name;
  int amb = !strcmp(n, "Dock") || !strcmp(n, "Finder") || !strcmp(n, "loginwindow") || !strcmp(n, "ControlCenter") || !strcmp(n, "SystemUIServer"); w += !amb; } return w; }
static void su(void *c) { (void)c; add("suspend"); } static void re(void *c) { (void)c; add("resume"); }
static int off(void *c) { (void)c; add("acpi_off"); return 1; } static int on(void *c) { (void)c; add("acpi_on"); return 1; }
static void open_client(const char *n) { cs[ncl].name = n; cs[ncl].has_work = 0; ncl++; }
static void esc(int idx, uint32_t cmd, uint32_t cls, uint32_t size) { uint32_t p[12] = {1, 2, 3, cls, 0, 0, 0, 0, 0, 0, 0, 0}; if (nvrm_alloc_marks_work(cmd, p, size)) cs[idx].has_work = 1; }
static int run(int (*act)(void *), int secs, struct nv_rtd3 *s, unsigned *idle) {
  struct nv_rtd3_ops o = { 0, h, all, su, re, off, on, act }; int r = 0; for (int i = 0; i < secs; i++) r = nv_rtd3_tick(s, &o, idle, 1); return r; }
int main(void) {
  uint32_t classes[] = { 0x506f, 0x906f, 0xa06f, 0xc06f, 0xc36f, 0xc56f, 0xc86f, 0xc96f, 0x0080, 0x2080, 0xc6c0, 0xcfb7, 0x006f, 0x4f6f, 0xc56e, 0x0000 };
  for (unsigned i = 0; i < sizeof classes / sizeof *classes; i++) printf("C %04x %d\n", classes[i], nvrm_class_is_gpfifo_channel(classes[i]));
  uint32_t p[4] = {1, 2, 3, 0xc56f};
  printf("M alloc-channel %d\n", nvrm_alloc_marks_work(NV_ESC_RM_ALLOC, p, 16));
  printf("M alloc-channel-big %d\n", nvrm_alloc_marks_work(NV_ESC_RM_ALLOC, p, 48));
  printf("M other-escape %d\n", nvrm_alloc_marks_work(NV_ESC_RM_ALLOC + 1, p, 16));
  printf("M short %d\n", nvrm_alloc_marks_work(NV_ESC_RM_ALLOC, p, 12));
  printf("M null %d\n", nvrm_alloc_marks_work(NV_ESC_RM_ALLOC, 0, 16));
  /* five processes that opened only: idle out and power off */
  open_client("loginwindow"); open_client("Dock"); open_client("Finder"); open_client("ControlCenter"); open_client("SystemUIServer");
  for (int i = 0; i < 5; i++) esc(i, NV_ESC_RM_ALLOC, 0x0080, 48);   /* a device object, no channel */
  struct nv_rtd3 s = {1, NV_RTD3_ON, 1, 0}; unsigned idle = 0; int r;
  log[0] = 0; r = run(active, 60, &s, &idle); printf("A %d [%s] state %d\n", r, log, s.state);
  log[0] = 0; r = run(active, 120, &s, &idle); printf("B [%s] state %d\n", log, s.state);
  /* a new opener wakes it; then Dock allocating a channel (it renders) keeps the GPU awake */
  open_client("Terminal"); log[0] = 0; r = run(active, 1, &s, &idle); printf("C %d [%s] state %d\n", r, log, s.state);
  esc(1, NV_ESC_RM_ALLOC, 0xc56f, 48);
  log[0] = 0; r = run(active, 300, &s, &idle); printf("D [%s] state %d\n", log, s.state);
  /* the same Dock under the rejected name list: it allocates a channel, the list still ignores it, the GPU powers off */
  struct nv_rtd3 s2 = {1, NV_RTD3_ON, 1, 0}; unsigned i2 = 0; ncl = 0;
  open_client("Dock"); esc(0, NV_ESC_RM_ALLOC, 0xc56f, 48);
  log[0] = 0; r = run(namelist, 60, &s2, &i2); printf("E [%s] state %d\n", log, s2.state);
  struct nv_rtd3 s3 = {1, NV_RTD3_ON, 1, 0}; unsigned i3 = 0;
  log[0] = 0; r = run(active, 300, &s3, &i3); printf("F [%s] state %d\n", log, s3.state);
  printf("G %d\n", nv_rtd3_clients_active(0, 1));   /* an unclassified opener (a family client) is counted */
  return 0; }
"""
    with tempfile.TemporaryDirectory() as d:
        pathlib.Path(d, 'w.c').write_text(prog)
        r = subprocess.run(['cc', '-I', str(hdr.parent), '-o', d + '/w', d + '/w.c'], capture_output=True, text=True)
        check('the work-mark harness compiles', r.returncode == 0, r.stderr[-300:])
        if r.returncode == 0:
            out = subprocess.run([d + '/w'], capture_output=True, text=True).stdout.strip().split('\n')
            cm = {l.split()[1]: l.split()[2] for l in out if l.startswith('C ')}
            for c in ('506f', '906f', 'a06f', 'c06f', 'c36f', 'c56f', 'c86f', 'c96f'):
                check('class 0x' + c + ' is a GPFIFO channel', cm[c] == '1')
            for c in ('0080', '2080', 'c6c0', 'cfb7', '006f', '4f6f', 'c56e', '0000'):
                check('class 0x' + c + ' is not a channel', cm[c] == '0')
            mm = {l.split()[1]: l.split()[2] for l in out if l.startswith('M ')}
            check('a channel allocation marks the client', mm['alloc-channel'] == '1' and mm['alloc-channel-big'] == '1')
            check('another escape, a short buffer or no buffer marks nothing', mm['other-escape'] == '0' and mm['short'] == '0' and mm['null'] == '0')
            o = {l[0]: l[2:] for l in out if l[:2] in ('A ', 'B ', 'C ', 'D ', 'E ', 'F ', 'G ')}
            check('five openers with no channel: 60 idle seconds suspends and powers off', o['A'].startswith('1 [suspend acpi_off ]') and o['A'].endswith('state 1'))
            check('while off they do not wake it again', o['B'] == '[] state 1')
            check('a new opener wakes it', o['C'] == '2 [acpi_on resume ] state 0')
            check('Dock allocating a channel keeps the GPU awake', o['D'] == '[] state 0')
            check('NEGATIVE: the name list would power the GPU off under that same Dock', o['E'] == '[suspend acpi_off ] state 1')
            check('the marked Dock alone keeps it on for 300 s', o['F'] == '[] state 0')
            check('an unclassified opener counts', o['G'] == '1')
print(f'{fails} failed' if fails else 'all passed'); sys.exit(1 if fails else 0)

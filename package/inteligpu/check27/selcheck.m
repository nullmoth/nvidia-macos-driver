// selcheck.m (x86_64, runs under Rosetta on macOS 27.2): loads Metal and the given images with RTLD_NOW, then for
// the first image (a Metal driver) checks that every selector in its __objc_selrefs is implemented by some loaded
// class (instance or class method). Prints NOT-IMPLEMENTED lines and a summary. A planted selector that no class
// implements must come out missing (the check's own control).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <string.h>
int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: selcheck DRIVER [more images]\n"); return 2; }
  if (!dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW)) { printf("LOAD-FAIL Metal %s\n", dlerror()); return 1; }
  int loadfail = 0;
  for (int i = 1; i < argc; i++) {
    void *h = dlopen(argv[i], RTLD_NOW);
    if (!h) { printf("LOAD-FAIL %s: %s\n", argv[i], dlerror()); loadfail++; } else printf("LOAD-OK %s\n", argv[i]);
  }
  if (loadfail) { printf("SELCHECK loadfail=%d\n", loadfail); return 1; }
  const struct mach_header_64 *mh = NULL; char real[PATH_MAX]; realpath(argv[1], real);
  for (uint32_t i = 0; i < _dyld_image_count(); i++) {
    char r2[PATH_MAX]; const char *n = _dyld_get_image_name(i);
    if (realpath(n, r2) && strcmp(r2, real) == 0) mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
  }
  if (!mh) { printf("driver image not found among loaded images\n"); return 1; }
  unsigned long sz = 0; SEL *refs = NULL;
  const char *segs[] = {"__DATA", "__DATA_CONST", "__AUTH_CONST", "__DATA_DIRTY"};
  for (int s = 0; s < 4 && !refs; s++) refs = (SEL *)getsectiondata(mh, segs[s], "__objc_selrefs", &sz);
  if (!refs) { printf("SELCHECK selectors=0 (no Objective-C in this image; loading it is the whole check)\n"); return 0; }
  unsigned long n = sz / sizeof(SEL);
  unsigned int nc = 0; Class *cls = objc_copyClassList(&nc);
  int missing = 0;
  SEL planted = sel_registerName("nullmothPlantedNoSuchSelector:withThing:");
  for (unsigned long i = 0; i <= n; i++) {
    SEL s = (i < n) ? refs[i] : planted;
    int found = 0;
    for (unsigned int c = 0; c < nc && !found; c++)
      if (class_getInstanceMethod(cls[c], s) || class_getClassMethod(cls[c], s)) found = 1;
    if (!found) { printf("NOT-IMPLEMENTED %s%s\n", sel_getName(s), i == n ? "  (planted control)" : ""); if (i < n) missing++; }
  }
  printf("SELCHECK selectors=%lu implemented=%lu missing=%d classes=%u\n", n, n - missing, missing, nc);
  return missing ? 3 : 0;
}

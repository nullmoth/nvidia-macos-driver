// kern_start.cpp - Lilu plugin entry (Lilu Library/plugin_start.cpp provides kern_start/kern_stop and the
// IOResources-matched plugin service). Boot-args: -nmvegaapu (opt in, read in LiluHooks.cpp), -nmvegaoff
// (disable), -nmvegadbg (debug log), -nmvegabeta (allow a kernel newer than Tahoe; the byte checks still
// refuse a changed KC).
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>

void nmvegaPluginStart();

static const char *bootargOff[]   {"-nmvegaoff"};
static const char *bootargDebug[] {"-nmvegadbg"};
static const char *bootargBeta[]  {"-nmvegabeta"};

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal,                 // not in safe mode / installer: Apple's GPU code must not start there
    bootargOff, arrsize(bootargOff),
    bootargDebug, arrsize(bootargDebug),
    bootargBeta, arrsize(bootargBeta),
    KernelVersion::Tahoe,                 // Darwin 25 (Lilu 1.7.2 kern_util.hpp:399); measured only on 26.7.1
    KernelVersion::Tahoe,
    []() { nmvegaPluginStart(); }
};

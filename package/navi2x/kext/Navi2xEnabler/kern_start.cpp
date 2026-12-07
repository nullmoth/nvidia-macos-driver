// kern_start.cpp - Lilu plugin entry. Boot-args: -nv2xoff (disable), -nv2xdbg (debug log), -nv2xbeta
// (allow on a kernel newer than the measured one; the byte checks in nv2x.cpp still refuse a changed KC).
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>

void nv2xInit();

static const char *bootargOff[]   {"-nv2xoff"};
static const char *bootargDebug[] {"-nv2xdbg"};
static const char *bootargBeta[]  {"-nv2xbeta"};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowSafeMode,
	bootargOff, arrsize(bootargOff),
	bootargDebug, arrsize(bootargDebug),
	bootargBeta, arrsize(bootargBeta),
	// macOS 26 = Darwin 25. The enum name below is the one Lilu uses for Darwin 25 in recent releases;
	// UNVERIFIED here (no Lilu SDK on the build machine) - adjust to the SDK actually used.
	KernelVersion::Tahoe,
	KernelVersion::Tahoe,
	[]() { nv2xInit(); }
};

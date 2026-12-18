// kern_start.cpp - Lilu plugin entry (Lilu's Library/plugin_start.cpp provides kern_start/kern_stop and the
// IOResources-matched plugin service). Opt-in boot-arg -nmrdna2igpu (read in r2i.cpp), stage with
// nmrdna2igpu-stage=1|2|3. Lilu-standard switches: -nmrdna2igpuoff (disable), -nmrdna2igpudbg (debug log),
// -nmrdna2igpubeta (allow a kernel newer than Tahoe; the byte checks still refuse a changed KC).
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>

void r2iInit();

static const char *bootargOff[]   {"-nmrdna2igpuoff"};
static const char *bootargDebug[] {"-nmrdna2igpudbg"};
static const char *bootargBeta[]  {"-nmrdna2igpubeta"};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,                 // never in safe mode / installer: Apple's GPU code must not start there
	bootargOff, arrsize(bootargOff),
	bootargDebug, arrsize(bootargDebug),
	bootargBeta, arrsize(bootargBeta),
	KernelVersion::Tahoe,                 // Darwin 25 (Lilu kern_util.hpp:399); measured only on the 26.7.1 KC
	KernelVersion::Tahoe,
	[]() { r2iInit(); }
};

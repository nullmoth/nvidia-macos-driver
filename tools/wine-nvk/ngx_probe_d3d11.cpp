// Bounded, offscreen DLSS SR smoke test through D3D11 (DXVK + DXVK-NVAPI + NVIDIA's Wine NGX pair).
// The D3D11 counterpart of ngx_probe.cpp/ngx_evaluate.cpp; not an image-quality benchmark.
// --project --evaluate runs DLSS SR; --no-shutdown skips NVSDK_NGX_D3D11_Shutdown1 before the device is released
// (with Wine 11.0-1, releasing the device after that call faults in a worker thread's exit, see README.md).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#define NGX_SNIPPET_BUILD 1
#include <nvsdk_ngx.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
using Microsoft::WRL::ComPtr;
extern "C" unsigned nvk_ngx_get_i(NVSDK_NGX_Parameter *,const char *,int *);
extern "C" void nvk_ngx_set_i(NVSDK_NGX_Parameter *,const char *,int);
extern "C" void nvk_ngx_set_ui(NVSDK_NGX_Parameter *,const char *,unsigned);
extern "C" void nvk_ngx_set_f(NVSDK_NGX_Parameter *,const char *,float);
extern "C" void nvk_ngx_set_resource11(NVSDK_NGX_Parameter *,const char *,ID3D11Resource *);
static void check(HRESULT hr,const char *where) {
    if(FAILED(hr)){char s[160];snprintf(s,sizeof s,"%s: 0x%08lx",where,(unsigned long)hr);throw std::runtime_error(s);}
}
static void ngxCheck(NVSDK_NGX_Result value,const char *where) {
    printf("DLSS_%s 0x%08x\n",where,value);
    if(value!=NVSDK_NGX_Result_Success)throw std::runtime_error(where);
}
template<class T> static T symbol(HMODULE dll,const char *name) {
    auto p=GetProcAddress(dll,name);if(!p)throw std::runtime_error(name);return reinterpret_cast<T>(p);
}
static LONG WINAPI fatal(EXCEPTION_POINTERS *exception) {
    fprintf(stderr,"PROBE EXCEPTION 0x%08lx\n",exception->ExceptionRecord->ExceptionCode);return EXCEPTION_EXECUTE_HANDLER;
}
static void NVSDK_CONV ngx_log(const char *message,NVSDK_NGX_Logging_Level,NVSDK_NGX_Feature) { printf("NGX_LOG %s\n",message); }
static float half(std::uint16_t bits) {
    const unsigned e=(bits>>10)&31,m=bits&1023;
    if(e==31)return NAN;
    const float f=e?std::ldexp(float(1024+m),int(e)-25):std::ldexp(float(m),-24);
    return bits&0x8000?-f:f;
}
static ComPtr<ID3D11Texture2D> texture(ID3D11Device *device,UINT width,UINT height,DXGI_FORMAT format,bool output=false) {
    D3D11_TEXTURE2D_DESC d{};d.Width=width;d.Height=height;d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;d.Format=format;
    d.Usage=D3D11_USAGE_DEFAULT;d.BindFlags=D3D11_BIND_SHADER_RESOURCE|(output?D3D11_BIND_UNORDERED_ACCESS:D3D11_BIND_RENDER_TARGET);
    ComPtr<ID3D11Texture2D> t;check(device->CreateTexture2D(&d,nullptr,&t),"texture allocation");return t;
}
static void finish(ID3D11Device *device,ID3D11DeviceContext *context) {
    D3D11_QUERY_DESC qd{};qd.Query=D3D11_QUERY_EVENT;ComPtr<ID3D11Query> query;check(device->CreateQuery(&qd,&query),"event query");
    context->End(query.Get());context->Flush();BOOL done=FALSE;const DWORD start=GetTickCount();
    while(context->GetData(query.Get(),&done,sizeof done,0)!=S_OK||!done){
        if(GetTickCount()-start>10000)throw std::runtime_error("DLSS GPU work timed out");Sleep(1);
    }
    check(device->GetDeviceRemovedReason(),"device health");
}
static void evaluate(HMODULE dll,ID3D11Device *device,ID3D11DeviceContext *context,NVSDK_NGX_Parameter *p) {
    constexpr UINT iw=320,ih=180,ow=640,oh=360;
    nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_Width,iw);nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_Height,ih);
    nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_OutWidth,ow);nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_OutHeight,oh);
    nvk_ngx_set_i(p,NVSDK_NGX_Parameter_PerfQualityValue,NVSDK_NGX_PerfQuality_Value_MaxPerf);
    nvk_ngx_set_i(p,NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,NVSDK_NGX_DLSS_Feature_Flags_IsHDR|NVSDK_NGX_DLSS_Feature_Flags_MVLowRes);
    nvk_ngx_set_i(p,NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects,0);
    size_t scratchBytes=0;
    ngxCheck(symbol<decltype(&NVSDK_NGX_D3D11_GetScratchBufferSize)>(dll,"NVSDK_NGX_D3D11_GetScratchBufferSize")(NVSDK_NGX_Feature_SuperSampling,p,&scratchBytes),"SCRATCH_QUERY");
    printf("DLSS_SCRATCH_BYTES %zu\n",scratchBytes);
    if(scratchBytes)throw std::runtime_error("DLSS requires application scratch storage");
    using Create=NVSDK_NGX_Result (NVSDK_CONV *)(ID3D11DeviceContext *,NVSDK_NGX_Feature,NVSDK_NGX_Parameter *,NVSDK_NGX_Handle **);
    NVSDK_NGX_Handle *feature=nullptr;
    ngxCheck(symbol<Create>(dll,"NVSDK_NGX_D3D11_CreateFeature")(context,NVSDK_NGX_Feature_SuperSampling,p,&feature),"CREATE");
    if(!feature)throw std::runtime_error("DLSS returned no feature");finish(device,context);
    auto color=texture(device,iw,ih,DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto depth=texture(device,iw,ih,DXGI_FORMAT_R32_FLOAT);
    auto motion=texture(device,iw,ih,DXGI_FORMAT_R16G16_FLOAT);
    auto exposure=texture(device,1,1,DXGI_FORMAT_R32_FLOAT);
    auto output=texture(device,ow,oh,DXGI_FORMAT_R16G16B16A16_FLOAT,true);
    ID3D11Texture2D *inputs[]={color.Get(),depth.Get(),motion.Get(),exposure.Get()};
    const float clears[4][4]={{.25f,.5f,.75f,1},{.5f,0,0,0},{0,0,0,0},{1,0,0,0}};
    const float right[]={.75f,.25f,.5f,1};
    ComPtr<ID3D11DeviceContext1> context1;check(context->QueryInterface(IID_PPV_ARGS(&context1)),"D3D11.1 context");
    for(unsigned i=0;i<4;++i) {
        ComPtr<ID3D11RenderTargetView> rtv;check(device->CreateRenderTargetView(inputs[i],nullptr,&rtv),"RTV");
        context->ClearRenderTargetView(rtv.Get(),clears[i]);
        if(i==0){D3D11_RECT rect{LONG(iw/2),0,LONG(iw),LONG(ih)};context1->ClearView(rtv.Get(),right,&rect,1);}
    }
    nvk_ngx_set_resource11(p,NVSDK_NGX_Parameter_Color,color.Get());nvk_ngx_set_resource11(p,NVSDK_NGX_Parameter_Output,output.Get());
    nvk_ngx_set_resource11(p,NVSDK_NGX_Parameter_Depth,depth.Get());nvk_ngx_set_resource11(p,NVSDK_NGX_Parameter_MotionVectors,motion.Get());
    nvk_ngx_set_resource11(p,NVSDK_NGX_Parameter_ExposureTexture,exposure.Get());
    nvk_ngx_set_f(p,NVSDK_NGX_Parameter_MV_Scale_X,1);nvk_ngx_set_f(p,NVSDK_NGX_Parameter_MV_Scale_Y,1);
    nvk_ngx_set_f(p,NVSDK_NGX_Parameter_Jitter_Offset_X,0);nvk_ngx_set_f(p,NVSDK_NGX_Parameter_Jitter_Offset_Y,0);
    nvk_ngx_set_f(p,NVSDK_NGX_Parameter_DLSS_Pre_Exposure,1);nvk_ngx_set_f(p,NVSDK_NGX_Parameter_DLSS_Exposure_Scale,1);
    nvk_ngx_set_f(p,NVSDK_NGX_Parameter_FrameTimeDeltaInMsec,16.667f);
    nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,iw);
    nvk_ngx_set_ui(p,NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,ih);
    using Evaluate=NVSDK_NGX_Result (NVSDK_CONV *)(ID3D11DeviceContext *,const NVSDK_NGX_Handle *,const NVSDK_NGX_Parameter *,void *);
    auto run=symbol<Evaluate>(dll,"NVSDK_NGX_D3D11_EvaluateFeature");
    for(unsigned frame=0;frame<3;++frame) {
        nvk_ngx_set_i(p,NVSDK_NGX_Parameter_Reset,frame==0);
        ngxCheck(run(context,feature,p,nullptr),"EVALUATE");finish(device,context);
    }
    D3D11_TEXTURE2D_DESC sd{};output->GetDesc(&sd);sd.Usage=D3D11_USAGE_STAGING;sd.BindFlags=0;sd.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;check(device->CreateTexture2D(&sd,nullptr,&staging),"readback texture");
    context->CopyResource(staging.Get(),output.Get());finish(device,context);
    D3D11_MAPPED_SUBRESOURCE mapped{};check(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"DLSS readback");
    unsigned checked=0,bad=0;
    for(UINT y=oh/4;y<3*oh/4;y+=7)for(UINT x=ow/8;x<7*ow/8;x+=7) {
        if(x>ow/2-32&&x<ow/2+32)continue;
        const auto *pixel=reinterpret_cast<const std::uint16_t *>(static_cast<const unsigned char *>(mapped.pData)+y*mapped.RowPitch+x*8);
        const float *expected=x>ow/2?right:clears[0];
        for(unsigned c=0;c<3;++c){const float value=half(pixel[c]);if(!std::isfinite(value)||fabsf(value-expected[c])>.15f)++bad;++checked;}
    }
    for(UINT x:{ow/4,3*ow/4}){
        auto pixel=reinterpret_cast<const std::uint16_t *>(static_cast<const unsigned char *>(mapped.pData)+(oh/2)*mapped.RowPitch+x*8);
        printf("DLSS_PIXEL x=%u rgb=%.4f,%.4f,%.4f\n",x,half(pixel[0]),half(pixel[1]),half(pixel[2]));
    }
    context->Unmap(staging.Get(),0);
    ngxCheck(symbol<decltype(&NVSDK_NGX_D3D11_ReleaseFeature)>(dll,"NVSDK_NGX_D3D11_ReleaseFeature")(feature),"RELEASE");
    printf("DLSS_READBACK checked=%u mismatches=%u frames=3 input=%ux%u output=%ux%u\n",checked,bad,iw,ih,ow,oh);
    if(bad||!checked)throw std::runtime_error("DLSS SR readback mismatch");puts("RESULT DLSS_D3D11_EVALUATION_PASS");
}
int main(int argc,char **argv) {
    setvbuf(stdout,nullptr,_IONBF,0);SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);SetUnhandledExceptionFilter(fatal);
    try {
        bool project=false,doEvaluate=false,noShutdown=false;
        for(int i=1;i<argc;++i){if(!strcmp(argv[i],"--project"))project=true;else if(!strcmp(argv[i],"--evaluate"))doEvaluate=true;else if(!strcmp(argv[i],"--no-shutdown"))noShutdown=true;else throw std::runtime_error("Unknown argument");}
        HMODULE nvapi=LoadLibraryW(L"nvapi64.dll");
        if(!nvapi){printf("NVAPI_LOAD_FAILED %lu\n",GetLastError());return 2;}
        auto query=symbol<void *(__cdecl *)(unsigned)>(nvapi,"nvapi_QueryInterface");
        auto initialize=reinterpret_cast<int (__cdecl *)()>(query(0x0150e828));
        if(!initialize)throw std::runtime_error("NvAPI_Initialize is missing");
        int status=initialize();printf("NVAPI_INITIALIZE %d\n",status);if(status)return 2;
        ComPtr<IDXGIFactory1> factory;check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"DXGI factory");
        ComPtr<IDXGIAdapter1> adapter;check(factory->EnumAdapters1(0,&adapter),"adapter");
        DXGI_ADAPTER_DESC1 props{};check(adapter->GetDesc1(&props),"adapter properties");
        char name[512]{};WideCharToMultiByte(CP_UTF8,0,props.Description,-1,name,sizeof name,nullptr,nullptr);
        printf("ADAPTER %s vendor=0x%x device=0x%x\n",name,props.VendorId,props.DeviceId);
        if(props.VendorId!=0x10de)throw std::runtime_error("Real NVIDIA vendor identification is required");
        const D3D_FEATURE_LEVEL levels[]={D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0};D3D_FEATURE_LEVEL level{};
        ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
        check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,levels,2,D3D11_SDK_VERSION,&device,&level,&context),"D3D11 device");
        printf("D3D11_FEATURE_LEVEL 0x%x\n",level);
        {device->AddRef();printf("DEVICE_REFS before-ngx %lu\n",device->Release());}
        HMODULE ngx=LoadLibraryW(L"nvngx.dll");
        if(!ngx){printf("NGX_LOAD_FAILED %lu\n",GetLastError());return 2;}
        for(const wchar_t *dll:{L"nvapi64.dll",L"nvngx.dll",L"_nvngx.dll",L"d3d11.dll",L"dxgi.dll"}) {
            char path[32768]{};HMODULE module=GetModuleHandleW(dll);
            if(module){GetModuleFileNameA(module,path,sizeof path);printf("LOADED %s\n",path);}
        }
        NVSDK_NGX_Result result;
        if(project) {
            // Same core entry point as the D3D12 probe: the version comes before the common info.
            using ProjectInit=NVSDK_NGX_Result (NVSDK_CONV *)(const char *,NVSDK_NGX_EngineType,const char *,const wchar_t *,ID3D11Device *,NVSDK_NGX_Version,const NVSDK_NGX_FeatureCommonInfo *);
            wchar_t directory[32768]{};GetCurrentDirectoryW(32768,directory);const wchar_t *paths[]={directory};
            NVSDK_NGX_FeatureCommonInfo common{};common.PathListInfo.Path=paths;common.PathListInfo.Length=1;
            common.LoggingInfo.LoggingCallback=ngx_log;common.LoggingInfo.MinimumLoggingLevel=NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
            result=symbol<ProjectInit>(ngx,"NVSDK_NGX_D3D11_Init_ProjectID")("8a5cd3fa-5c17-4d8d-bb4e-d2cbd8cf8fe1",NVSDK_NGX_ENGINE_TYPE_CUSTOM,"1.0",L"C:\\ngx-probe",device.Get(),NVSDK_NGX_Version_API,&common);
        } else {
            using Init=NVSDK_NGX_Result (NVSDK_CONV *)(unsigned long long,const wchar_t *,ID3D11Device *,NVSDK_NGX_Version);
            result=symbol<Init>(ngx,"NVSDK_NGX_D3D11_Init")(0,L"C:\\ngx-probe",device.Get(),NVSDK_NGX_Version_API);
        }
        auto refs=[&](const char *when){device->AddRef();printf("DEVICE_REFS %s %lu\n",when,device->Release());};refs("after-init");
        printf("NGX_D3D11_INITIALIZE 0x%08x\n",result);if(result!=NVSDK_NGX_Result_Success)return 2;
        NVSDK_NGX_Parameter *parameters=nullptr;
        result=symbol<decltype(&NVSDK_NGX_D3D11_GetCapabilityParameters)>(ngx,"NVSDK_NGX_D3D11_GetCapabilityParameters")(&parameters);
        printf("NGX_CAPABILITY_QUERY 0x%08x\n",result);if(result!=NVSDK_NGX_Result_Success||!parameters)return 2;
        int available=0,needsDriver=0;
        auto availableResult=nvk_ngx_get_i(parameters,NVSDK_NGX_Parameter_SuperSampling_Available,&available);
        auto driverResult=nvk_ngx_get_i(parameters,NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver,&needsDriver);
        printf("DLSS_AVAILABLE value=%d query=0x%08x needs_driver=%d query=0x%08x\n",available,availableResult,needsDriver,driverResult);
        int initResult=0;auto initQuery=nvk_ngx_get_i(parameters,NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult,&initResult);
        printf("NGX_PARAMETER %s value=0x%08x query=0x%08x\n",NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult,(unsigned)initResult,initQuery);
        const bool ok=availableResult==NVSDK_NGX_Result_Success&&available&&!needsDriver;
        if(doEvaluate&&ok)evaluate(ngx,device.Get(),context.Get(),parameters);
        printf("NGX_DESTROY_PARAMETERS 0x%08x\n",symbol<decltype(&NVSDK_NGX_D3D11_DestroyParameters)>(ngx,"NVSDK_NGX_D3D11_DestroyParameters")(parameters));
        if(!noShutdown)printf("NGX_SHUTDOWN 0x%08x\n",symbol<decltype(&NVSDK_NGX_D3D11_Shutdown1)>(ngx,"NVSDK_NGX_D3D11_Shutdown1")(device.Get()));
        refs("after-shutdown");context->ClearState();context->Flush();context.Reset();device.Reset();puts("PROBE_EXIT");
        return ok?0:2;
    } catch(const std::exception &error){fprintf(stderr,"PROBE FAIL: %s\n",error.what());return 1;}
}

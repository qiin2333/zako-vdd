// Optional hardware test. Run with the global-object privilege for named
// exports. Uses two real D3D11 devices, without installing a driver.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#include <winternl.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <wrl.h>
#include <array>
#include <atomic>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include "../../Common/Include/SharedMetadataChannel.h"

using namespace std;
using Microsoft::WRL::ComPtr;

namespace Microsoft { namespace IndirectDisp {
struct Direct3DDevice {
    LUID AdapterLuid{};
    ComPtr<ID3D11Device> Device;
};
}}
static void vddlog(const char*,const char* message) { cerr<<message<<endl; }
#include "gpu_export.inc"
}}
using namespace Microsoft::IndirectDisp;

static void Check(HRESULT hr, const char* step) {
    if(hr!=S_OK) {
        cerr<<step<<" failed 0x"<<hex<<hr<<endl;
        exit(1);
    }
}

int main() {
    auto producer=make_shared<Direct3DDevice>();
    Check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                            &producer->Device,nullptr,nullptr),"producer");
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    Check(producer->Device.As(&dxgi),"DXGI");
    Check(dxgi->GetAdapter(&adapter),"adapter");
    DXGI_ADAPTER_DESC info{};
    Check(adapter->GetDesc(&info),"description");
    producer->AdapterLuid=info.AdapterLuid;
    wcout<<info.Description<<endl;
    ComPtr<ID3D11Device> reader;
    ComPtr<ID3D11DeviceContext> context;
    Check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,D3D11_SDK_VERSION,
                            &reader,nullptr,&context),"reader");
    ComPtr<ID3D11Device1> reader1;
    Check(reader.As(&reader1),"D3D11.1");

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=64;
    desc.Height=32;
    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    vector<UINT> pixels(desc.Width*desc.Height,0xff123456);
    D3D11_SUBRESOURCE_DATA data{pixels.data(),desc.Width*4,0};
    ComPtr<ID3D11Texture2D> src,texture;
    ComPtr<IDXGIResource> resource;
    Check(producer->Device->CreateTexture2D(&desc,&data,&src),"source");
    Check(src.As(&resource),"resource");

    // Stay outside the driver's connector range even on a live streaming host.
    const UINT index=1000000u+GetCurrentProcessId();
    const auto suffix=to_wstring(index);
    HANDLE metadata=nullptr,ready=nullptr;
    SharedFrameExporter exporter(index,producer);
    exporter.PublishModeMetadata(desc.Width,desc.Height);
    exporter.UpdateHdrMetadata(false,600,0,300);
    exporter.PublishInitialMode();
    exporter.PushFrame(resource.Get());
    {
        metadata=OpenFileMappingW(FILE_MAP_READ,FALSE,(L"Global\\ZakoVDD_Meta_"+suffix).c_str());
        ready=OpenEventW(SYNCHRONIZE,FALSE,(L"Global\\ZakoVDD_FrameReady_"+suffix).c_str());
        Check(reader1->OpenSharedResourceByName((L"Global\\ZakoVDD_Frame_"+suffix).c_str(),
              DXGI_SHARED_RESOURCE_READ,IID_PPV_ARGS(&texture)),"named texture");
    }

    if(!ready || !metadata || WaitForSingleObject(ready,2000)!=WAIT_OBJECT_0) return 2;
    auto* view=static_cast<const SharedFrameMetadata*>(MapViewOfFile(metadata,FILE_MAP_READ,0,0,sizeof(SharedFrameMetadata)));
    if(!view || view->Magic!=0x5A564446 || view->Version!=1 || view->Width!=desc.Width ||
       view->Height!=desc.Height || view->FrameCounter!=1 || view->MaxNits!=600) return 3;
    UnmapViewOfFile(view);
    ComPtr<IDXGIKeyedMutex> key;
    Check(texture.As(&key),"keyed mutex");
    Check(key->AcquireSync(1,2000),"acquire");
    ComPtr<ID3D11Texture2D> staging;
    desc.Usage=D3D11_USAGE_STAGING;
    desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Check(reader->CreateTexture2D(&desc,nullptr,&staging),"staging");
    context->CopyResource(staging.Get(),texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    Check(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"readback");
    for(UINT y=0;y<desc.Height;++y) {
        auto row=reinterpret_cast<const UINT*>(static_cast<const BYTE*>(mapped.pData)+mapped.RowPitch*y);
        for(UINT x=0;x<desc.Width;++x)
            if(row[x]!=pixels[y*desc.Width+x]) return 5;
    }
    context->Unmap(staging.Get(),0);
    Check(key->ReleaseSync(0),"release");
    CloseHandle(metadata);
    CloseHandle(ready);
    exporter.Close();
    wcout<<L"PASS metadata, notification, keyed mutex and pixel readback"<<endl;
}

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wdf.h>
#include <iddcx.h>

#include <algorithm>		// For sort
#include <dxgi.h>		// For IDXGIAdapter, IDXGIFactory1
#include <fstream>
#include <string>
#include <vector>
#include <wrl/client.h>	// For ComPtr

using namespace std;
using namespace Microsoft::WRL;

// Structure to vector gpus
struct GPUInfo {
    wstring name;                // GPU name
    ComPtr<IDXGIAdapter> adapter;// COM pointer to the adapter
    DXGI_ADAPTER_DESC desc;      // Adapter description
};

// Sort function for GPUs by dedicated video memory
inline bool CompareGPUs(const GPUInfo& a, const GPUInfo& b) {
    return a.desc.DedicatedVideoMemory > b.desc.DedicatedVideoMemory;
}

// Get a enumerate list of available GPUs
inline vector<GPUInfo> getAvailableGPUs() {
    vector<GPUInfo> gpus; // Vector to hold all GPU's information

    ComPtr<IDXGIFactory1> factory;
    if (!SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return gpus;
    }

    // Enumerate all adapters (GPUs)
    for (UINT i = 0;; i++) {
        ComPtr<IDXGIAdapter> adapter;
        if (!SUCCEEDED(factory->EnumAdapters(i, &adapter))) {
            break;
        }

        DXGI_ADAPTER_DESC desc;

        if (!SUCCEEDED(adapter->GetDesc(&desc))) {
            continue;
        }

        // Add the adapter information to the list
        GPUInfo info{ desc.Description, adapter, desc };
        gpus.push_back(info);
    }

    return gpus;
}

class AdapterOption {
public:
    bool hasTargetAdapter{}; // True only when a configured GPU name resolved to a specific adapter
    LUID adapterLuid{};      // Resolved adapter's unique identifier (LUID)
    wstring target_name{};   // Configured GPU name, or L"default" when the OS picks the render adapter

    // Resolve the GPU name read from adapter.txt. A missing or empty file
    // leaves the render adapter to the OS.
    bool load(const wchar_t* path) {
        ifstream ifs{ path };
        string line;
        if (ifs.is_open() && getline(ifs, line) && !line.empty()) {
            return resolve(wstring(line.begin(), line.end()));
        }

        useOsDefault();
        return false;
    }

    // Resolve the friendlyname configured in vdd_settings.xml
    bool xmlprovide(const wstring& xtarg) {
        return resolve(xtarg);
    }

    // Leave the render adapter choice to the OS. This performs no DXGI
    // enumeration and apply() skips IddCxAdapterSetRenderAdapter, matching the
    // reference IddSampleDriver. The former "best GPU" fallback picked the
    // adapter with the most dedicated video memory, which on hybrid laptops is
    // the discrete GPU that is still asleep while the adapter is starting.
    void useOsDefault() {
        hasTargetAdapter = false;
        adapterLuid = LUID{};
        target_name = L"default";
    }

    // Apply the adapter settings to the specified adapter
    void apply(const IDDCX_ADAPTER& adapter) {
        if (hasTargetAdapter && IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER arg{};
            arg.PreferredRenderAdapter = adapterLuid;
            IddCxAdapterSetRenderAdapter(adapter, &arg);
        }
    }

private:
    // Find and set the adapter by its name. DXGI enumeration calls back into
    // dxgkrnl, so it runs only when the user explicitly named a GPU and never
    // as a side effect of adapter start.
    bool resolve(const wstring& adapterName) {
        auto gpus = getAvailableGPUs();

        // Iterate through all available GPUs
        for (const auto& gpu : gpus) {
            if (_wcsicmp(gpu.name.c_str(), adapterName.c_str()) == 0) {
                adapterLuid = gpu.desc.AdapterLuid; // Set the adapter LUID
                target_name = gpu.name;
                hasTargetAdapter = true; // Indicate that a target adapter is selected
                return true;
            }
        }

        useOsDefault();
        return false;
    }
};

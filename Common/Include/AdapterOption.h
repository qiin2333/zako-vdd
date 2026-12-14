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
    wstring target_name{};   // Resolved or requested GPU name. Empty for the system default.

    static AdapterOption fromSettings(const wstring& xmlName, const wstring& legacyFile) {
        AdapterOption preference;
        preference.target_name = explicitName(xmlName);
        if (preference.target_name.empty()) {
            ifstream file(legacyFile.c_str());
            string line;
            if (getline(file, line)) {
                preference.target_name = explicitName(wstring(line.begin(), line.end()));
            }
        }

        if (preference.target_name.empty()) {
            return preference;
        }
        for (const auto& gpu : getAvailableGPUs()) {
            if (_wcsicmp(gpu.name.c_str(), preference.target_name.c_str()) == 0) {
                preference.target_name = gpu.name;
                preference.adapterLuid = gpu.desc.AdapterLuid;
                preference.hasTargetAdapter = true;
                break;
            }
        }
        return preference;
    }

    // Apply the adapter settings to the specified adapter
    void apply(const IDDCX_ADAPTER& adapter) const {
        if (hasTargetAdapter && IDD_IS_FUNCTION_AVAILABLE(IddCxAdapterSetRenderAdapter)) {
            IDARG_IN_ADAPTERSETRENDERADAPTER arg{};
            arg.PreferredRenderAdapter = adapterLuid;
            IddCxAdapterSetRenderAdapter(adapter, &arg);
        }
    }

private:
    static wstring explicitName(const wstring& value) {
        const auto first = value.find_first_not_of(L" \t\r\n");
        if (first == wstring::npos) {
            return {};
        }
        const auto last = value.find_last_not_of(L" \t\r\n");
        auto name = value.substr(first, last - first + 1);
        return _wcsicmp(name.c_str(), L"default") == 0 ? wstring{} : name;
    }
};

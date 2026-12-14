#pragma once

#include <wrl/client.h> 	// For ComPtr
#include <dxgi.h>       	// For IDXGIAdapter, IDXGIFactory1
#include <fstream>
#include <string>
#include <vector>

using namespace std;
using namespace Microsoft::WRL;

// Structure to vector gpus
struct GPUInfo {
    wstring name;                // GPU name
    ComPtr<IDXGIAdapter> adapter;// COM pointer to the adapter
    DXGI_ADAPTER_DESC desc;      // Adapter description
};

// Get a enumerate list of available GPUs
vector<GPUInfo> getAvailableGPUs() {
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
    bool hasTargetAdapter{}; // Indicates if a target adapter is selected
    LUID adapterLuid{};      // Adapter's unique identifier (LUID)
    wstring target_name{};   // Target adapter name

    static AdapterOption fromSettings(const wstring& xmlName, const wstring& legacyFile) {
        AdapterOption option;
        option.target_name = explicitName(xmlName);
        if (option.target_name.empty()) {
            ifstream file(legacyFile.c_str());
            string line;
            if (getline(file, line)) {
                option.target_name = explicitName(wstring(line.begin(), line.end()));
            }
        }

        // The render adapter stays on the OS default unless a configuration
        // file names an adapter.
        if (option.target_name.empty()) {
            return option;
        }

        for (const auto& gpu : getAvailableGPUs()) {
            if (_wcsicmp(gpu.name.c_str(), option.target_name.c_str()) == 0) {
                option.adapterLuid = gpu.desc.AdapterLuid;
                option.hasTargetAdapter = true;
                break;
            }
        }
        return option;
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
        wstring name = value.substr(first, last - first + 1);
        return _wcsicmp(name.c_str(), L"default") == 0 ? wstring{} : name;
    }
};

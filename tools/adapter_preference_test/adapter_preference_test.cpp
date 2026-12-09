// Run from an x64 VS developer prompt with the Windows SDK.
// Intercept factory creation and render-adapter pinning without loading a driver.
#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
unsigned factoryCalls;
unsigned pinCalls;
bool canPin = true;
LUID pinned{};

HRESULT countedFactory(REFIID iid, void** factory) {
    ++factoryCalls;
    return CreateDXGIFactory1(iid, factory);
}
}

using IDDCX_ADAPTER = void*;
struct IDARG_IN_ADAPTERSETRENDERADAPTER { LUID PreferredRenderAdapter; };
static void IddCxAdapterSetRenderAdapter(IDDCX_ADAPTER, const IDARG_IN_ADAPTERSETRENDERADAPTER* args) {
    ++pinCalls;
    pinned = args->PreferredRenderAdapter;
}
#define CreateDXGIFactory1 countedFactory
#define IDD_IS_FUNCTION_AVAILABLE(fn) canPin
#include "../../Common/Include/AdapterOption.h"
#undef IDD_IS_FUNCTION_AVAILABLE
#undef CreateDXGIFactory1

namespace {
struct PreferenceFile {
    wchar_t path[MAX_PATH]{};

    PreferenceFile() {
        wchar_t dir[MAX_PATH]{};
        const auto length = GetTempPathW(MAX_PATH, dir);
        if (!length || length >= MAX_PATH || !GetTempFileNameW(dir, L"vdd", 0, path)) {
            throw std::runtime_error("Cannot reserve a temporary adapter.txt");
        }
    }
    ~PreferenceFile() { DeleteFileW(path); }

    void write(const std::string& text) const {
        std::ofstream file{std::filesystem::path(path), std::ios::binary};
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file << text;
        file.close();
    }
};

void check(const char* name, const std::wstring& xml, const std::wstring& file,
           unsigned expectedFactories, const LUID* expectedAdapter) {
    factoryCalls = pinCalls = 0;
    const auto preference = AdapterOption::fromSettings(xml, file);
    preference.apply(nullptr);
    const bool shouldPin = expectedAdapter && canPin;
    const LUID expected = expectedAdapter ? *expectedAdapter : LUID{};
    if (factoryCalls != expectedFactories || preference.hasTargetAdapter != (expectedAdapter != nullptr) ||
        preference.adapterLuid.HighPart != expected.HighPart || preference.adapterLuid.LowPart != expected.LowPart ||
        pinCalls != static_cast<unsigned>(shouldPin) ||
        (shouldPin && (pinned.HighPart != expected.HighPart || pinned.LowPart != expected.LowPart))) {
        throw std::runtime_error(name);
    }
    std::cout << name << ": " << factoryCalls << " DXGI, " << pinCalls << " pin\n";
}
}

int main() {
    try {
        PreferenceFile legacy;
        check("missing file", L"default", std::wstring(legacy.path) + L"\\missing", 0, nullptr);
        check("empty XML and file", L"", legacy.path, 0, nullptr);
        legacy.write(" \t\r\n");
        check("blank preferences", L"\t ", legacy.path, 0, nullptr);
        legacy.write("  DeFaUlT \r\n");
        check("default in legacy file", L" DEFAULT ", legacy.path, 0, nullptr);

        const auto adapters = getAvailableGPUs();
        if (adapters.empty()) {
            throw std::runtime_error("Named adapter tests require a DXGI adapter");
        }
        const auto& gpu = adapters.front();
        legacy.write("missing in adapter.txt\r\n");
        check("XML takes priority", gpu.name, legacy.path, 1, &gpu.desc.AdapterLuid);
        canPin = false;
        check("down-level DDI", gpu.name, legacy.path, 1, &gpu.desc.AdapterLuid);
        canPin = true;
        check("missing legacy adapter", L"default", legacy.path, 1, nullptr);

        // adapter.txt historically uses a narrow string. Test that exact path
        // when the local DXGI description is representable in the legacy format.
        if (std::all_of(gpu.name.begin(), gpu.name.end(), [](wchar_t ch) { return ch <= 0x7f; })) {
            std::string legacyName;
            for (const auto ch : gpu.name) {
                legacyName.push_back(static_cast<char>(ch));
            }
            legacy.write(legacyName + "\r\n");
            check("explicit legacy adapter", L"default", legacy.path, 1, &gpu.desc.AdapterLuid);
        }
        check("missing XML adapter", L"missing in XML", legacy.path, 1, nullptr);
        legacy.write("default");
        check("back to Windows default", L"", legacy.path, 0, nullptr);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}

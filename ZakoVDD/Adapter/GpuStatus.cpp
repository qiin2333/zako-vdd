#include "GpuStatus.h"

#include "..\Core\DriverState.h"
#include "..\Logging\Logger.h"
#include "..\Util\StringConversion.h"

#include <exception>
#include <string>

using namespace std;

AdapterOption GetRenderAdapterPreference()
{
	lock_guard<mutex> lock(g_DataMutex);
	return Options.Adapter;
}

void GetGpuInfo()
{
	try
	{
		const auto adapterOption = GetRenderAdapterPreference();
		if (adapterOption.target_name.empty())
		{
			VDD_LOG_INFO("Render adapter: Windows default.");
			return;
		}
		const auto utf8_desc = WStringToString(adapterOption.target_name);
		if (!adapterOption.hasTargetAdapter)
		{
			VDD_LOG_WARNING_STREAM("Configured GPU unavailable, using Windows default: " << utf8_desc);
			return;
		}
		const LUID luid = adapterOption.adapterLuid;
		string logtext = "ASSIGNED GPU: " + utf8_desc +
						 " (LUID: " + std::to_string(luid.LowPart) + "-" + std::to_string(luid.HighPart) + ")";
		VDD_LOG_INFO(logtext.c_str());
	}
	catch (const exception &e)
	{
		VDD_LOG_ERROR(("Error: " + string(e.what())).c_str());
	}
}

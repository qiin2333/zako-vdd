$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$outputDir = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Path $outputDir -Force | Out-Null

# Compile production method bodies directly; the C++ harness supplies the
# context members and drives the worker thread with real events.
function Extract([string]$path, [string]$start, [string]$end, [string]$output) {
    $text = [IO.File]::ReadAllText((Join-Path $repoRoot $path)).Replace("`r`n", "`n")
    $first = $text.IndexOf($start)
    if ($first -lt 0) { throw "Missing start marker in $path" }
    $last = if ($end) { $text.IndexOf($end, $first) } else { $text.Length }
    if ($last -lt $first) { throw "Missing end marker in $path" }
    $body = $text.Substring($first, $last - $first)
    if ($output -eq 'assign.inc') {
        # Observe a failed timed acquisition inside LockForMonitorCallback.
        # Leave its lock attempt and successful path unchanged.
        $attempt = 'if \(lock\.try_lock_for\(std::chrono::milliseconds\(RetirementReapSliceMs\)\)\)\s+break;'
        if ([regex]::Matches($body, $attempt).Count -ne 1) { throw "Missing or ambiguous callback lock checkpoint in $path" }
        $body = $body -replace $attempt, ('$0' + "`n`t`tSetEvent(callbackBlocked.Get());")
    }
    $body | Set-Content -Encoding utf8 (Join-Path $outputDir $output)
}

Extract 'ZakoVDD/Device/IndirectDeviceContext.h' 'struct MonitorCreationParams' "`n`t`t`tbool RecreateMonitor(" 'params.inc'
Extract 'ZakoVDD/Device/MonitorLifecycle.cpp' 'bool IndirectDeviceContext::PrepareMonitorLocked(' 'IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(' 'prepare.inc'
Extract 'ZakoVDD/Device/MonitorLifecycle.cpp' 'bool IndirectDeviceContext::DestroyAllMonitors(' 'IndirectDeviceContext::MonitorRecreationResult IndirectDeviceContext::RecreateAllMonitors(' 'batch.inc'
Extract 'ZakoVDD/Rendering/SwapChainProcessor.cpp' 'bool SwapChainProcessor::Start()' 'SwapChainProcessor::~SwapChainProcessor()' 'start.inc'
Extract 'ZakoVDD/Rendering/SwapChainProcessor.cpp' 'DWORD CALLBACK SwapChainProcessor::RunThread(' 'void SwapChainProcessor::PollCursor()' 'worker.inc'
Extract 'ZakoVDD/Device/IndirectDeviceContext.h' 'bool IdleRestartReserved()' 'bool HasActiveSwapChain()' 'idle.inc'
Extract 'ZakoVDD/Device/IndirectDeviceContext.h' 'struct MonitorRegistration' 'std::map<unsigned int, MonitorCreationParams> m_MonitorCreationParams' 'registration.inc'
Extract 'ZakoVDD/Device/MonitorLifecycle.cpp' 'IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(' 'bool IndirectDeviceContext::DestroyMonitor(' 'arrival.inc'
Extract 'ZakoVDD/Device/MonitorLifecycle.cpp' 'bool IndirectDeviceContext::DestroyMonitor(' 'bool IndirectDeviceContext::DepartMonitor(' 'destroy.inc'
Extract 'ZakoVDD/Device/SwapChainLifecycle.cpp' 'std::unique_lock<std::recursive_timed_mutex> IndirectDeviceContext::LockForMonitorCallback(' 'bool IndirectDeviceContext::StartSwapChainLocked(' 'assign.inc'
Extract 'ZakoVDD/Device/SwapChainLifecycle.cpp' 'void IndirectDeviceContext::UpdateMonitorHdrLuminanceMetadata(' 'NTSTATUS IndirectDeviceContext::OpenFrameChannel(' 'hdr.inc'
Extract 'ZakoVDD/Callbacks/IddCallbacks.cpp' 'VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(' '_Use_decl_annotations_' 'hdr_callback.inc'
Extract 'ZakoVDD/Device/MonitorState.h' 'struct MonitorHdrSettings' 'extern std::map<IDDCX_MONITOR' 'hdr_settings.inc'
Extract 'ZakoVDD/Device/SwapChainLifecycle.cpp' 'bool IndirectDeviceContext::DrainMonitorCallbacks(' '' 'retirement.inc'
Extract 'ZakoVDD/Rendering/SwapChainProcessor.cpp' 'SwapChainProcessor::~SwapChainProcessor()' 'void SwapChainProcessor::PublishModeMetadata(' 'stop.inc'
Extract 'ZakoVDD/Rendering/SwapChainProcessor.cpp' 'void SwapChainProcessor::PollCursor()' 'void SwapChainProcessor::RunCore()' 'cursor_service.inc'
Extract 'ZakoVDD/Rendering/SharedFrameExporter.cpp' 'static constexpr UINT32 FrameChannelFlags' 'static std::wstring SharedTextureName' 'flags.inc'
Extract 'ZakoVDD/Rendering/SharedFrameExporter.cpp' 'static void CloseDuplicatedTargetHandle' 'static void ClearMetadataPayload' 'handles.inc'
Extract 'ZakoVDD/Rendering/SharedFrameExporter.cpp' 'VDD_FRAME_CHANNEL_CAPS SharedFrameExporter::FrameChannelCaps()' 'SharedFrameExporter::SharedFrameExporter(' 'caps.inc'
Extract 'ZakoVDD/Device/SwapChainLifecycle.cpp' 'NTSTATUS IndirectDeviceContext::OpenFrameChannel(' 'bool IndirectDeviceContext::DrainMonitorCallbacks(' 'open.inc'
Extract 'ZakoVDD/Rendering/SharedFrameExporter.h' 'namespace Microsoft' '' 'gpu_header.inc'
Extract 'ZakoVDD/Rendering/SharedFrameExporter.cpp' 'namespace Microsoft' '' 'gpu_export.inc'

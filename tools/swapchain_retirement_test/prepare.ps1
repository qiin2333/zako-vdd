$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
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
    $body | Set-Content -LiteralPath (Join-Path $outputDir $output) -Encoding utf8
}

$driver = 'Virtual Display Driver (HDR)/ZakoVDD/Driver.cpp'
$header = 'Virtual Display Driver (HDR)/ZakoVDD/Driver.h'
Extract $header 'struct MonitorCreationParams' "`n            bool RecreateMonitor(" 'params.inc'
Extract $driver 'bool IndirectDeviceContext::PrepareMonitorLocked(' 'IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(' 'prepare.inc'
Extract $driver 'bool IndirectDeviceContext::DestroyAllMonitors(' 'bool IndirectDeviceContext::RecreateMonitor(' 'batch.inc'
Extract $driver 'bool SwapChainProcessor::Start()' 'SwapChainProcessor::~SwapChainProcessor()' 'start.inc'
Extract $driver 'DWORD CALLBACK SwapChainProcessor::RunThread(' 'void SwapChainProcessor::RunCore()' 'worker.inc'
Extract $header 'bool IdleRestartReserved()' 'bool HasActiveSwapChain()' 'idle.inc'
Extract $header 'struct MonitorRegistration' 'std::map<unsigned int, MonitorCreationParams> m_MonitorCreationParams' 'registration.inc'
Extract $driver 'IDDCX_MONITOR IndirectDeviceContext::CreateAndArriveMonitorLocked(' 'bool IndirectDeviceContext::DestroyMonitor(' 'arrival.inc'
Extract $driver 'bool IndirectDeviceContext::DestroyMonitor(' 'bool IndirectDeviceContext::DepartMonitor(' 'destroy.inc'
Extract $driver 'std::unique_lock<std::recursive_timed_mutex> IndirectDeviceContext::LockForMonitorCallback(' 'bool IndirectDeviceContext::StartSwapChainLocked(' 'assign.inc'
Extract $driver 'void IndirectDeviceContext::UpdateMonitorHdrMetadata(' 'void IndirectDeviceContext::UnassignSwapChain(' 'hdr.inc'
Extract $driver 'VirtualDisplayDriverEvtIddCxMonitorSetDefaultHdrMetadata(' '_Use_decl_annotations_' 'hdr_callback.inc'
Extract $driver 'struct MonitorHdrSettings' '// Static map to store HDR settings' 'hdr_settings.inc'
Extract $driver 'SwapChainProcessor::~SwapChainProcessor()' 'void SwapChainProcessor::PublishModeMetadata(' 'stop.inc'
Extract $driver 'void IndirectDeviceContext::UnassignSwapChain(' 'bool IndirectDeviceContext::DestroyAllMonitors(' 'retirement.inc'
Extract $driver 'namespace Microsoft { namespace IndirectDisp {' '}} // namespace Microsoft::IndirectDisp' 'gpu_export.inc'

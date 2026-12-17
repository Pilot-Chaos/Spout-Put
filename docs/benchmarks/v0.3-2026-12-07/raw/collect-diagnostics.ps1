<#
.SYNOPSIS
    Short, live diagnostic capture for the Spout Put 0.3 receiver pipeline.

.DESCRIPTION
    A diagnostic variant of untracked/perf-30min/collect.ps1. The original samples
    process cost for 30 minutes and reads diagnostics JSON only after the app exits.
    This one samples a short window and reads the diagnostics JSON the app writes
    while it runs (Help -> "Record Diagnostics JSON to Log Folder" in the 0.3 build),
    so receiver fps, bitrate, late drops and reconnects can be lined up with the CPU,
    GPU and memory cost of the app, each receiver worker process, OBS and (optionally)
    an upstream game-capture instance.

    Outputs in the run directory:
      processes.csv      one row per sample per process (cpu %, working set, private,
                         threads, GPU engine sum)
      cards.csv          one row per sample per receive card, read from the live
                         diagnostics JSON (fps, bitrate, late_drops, reconnects,
                         decoder backend, geometry, state)
      summary.md         per-role cost statistics and per-card fps variability
      events.txt         receiver.* lines from the newest app log in the window
      app-log-tail.txt   tail of the newest spout-put-debug*.log
      card-logs\         tail of every receiver card log
      diagnostics\       the newest diagnostics JSON used by the run

    Notes:
      * The diagnostics file is refreshed on a timer while a card is live; with
        -IntervalSeconds 2 a card sample can repeat the previous one. That is fine
        for spotting a framerate sag, not for sub-5 s precision.
      * fps in the JSON is the worker's own one-second latch.
      * CPU percentages are system-wide (100 = all logical cores), matching Task
        Manager's process CPU column. GPU engine sums add per-engine percentages and
        can exceed 100.
      * Get-Counter is relatively slow, so GPU is sampled every -GpuEverySamples
        samples; the other metrics are sampled every interval.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File collect-diagnostics.ps1

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File collect-diagnostics.ps1 `
        -DurationSeconds 300 -IntervalSeconds 1 -Label "vtstest-sbs"
#>
param(
    [int]$DurationSeconds = 120,
    [int]$IntervalSeconds = 2,
    [int]$WarmupSeconds = 5,
    [int]$GpuEverySamples = 3,
    [int]$SystemEverySamples = 2,
    [int]$ObsRefreshSamples = 10,
    [string]$ObsWebSocketUrl = "ws://127.0.0.1:4455",
    [string]$ObsWebSocketPassword = "",
    [switch]$NoObsWebSocket,
    [string]$Label = "",
    [string]$OutputDir = "",
    [int]$AppPid = 0,
    [int]$ObsPid = 0,
    [int]$GamePid = -1,
    [int]$DiagnosticsMaxAgeSeconds = 60,
    [int]$MaxAppLogs = 8,
    [string]$DiagnosticsDir = ""
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$cores = [Environment]::ProcessorCount
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $OutputDir = Join-Path $scriptDir ("run-" + $stamp)
}
New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$processCsv = Join-Path $OutputDir "processes.csv"
$systemCsv = Join-Path $OutputDir "system.csv"
$cardCsv = Join-Path $OutputDir "cards.csv"
$eventsTxt = Join-Path $OutputDir "events.txt"
$appLogOut = Join-Path $OutputDir "app-log-tail.txt"
$appLogsDir = Join-Path $OutputDir "app-logs"
$sendCsv = Join-Path $OutputDir "send-windows.csv"
$cardLogsDir = Join-Path $OutputDir "card-logs"
$diagCopyDir = Join-Path $OutputDir "diagnostics"
$summaryMd = Join-Path $OutputDir "summary.md"

if ([string]::IsNullOrWhiteSpace($DiagnosticsDir)) {
    $DiagnosticsDir = Join-Path $env:LOCALAPPDATA "SpoutPut\logs"
}

function Format-Duration([double]$Seconds) {
    $ts = [TimeSpan]::FromSeconds([math]::Max(0, $Seconds))
    return ("{0:00}:{1:00}:{2:00}" -f [int]$ts.TotalHours, $ts.Minutes, $ts.Seconds)
}

function Get-AppProcesses([int]$ExplicitPid) {
    if ($ExplicitPid -gt 0) {
        $one = Get-Process -Id $ExplicitPid -ErrorAction SilentlyContinue
        if (-not $one) { throw "No process with PID $ExplicitPid." }
        return @($one)
    }
    $all = @(Get-Process -Name "spout-put" -ErrorAction SilentlyContinue)
    if ($all.Count -eq 0) { throw "spout-put is not running. Start the app and the receive stream first." }
    return $all
}

function Read-ProcessState([int]$processId) {
    $p = Get-Process -Id $processId -ErrorAction SilentlyContinue
    if (-not $p) { return $null }
    [pscustomobject]@{
        Name         = $p.ProcessName
        Path         = $p.Path
        Cpu          = [double]$p.CPU
        WorkingSetMB = [math]::Round($p.WorkingSet64 / 1MB, 1)
        PrivateMB    = [math]::Round($p.PrivateMemorySize64 / 1MB, 1)
        Threads      = $p.Threads.Count
    }
}

function Read-GpuSums([int[]]$ProcessIds) {
    $sums = @{}
    if ($ProcessIds.Count -eq 0) { return $sums }
    $wanted = @{}
    foreach ($id in $ProcessIds) { $wanted[[string]$id] = $true }
    # The formatted CIM class is the fast path: the GPU Engine counter has ~1,400 instances, and a
    # wildcard Get-Counter takes 5-18 s while this query is ~0.3 s after its first (cold) call.
    try {
        $rows = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -ErrorAction Stop
        foreach ($row in $rows) {
            if ($row.Name -match 'pid_(\d+)_') {
                $pidText = $matches[1]
                if (-not $wanted.ContainsKey($pidText)) { continue }
                if (-not $sums.ContainsKey($pidText)) { $sums[$pidText] = 0.0 }
                $sums[$pidText] += [double]$row.UtilizationPercentage
            }
        }
        foreach ($key in @($sums.Keys)) { $sums[$key] = [math]::Round($sums[$key], 2) }
    } catch {}
    return $sums
}

function Read-TotalGpu {
    try {
        $line = (& nvidia-smi --query-gpu=utilization.gpu,memory.used --format=csv,noheader,nounits 2>$null | Select-Object -First 1)
        if ($line) {
            $parts = $line -split ','
            return [pscustomobject]@{
                UtilPct  = [math]::Round([double]$parts[0].Trim(), 1)
                MemoryMB = [math]::Round([double]$parts[1].Trim(), 0)
            }
        }
    } catch {}
    return $null
}

# System-wide CPU, so a run can answer "did the change leave more CPU idle?" rather than
# only "did this process get cheaper". Get-Counter is slow, hence -SystemEverySamples.
function Read-SystemCpu {
    try {
        $sample = Get-Counter -Counter @('\Processor(_Total)\% Processor Time', '\Processor(_Total)\% Idle Time') -MaxSamples 1 -ErrorAction Stop
        $cpu = $null
        $idle = $null
        foreach ($s in $sample.CounterSamples) {
            if ($s.Path -like '*% Processor Time*') { $cpu = [math]::Round([double]$s.CookedValue, 1) }
            elseif ($s.Path -like '*% Idle Time*') { $idle = [math]::Round([double]$s.CookedValue, 1) }
        }
        return [pscustomobject]@{ CpuPct = $cpu; IdlePct = $idle }
    } catch {}
    return $null
}

# OBS renders each browser source in its own child process (obs-browser-page.exe), so the
# browser-source cost and tab count are in that subtree, not in obs64 alone.
function Resolve-ObsSubtree([int]$RootPid) {
    $result = New-Object System.Collections.Generic.List[object]
    $procs = @(Get-CimInstance Win32_Process -ErrorAction SilentlyContinue)
    if ($procs.Count -eq 0) {
        $result.Add([pscustomobject]@{ Pid = $RootPid; Role = "obs"; CefType = "obs-main" })
        return $result
    }
    $byParent = @{}
    foreach ($p in $procs) {
        $parentId = [int]$p.ParentProcessId
        if (-not $byParent.ContainsKey($parentId)) { $byParent[$parentId] = @() }
        $byParent[$parentId] += $p
    }
    $queue = New-Object System.Collections.Queue
    $queue.Enqueue($RootPid)
    $seen = @{}
    $depth = @{}
    $depth[$RootPid] = 0
    while ($queue.Count -gt 0) {
        $cur = [int]$queue.Dequeue()
        if ($seen.ContainsKey($cur)) { continue }
        $seen[$cur] = $true
        $curDepth = 0
        if ($depth.ContainsKey($cur)) { $curDepth = [int]$depth[$cur] }
        $proc = $procs | Where-Object { $_.ProcessId -eq $cur } | Select-Object -First 1
        $name = ""
        if ($proc) { $name = [string]$proc.Name }
        if ($cur -eq $RootPid) {
            $result.Add([pscustomobject]@{ Pid = $cur; ParentPid = 0; Role = "obs"; CefType = "obs-main" })
        } elseif ($name -match '^obs-browser-page') {
            # One CEF page process per browser source (depth 1); its renderer child runs
            # the page's work but is not a separate source.
            $parentId = 0
            if ($proc) { $parentId = [int]$proc.ParentProcessId }
            if ($curDepth -eq 1) {
                $result.Add([pscustomobject]@{ Pid = $cur; ParentPid = $parentId; Role = "obs-child"; CefType = "browser-source" })
            } else {
                $result.Add([pscustomobject]@{ Pid = $cur; ParentPid = $parentId; Role = "obs-child"; CefType = "browser-renderer" })
            }
        } elseif ($name -like "*browser*") {
            $parentId = 0
            if ($proc) { $parentId = [int]$proc.ParentProcessId }
            $result.Add([pscustomobject]@{ Pid = $cur; ParentPid = $parentId; Role = "obs-child"; CefType = "browser-aux" })
        } else {
            $parentId = 0
            if ($proc) { $parentId = [int]$proc.ParentProcessId }
            $result.Add([pscustomobject]@{ Pid = $cur; ParentPid = $parentId; Role = "obs-child"; CefType = "obs-child" })
        }
        if ($byParent.ContainsKey($cur)) {
            foreach ($child in $byParent[$cur]) {
                $childId = [int]$child.ProcessId
                if (-not $depth.ContainsKey($childId)) { $depth[$childId] = $curDepth + 1 }
                $queue.Enqueue($childId)
            }
        }
    }
    return $result
}

function Receive-ObsText($ws) {
    $buf = New-Object byte[] 65536
    $sb = New-Object System.Text.StringBuilder
    while ($true) {
        $seg = [ArraySegment[byte]]::new($buf)
        $res = $ws.ReceiveAsync($seg, [System.Threading.CancellationToken]::None).Result
        if ($res.MessageType -eq [System.Net.WebSockets.WebSocketMessageType]::Close) { return $null }
        [void]$sb.Append([Text.Encoding]::UTF8.GetString($buf, 0, $res.Count))
        if ($res.EndOfMessage) { break }
    }
    return $sb.ToString()
}

# obs-websocket 5.x: Hello -> Identify (auth = base64(sha256(base64(sha256(pw+salt)) + challenge)))
# -> Identified. One connection, GetStats per sample.
function Connect-ObsWebSocket([string]$Url, [string]$Password) {
    try {
        $ws = [System.Net.WebSockets.ClientWebSocket]::new()
        $ws.ConnectAsync([Uri]$Url, [System.Threading.CancellationToken]::None).Wait()
        $hello = Receive-ObsText $ws | ConvertFrom-Json
        if ($hello.op -ne 0) { $ws.Dispose(); Write-Warning "OBS websocket: unexpected first message."; return $null }
        $identify = @{ op = 1; d = @{ rpcVersion = 1; eventSubscriptions = 0 } }
        if ($null -ne $hello.d.authentication) {
            if ([string]::IsNullOrEmpty($Password)) {
                $ws.Dispose()
                Write-Warning "OBS websocket requires authentication. Pass -ObsWebSocketPassword, or disable authentication in OBS (Tools -> WebSocket Server Settings)."
                return $null
            }
            $sha = [System.Security.Cryptography.SHA256]::Create()
            $secret = [Convert]::ToBase64String($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($Password + $hello.d.authentication.salt)))
            $identify.d.authentication = [Convert]::ToBase64String($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($secret + $hello.d.authentication.challenge)))
        }
        $json = $identify | ConvertTo-Json -Depth 6 -Compress
        $bytes = [Text.Encoding]::UTF8.GetBytes($json)
        $ws.SendAsync([ArraySegment[byte]]::new($bytes), [System.Net.WebSockets.WebSocketMessageType]::Text, $true, [System.Threading.CancellationToken]::None).Wait()
        $identified = Receive-ObsText $ws | ConvertFrom-Json
        if ($identified.op -ne 2) {
            $ws.Dispose()
            Write-Warning "OBS websocket Identify failed: $(($identified | ConvertTo-Json -Depth 6 -Compress))"
            return $null
        }
        Write-Host "  OBS websocket: connected (v$($hello.d.obsWebSocketVersion), Studio $($hello.d.obsStudioVersion))"
        return $ws
    } catch {
        Write-Warning "OBS websocket connect failed: $($_.Exception.Message)"
        return $null
    }
}

function Invoke-ObsRequest($ws, [string]$Type) {
    try {
        $requestId = [guid]::NewGuid().ToString()
        $req = @{ op = 6; d = @{ requestType = $Type; requestId = $requestId } } | ConvertTo-Json -Depth 6 -Compress
        $bytes = [Text.Encoding]::UTF8.GetBytes($req)
        $ws.SendAsync([ArraySegment[byte]]::new($bytes), [System.Net.WebSockets.WebSocketMessageType]::Text, $true, [System.Threading.CancellationToken]::None).Wait()
        for ($i = 0; $i -lt 20; $i++) {
            $text = Receive-ObsText $ws
            if ($null -eq $text) { return $null }
            $obj = $text | ConvertFrom-Json
            if ($obj.op -eq 7 -and $obj.d.requestId -eq $requestId) {
                if ($obj.d.requestStatus.result) { return $obj.d.responseData }
                Write-Warning "OBS $Type failed: $($obj.d.requestStatus.comment)"
                return $null
            }
        }
    } catch {
        Write-Warning "OBS websocket request failed: $($_.Exception.Message)"
    }
    return $null
}

function Get-ObsStats($ws) {
    if ($null -eq $ws) { return $null }
    $stats = Invoke-ObsRequest $ws "GetStats"
    if ($null -eq $stats) { return $null }
    return [pscustomobject]@{
        ActiveFps        = $stats.activeFps
        RenderMs         = $stats.averageFrameRenderTime
        CpuPct           = $stats.cpuUsage
        MemMb            = $stats.memoryUsage
        RenderSkipped    = $stats.renderSkippedFrames
        RenderTotal      = $stats.renderTotalFrames
        OutputSkipped    = $stats.outputSkippedFrames
        OutputTotal      = $stats.outputTotalFrames
    }
}

function Find-ReceiverDiagnostics([string]$Directory) {
    if (-not (Test-Path -LiteralPath $Directory)) { return $null }
    $files = @(Get-ChildItem -LiteralPath $Directory -Filter "spout-put-diagnostics-*.json" -File -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 8)
    foreach ($file in $files) {
        # A stale file describes a different session: treat it as no data rather than
        # fabricating card rows from an older run.
        if (((Get-Date) - $file.LastWriteTime).TotalSeconds -gt $DiagnosticsMaxAgeSeconds) { continue }
        try {
            $json = Get-Content -LiteralPath $file.FullName -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
        } catch {
            continue
        }
        # A sender instance writes a diagnostics file too; only the receiver's carries a
        # receive array, so picking the newest file blindly could sample the sender.
        if ($null -ne $json.receive) { return $file }
    }
    return $null
}

function Read-DiagnosticsCards($File) {
    if ($null -eq $File) { return @() }
    try {
        $json = Get-Content -LiteralPath $File.FullName -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
    } catch {
        return @()
    }
    if ($null -eq $json.receive) { return @() }
    return @($json.receive)
}

function Get-Stats([double[]]$Values) {
    $clean = @($Values | Where-Object { $null -ne $_ })
    if ($clean.Count -eq 0) { return $null }
    $sorted = @($clean | Sort-Object)
    $n = $sorted.Count
    $sum = 0.0
    foreach ($v in $sorted) { $sum += [double]$v }
    $mean = $sum / $n
    if (($n % 2) -eq 1) {
        $median = [double]$sorted[[int](($n - 1) / 2)]
    } else {
        $median = ([double]$sorted[$n / 2 - 1] + [double]$sorted[$n / 2]) / 2.0
    }
    $varSum = 0.0
    foreach ($v in $sorted) { $varSum += ([double]$v - $mean) * ([double]$v - $mean) }
    $std = [math]::Sqrt($varSum / $n)
    $p95Index = [int][math]::Floor(0.95 * ($n - 1))
    $p95 = [double]$sorted[$p95Index]
    [pscustomobject]@{
        Count = $n
        Mean = [math]::Round($mean, 2)
        Median = [math]::Round($median, 2)
        P95 = [math]::Round($p95, 2)
        Max = [math]::Round([double]$sorted[$n - 1], 2)
        Min = [math]::Round([double]$sorted[0], 2)
        StdDev = [math]::Round($std, 2)
    }
}

function Add-StatsRow([System.Text.StringBuilder]$Builder, [string]$Name, $Stats, [string]$Unit) {
    if ($null -eq $Stats) {
        [void]$Builder.AppendLine("| $Name | - | - | - | - | - | - |")
        return
    }
    [void]$Builder.AppendLine("| $Name | $($Stats.Median)$Unit | $($Stats.P95)$Unit | $($Stats.Max)$Unit | $($Stats.Mean)$Unit | $($Stats.Min)$Unit | $($Stats.StdDev) |")
}

# ---- discovery -------------------------------------------------------------
Write-Host ""
Write-Host "[1/4] Detecting processes" -ForegroundColor Cyan
$apps = @(Get-AppProcesses $AppPid)
if ($ObsPid -le 0) {
    $obs = @(Get-Process -Name "obs64" -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($obs.Count -gt 0) { $ObsPid = $obs[0].Id }
}
if ($GamePid -lt 0) {
    $game = @(Get-Process -Name "game-capture" -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($game.Count -gt 0) { $GamePid = $game[0].Id } else { $GamePid = 0 }
}

$diag = Find-ReceiverDiagnostics $DiagnosticsDir
if ($null -eq $diag) {
    Write-Warning "No fresh receiver diagnostics JSON in $DiagnosticsDir."
    Write-Warning "Enable Help -> 'Record Diagnostics JSON to Log Folder' on the RECEIVER while a card is live, or cards.csv stays empty."
} else {
    $age = ((Get-Date) - $diag.LastWriteTime).TotalSeconds
    Write-Host "  Diagnostics: $($diag.Name) (written $([math]::Round($age, 1)) s ago)"
    if ($age -gt 120) {
        Write-Warning "The newest diagnostics file is older than 120 s; the toggle may be off or no card is live."
    }
}

foreach ($a in $apps) { Write-Host "  App:          PID $($a.Id)  $($a.Path)" }
if ($apps.Count -gt 1) { Write-Host "  (sampling all $($apps.Count) spout-put instances; pass -AppPid to narrow)" }
if ($ObsPid -gt 0) { Write-Host "  OBS:          PID $ObsPid" }
$obsSubtree = @()
if ($ObsPid -gt 0) {
    $obsSubtree = @(Resolve-ObsSubtree $ObsPid)
    $browserCount = @($obsSubtree | Where-Object { $_.CefType -eq "browser-source" }).Count
    Write-Host "  OBS subtree:  $($obsSubtree.Count) process(es), $browserCount browser source(s)"
}
$obsWs = $null
$obsPassword = $ObsWebSocketPassword
if ([string]::IsNullOrEmpty($obsPassword) -and -not [string]::IsNullOrEmpty($env:OBS_WS_PASSWORD)) {
    $obsPassword = $env:OBS_WS_PASSWORD
}
if (-not $NoObsWebSocket) { $obsWs = Connect-ObsWebSocket $ObsWebSocketUrl $obsPassword }
if ($GamePid -gt 0) { Write-Host "  Game Capture: PID $GamePid" }
$bgGroups = @(
    @{ Role = "firefox"; Names = @("firefox") },
    @{ Role = "warudo";  Names = @("Warudo", "warudo-client-electron") },
    @{ Role = "vts";     Names = @("VTube Studio") }
)
$bgCounts = @()
foreach ($g in $bgGroups) {
    $c = @(Get-Process -Name $g.Names -ErrorAction SilentlyContinue).Count
    if ($c -gt 0) { $bgCounts += "$($g.Role)=$c" }
}
if ($bgCounts.Count -gt 0) { Write-Host "  Background:   $($bgCounts -join ', ')" }
Write-Host "  Output:       $OutputDir"

Set-Content -Path $processCsv -Value "timestamp,elapsed_s,role,pid,parent_pid,name,cef_type,path,cpu_pct,ws_mb,private_mb,threads,gpu_sum,total_gpu_pct,total_gpu_mem_mb" -Encoding utf8
Set-Content -Path $systemCsv -Value "timestamp,elapsed_s,system_cpu_pct,system_idle_pct,total_gpu_pct,total_gpu_mem_mb,obs_cpu_pct,obs_ws_mb,obs_private_mb,obs_gpu_sum,obs_browser_count,obs_browser_ws_mb,ws_active_fps,ws_render_ms,ws_cpu_pct,ws_mem_mb,ws_render_skipped,ws_render_total,ws_output_skipped,ws_output_total" -Encoding utf8
Set-Content -Path $cardCsv -Value "timestamp,elapsed_s,card,state,pid,fps,bitrate_kbps,late_drops,reconnects,decoder_backend,codec,coded_w,coded_h,display_w,display_h,buffer_ms,decode_ms,av_offset_ms,sender_name,last_error" -Encoding utf8

Write-Host ""
Write-Host "[2/4] Warm-up ($WarmupSeconds s; excluded from the summary)" -ForegroundColor Cyan
$warmupEnd = (Get-Date).AddSeconds($WarmupSeconds)
while ((Get-Date) -lt $warmupEnd) {
    $left = [math]::Ceiling(($warmupEnd - (Get-Date)).TotalSeconds)
    Write-Progress -Id 1 -Activity "Spout Put receiver diagnostics" -Status "warm-up, ${left}s remaining" -PercentComplete 0
    Start-Sleep -Milliseconds 250
}

Write-Host ""
Write-Host "[3/4] Sampling for $(Format-Duration $DurationSeconds) at ${IntervalSeconds}s" -ForegroundColor Cyan
Write-Host "  Do not stop the receive stream or OBS until this finishes."

$start = Get-Date
$lastCpu = @{}
$lastGpu = @{}
$lastTime = $start
$sampleIndex = 0
$lastDiagFile = $null
$cardNameByPid = @{}

# seed CPU deltas
$bgSeedIds = @(foreach ($g in $bgGroups) { Get-Process -Name $g.Names -ErrorAction SilentlyContinue | ForEach-Object { $_.Id } })
$seedIds = @($apps | ForEach-Object { $_.Id }) + @($ObsPid, $GamePid) + @(Get-Process -Name "spout-put-receiver" -ErrorAction SilentlyContinue | ForEach-Object { $_.Id }) + $bgSeedIds
foreach ($id in $seedIds) {
    if ($id -le 0) { continue }
    $s = Read-ProcessState $id
    if ($s) { $lastCpu[[string]$id] = $s.Cpu }
}

# Warm the GPU performance class: its first query is cold (~4 s) but later ones are ~0.3 s, and the
# cold cost must not land on the first sampled tick.
$null = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -ErrorAction SilentlyContinue

while ($true) {
    $now = Get-Date
    $elapsed = [math]::Round(($now - $start).TotalSeconds, 1)
    if ($elapsed -ge $DurationSeconds) { break }

    $interval = [math]::Max(0.1, ($now - $lastTime).TotalSeconds)
    $workers = @(Get-Process -Name "spout-put-receiver" -ErrorAction SilentlyContinue)
    $liveApps = @($apps | Where-Object { Get-Process -Id $_.Id -ErrorAction SilentlyContinue })
    if ($ObsPid -gt 0 -and ($sampleIndex % $ObsRefreshSamples) -eq 0) {
        $obsSubtree = @(Resolve-ObsSubtree $ObsPid)
    }
    $targets = @()
    foreach ($a in $liveApps) { $targets += [pscustomobject]@{ Role = "app"; Id = $a.Id; CefType = ""; ParentPid = 0 } }
    foreach ($w in $workers) { $targets += [pscustomobject]@{ Role = "worker"; Id = $w.Id; CefType = ""; ParentPid = 0 } }
    foreach ($o in $obsSubtree) { $targets += [pscustomobject]@{ Role = $o.Role; Id = $o.Pid; CefType = $o.CefType; ParentPid = $o.ParentPid } }
    if ($GamePid -gt 0) { $targets += [pscustomobject]@{ Role = "game"; Id = $GamePid; CefType = ""; ParentPid = 0 } }

    $bgLive = @{}
    $bgAllIds = @()
    foreach ($g in $bgGroups) {
        $procs = @(Get-Process -Name $g.Names -ErrorAction SilentlyContinue)
        $bgLive[$g.Role] = $procs
        foreach ($p in $procs) { $bgAllIds += $p.Id }
    }

    $gpuSampled = ($sampleIndex % $GpuEverySamples) -eq 0
    if ($gpuSampled) {
        $allGpuIds = @($targets | ForEach-Object { $_.Id }) + $bgAllIds
        $gpu = Read-GpuSums $allGpuIds
        # A pid absent from a sampled tick genuinely had no GPU work then; carry zero, not the stale
        # value from the previous sample.
        foreach ($id in $allGpuIds) {
            $key = [string]$id
            $lastGpu[$key] = if ($gpu.ContainsKey($key)) { $gpu[$key] } else { 0.0 }
        }
    }
    $totalGpu = Read-TotalGpu

    $obsCpuSum = 0.0
    $obsWsSum = 0.0
    $obsPrivSum = 0.0
    $obsGpuSum = 0.0
    $browserCount = 0
    $browserWsSum = 0.0

    foreach ($target in $targets) {
        $state = Read-ProcessState $target.Id
        if (-not $state) { continue }
        $key = [string]$target.Id
        if (-not $lastCpu.ContainsKey($key)) { $lastCpu[$key] = $state.Cpu }
        $cpuPct = [math]::Round((($state.Cpu - [double]$lastCpu[$key]) / $interval / $cores) * 100, 2)
        $lastCpu[$key] = $state.Cpu
        # GPU is sampled every -GpuEverySamples ticks and carried forward between them; treating the
        # unsampled ticks as zero halved every roll-up median (one run's OBS subtree read 22.84% when
        # the sampled median was 47.30%).
        $gpuValue = if ($lastGpu.ContainsKey($key)) { $lastGpu[$key] } else { $null }
        $row = [pscustomobject]@{
            timestamp        = $now.ToString("o")
            elapsed_s        = $elapsed
            role             = $target.Role
            pid              = $target.Id
            parent_pid       = $target.ParentPid
            name             = $state.Name
            cef_type         = $target.CefType
            path             = if ($state.Path) { $state.Path } else { "" }
            cpu_pct          = $cpuPct
            ws_mb            = $state.WorkingSetMB
            private_mb       = $state.PrivateMB
            threads          = $state.Threads
            gpu_sum          = $gpuValue
            total_gpu_pct    = if ($totalGpu) { $totalGpu.UtilPct } else { $null }
            total_gpu_mem_mb = if ($totalGpu) { $totalGpu.MemoryMB } else { $null }
        }
        ($row | ConvertTo-Csv -NoTypeInformation | Select-Object -Skip 1) | Add-Content -Path $processCsv -Encoding utf8
        if ($target.Role -eq "obs" -or $target.Role -eq "obs-child") {
            $obsCpuSum += $cpuPct
            $obsWsSum += $state.WorkingSetMB
            $obsPrivSum += $state.PrivateMB
            if ($null -ne $gpuValue) { $obsGpuSum += [double]$gpuValue }
        }
        if ($target.CefType -eq "browser-source") {
            $browserCount++
            $browserWsSum += $state.WorkingSetMB
        }
    }

    # Background load (Firefox, Warudo, VTS) rolled up to one row per role per tick so multi-process
    # apps stay comparable without bloating processes.csv.
    foreach ($g in $bgGroups) {
        $procs = @($bgLive[$g.Role])
        if ($procs.Count -eq 0) { continue }
        $cpuSum = 0.0; $wsSum = 0.0; $privSum = 0.0; $threadSum = 0; $gpuSum = 0.0; $hasGpu = $false
        foreach ($p in $procs) {
            $key = [string]$p.Id
            $cpuSec = $null
            try { $cpuSec = [double]$p.CPU } catch { continue }
            if (-not $lastCpu.ContainsKey($key)) { $lastCpu[$key] = $cpuSec }
            $delta = (($cpuSec - [double]$lastCpu[$key]) / $interval / $cores) * 100
            if ($delta -gt 0) { $cpuSum += $delta }
            $lastCpu[$key] = $cpuSec
            $wsSum += $p.WorkingSet64 / 1MB
            $privSum += $p.PrivateMemorySize64 / 1MB
            $threadSum += $p.Threads.Count
            if ($lastGpu.ContainsKey($key)) { $gpuSum += [double]$lastGpu[$key]; $hasGpu = $true }
        }
        $bgRow = [pscustomobject]@{
            timestamp        = $now.ToString("o")
            elapsed_s        = $elapsed
            role             = $g.Role
            pid              = 0
            parent_pid       = 0
            name             = $g.Role
            cef_type         = "$($procs.Count) procs"
            path             = ""
            cpu_pct          = [math]::Round($cpuSum, 2)
            ws_mb            = [math]::Round($wsSum, 1)
            private_mb       = [math]::Round($privSum, 1)
            threads          = $threadSum
            gpu_sum          = if ($hasGpu) { [math]::Round($gpuSum, 2) } else { $null }
            total_gpu_pct    = if ($totalGpu) { $totalGpu.UtilPct } else { $null }
            total_gpu_mem_mb = if ($totalGpu) { $totalGpu.MemoryMB } else { $null }
        }
        ($bgRow | ConvertTo-Csv -NoTypeInformation | Select-Object -Skip 1) | Add-Content -Path $processCsv -Encoding utf8
    }

    if (($sampleIndex % $SystemEverySamples) -eq 0) {
        $sys = Read-SystemCpu
        $wsStats = Get-ObsStats $obsWs
        $systemRow = [pscustomobject]@{
            timestamp          = $now.ToString("o")
            elapsed_s          = $elapsed
            system_cpu_pct     = if ($sys) { $sys.CpuPct } else { $null }
            system_idle_pct    = if ($sys) { $sys.IdlePct } else { $null }
            total_gpu_pct      = if ($totalGpu) { $totalGpu.UtilPct } else { $null }
            total_gpu_mem_mb   = if ($totalGpu) { $totalGpu.MemoryMB } else { $null }
            obs_cpu_pct        = [math]::Round($obsCpuSum, 2)
            obs_ws_mb          = [math]::Round($obsWsSum, 1)
            obs_private_mb     = [math]::Round($obsPrivSum, 1)
            obs_gpu_sum        = [math]::Round($obsGpuSum, 2)
            obs_browser_count  = $browserCount
            obs_browser_ws_mb  = [math]::Round($browserWsSum, 1)
            ws_active_fps      = if ($wsStats) { $wsStats.ActiveFps } else { $null }
            ws_render_ms       = if ($wsStats) { $wsStats.RenderMs } else { $null }
            ws_cpu_pct         = if ($wsStats) { $wsStats.CpuPct } else { $null }
            ws_mem_mb          = if ($wsStats) { $wsStats.MemMb } else { $null }
            ws_render_skipped  = if ($wsStats) { $wsStats.RenderSkipped } else { $null }
            ws_render_total    = if ($wsStats) { $wsStats.RenderTotal } else { $null }
            ws_output_skipped  = if ($wsStats) { $wsStats.OutputSkipped } else { $null }
            ws_output_total    = if ($wsStats) { $wsStats.OutputTotal } else { $null }
        }
        ($systemRow | ConvertTo-Csv -NoTypeInformation | Select-Object -Skip 1) | Add-Content -Path $systemCsv -Encoding utf8
    }

    $diag = Find-ReceiverDiagnostics $DiagnosticsDir
    if ($null -ne $diag) { $lastDiagFile = $diag }
    $cards = Read-DiagnosticsCards $diag
    $cardIndex = 0
    foreach ($card in $cards) {
        $pidText = ""
        if ($null -ne $card.pid) { $pidText = [string]$card.pid }
        $senderName = ""
        if ($null -ne $card.sender_name) { $senderName = [string]$card.sender_name }
        if ($pidText -ne "") { $cardNameByPid[$pidText] = $senderName }
        $row = [pscustomobject]@{
            timestamp      = $now.ToString("o")
            elapsed_s      = $elapsed
            card           = $cardIndex
            state          = $card.state
            pid            = $pidText
            fps            = $card.fps
            bitrate_kbps   = $card.bitrate_kbps
            late_drops     = $card.late_drops
            reconnects     = $card.reconnects
            decoder_backend = $card.decoder_backend
            codec          = $card.codec
            coded_w        = $card.coded_w
            coded_h        = $card.coded_h
            display_w      = $card.display_w
            display_h      = $card.display_h
            buffer_ms      = $card.buffer_ms
            decode_ms      = $card.decode_ms
            av_offset_ms   = $card.av_offset_ms
            sender_name    = $senderName
            last_error     = $card.last_error
        }
        ($row | ConvertTo-Csv -NoTypeInformation | Select-Object -Skip 1) | Add-Content -Path $cardCsv -Encoding utf8
        $cardIndex++
    }

    $lastTime = $now
    $sampleIndex++
    $remaining = [math]::Max(0, $DurationSeconds - $elapsed)
    $percent = [math]::Min(100, [math]::Round(($elapsed / $DurationSeconds) * 100, 0))
    $fpsText = ""
    if ($cards.Count -gt 0) { $fpsText = " | fps " + (($cards | ForEach-Object { $_.fps }) -join "/") }
    $status = "elapsed $(Format-Duration $elapsed) | remaining $(Format-Duration $remaining) | samples $sampleIndex$fpsText"
    Write-Progress -Id 1 -Activity "Spout Put receiver diagnostics" -Status $status -PercentComplete $percent
    if (($sampleIndex % 10) -eq 0) { Write-Host ("  [{0}] {1}" -f (Get-Date -Format HH:mm:ss), $status) }

    $next = $start.AddSeconds(($sampleIndex * $IntervalSeconds))
    $sleep = ($next - (Get-Date)).TotalMilliseconds
    if ($sleep -gt 0) { Start-Sleep -Milliseconds ([int]$sleep) }
}
Write-Progress -Id 1 -Activity "Spout Put receiver diagnostics" -Completed
$finished = Get-Date
$endElapsed = [math]::Round(($finished - $start).TotalSeconds, 1)

# ---- artifacts -------------------------------------------------------------
Write-Host ""
Write-Host "[4/4] Collecting logs and writing summary" -ForegroundColor Cyan
if ($null -ne $lastDiagFile) {
    New-Item -ItemType Directory -Force -Path $diagCopyDir | Out-Null
    Copy-Item -LiteralPath $lastDiagFile.FullName -Destination $diagCopyDir -Force -ErrorAction SilentlyContinue
}

$appLogs = @(Get-ChildItem -LiteralPath $DiagnosticsDir -Filter "spout-put-debug*.log" -File -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -First $MaxAppLogs)
New-Item -ItemType Directory -Force -Path $appLogsDir | Out-Null
$windowStart = $start.AddSeconds(-15)
$windowEnd = $finished.AddSeconds(5)
$sendRows = New-Object System.Collections.Generic.List[object]
$eventLines = New-Object System.Collections.Generic.List[string]
foreach ($log in $appLogs) {
    Copy-Item -LiteralPath $log.FullName -Destination $appLogsDir -Force -ErrorAction SilentlyContinue
    # The sender's capture cadence is the only send-side number the app writes to its
    # log: "Received N frames in last 5s" (the perf-30min report uses the same lines).
    foreach ($line in @(Get-Content -LiteralPath $log.FullName -ErrorAction SilentlyContinue)) {
        if ($line -match '^\s*\[([0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3})\].*Received (\d+) frames in last 5s') {
            $stampText = $matches[1]
            $frames = [int]$matches[2]
            $ts = [datetime]::MinValue
            if ([datetime]::TryParseExact($stampText, "yyyy-MM-dd HH:mm:ss.fff",
                    [Globalization.CultureInfo]::InvariantCulture,
                    [Globalization.DateTimeStyles]::None, [ref]$ts)) {
                if ($ts -ge $windowStart -and $ts -le $windowEnd) {
                    $sendRows.Add([pscustomobject]@{
                        timestamp = $ts.ToString("o")
                        frames_5s = $frames
                        fps       = [math]::Round($frames / 5.0, 2)
                        log_file  = $log.Name
                    })
                }
            }
        }
    }
    $hits = @(Select-String -Path $log.FullName -Pattern "code=receiver\.|\[Receiver\]|worker exited|receiver\.crash|receiver\.reconnect" -ErrorAction SilentlyContinue)
    foreach ($hit in $hits) { $eventLines.Add(("{0}: {1}" -f $log.Name, $hit.Line)) }
}
if ($appLogs.Count -gt 0) {
    Get-Content -LiteralPath $appLogs[0].FullName -Tail 400 -ErrorAction SilentlyContinue | Set-Content $appLogOut -Encoding utf8
} else {
    "No app log found in $DiagnosticsDir." | Set-Content $appLogOut -Encoding utf8
}
if ($eventLines.Count -gt 0) { $eventLines | Set-Content $eventsTxt -Encoding utf8 } else { "No receiver events in the captured app logs." | Set-Content $eventsTxt -Encoding utf8 }
$sendRows = @($sendRows | Sort-Object timestamp)
if ($sendRows.Count -gt 0) { $sendRows | Export-Csv -Path $sendCsv -NoTypeInformation -Encoding utf8 }

$cardLogDir = Join-Path $DiagnosticsDir "receiver"
if (Test-Path -LiteralPath $cardLogDir) {
    New-Item -ItemType Directory -Force -Path $cardLogsDir | Out-Null
    $cardLogs = @(Get-ChildItem -LiteralPath $cardLogDir -Filter "card-*.log" -File -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 8)
    foreach ($log in $cardLogs) {
        Get-Content -LiteralPath $log.FullName -Tail 200 -ErrorAction SilentlyContinue |
            Set-Content (Join-Path $cardLogsDir $log.Name) -Encoding utf8
    }
}

# ---- close the OBS websocket and copy the OBS log --------------------------
if ($null -ne $obsWs) {
    try { $obsWs.CloseAsync([System.Net.WebSockets.WebSocketCloseStatus]::NormalClosure, 'done', [System.Threading.CancellationToken]::None).Wait() } catch {}
    try { $obsWs.Dispose() } catch {}
}
$obsLogsDir = Join-Path $env:APPDATA 'obs-studio\logs'
$obsLogOut = Join-Path $OutputDir 'obs-log.txt'
if (Test-Path -LiteralPath $obsLogsDir) {
    $newestObsLog = Get-ChildItem -LiteralPath $obsLogsDir -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Length -gt 0 } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($null -ne $newestObsLog) {
        Copy-Item -LiteralPath $newestObsLog.FullName -Destination $obsLogOut -Force -ErrorAction SilentlyContinue
        Write-Host "  OBS log:      $($newestObsLog.Name) -> obs-log.txt"
    }
}

# ---- summary ---------------------------------------------------------------
$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine("# Spout Put receiver diagnostic capture")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("- Window: $([math]::Round($endElapsed, 1)) s (warm-up ${WarmupSeconds}s excluded), $sampleIndex samples at ${IntervalSeconds}s.")
[void]$sb.AppendLine("- Started: $($start.ToString('o'))  Finished: $($finished.ToString('o'))")
if (-not [string]::IsNullOrWhiteSpace($Label)) { [void]$sb.AppendLine("- Label: $Label") }
[void]$sb.AppendLine("- Host: $cores logical cores, $([Environment]::OSVersion.VersionString)")
[void]$sb.AppendLine("- PIDs: app=$((@($apps | ForEach-Object { $_.Id })) -join ', ') obs=$ObsPid game=$GamePid")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Process cost (system-wide CPU %; GPU engine sum can exceed 100)")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("| Role | CPU median | CPU p95 | CPU max | CPU mean | CPU min | CPU stddev |")
[void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
$processes = @()
if (Test-Path $processCsv) { $processes = @(Import-Csv $processCsv) }
foreach ($role in @("app", "worker", "obs", "game")) {
    $rows = @($processes | Where-Object { $_.role -eq $role })
    $cpu = @($rows | ForEach-Object { if ($_.cpu_pct -ne "") { [double]$_.cpu_pct } })
    Add-StatsRow $sb $role (Get-Stats $cpu) "%"
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("| Role | GPU median | GPU p95 | GPU max | GPU mean | GPU min | GPU stddev |")
[void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
foreach ($role in @("app", "worker", "obs", "game")) {
    $rows = @($processes | Where-Object { $_.role -eq $role })
    $gpu = @($rows | ForEach-Object { if ($_.gpu_sum -ne "") { [double]$_.gpu_sum } })
    Add-StatsRow $sb $role (Get-Stats $gpu) "%"
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("| Role | WS MB median | WS MB p95 | WS MB max | WS MB mean | WS MB min | WS MB stddev |")
[void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
foreach ($role in @("app", "worker", "obs", "game")) {
    $rows = @($processes | Where-Object { $_.role -eq $role })
    $ws = @($rows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } })
    Add-StatsRow $sb $role (Get-Stats $ws) ""
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## OBS subtree (main process + browser sources)")
[void]$sb.AppendLine("")
$obsRows = @($processes | Where-Object { $_.role -eq "obs" -or $_.role -eq "obs-child" })
if ($obsRows.Count -eq 0) {
    [void]$sb.AppendLine("_OBS was not running, or no subtree was resolved._")
} else {
    [void]$sb.AppendLine('Each `browser-source` row is one OBS browser source (its CEF page process); its `browser-renderer` child belongs to the same source, so per-source memory is both rows.')
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("| Role | CEF type | Name | PID | Samples | CPU median | WS MB median | Private MB median | GPU median | Threads median |")
    [void]$sb.AppendLine("|---|---|---|---:|---:|---:|---:|---:|---:|---:|")
    foreach ($group in @($obsRows | Group-Object pid)) {
        $rows = @($group.Group)
        $last = $rows[$rows.Count - 1]
        $cpu = @($rows | ForEach-Object { if ($_.cpu_pct -ne "") { [double]$_.cpu_pct } })
        $ws = @($rows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } })
        $priv = @($rows | ForEach-Object { if ($_.private_mb -ne "") { [double]$_.private_mb } })
        $gpu = @($rows | ForEach-Object { if ($_.gpu_sum -ne "") { [double]$_.gpu_sum } })
        $threads = @($rows | ForEach-Object { if ($_.threads -ne "") { [double]$_.threads } })
        [void]$sb.AppendLine("| $($last.role) | $($last.cef_type) | $($last.name) | $($last.pid) | $($rows.Count) | $((Get-Stats $cpu).Median) | $((Get-Stats $ws).Median) | $((Get-Stats $priv).Median) | $((Get-Stats $gpu).Median) | $((Get-Stats $threads).Median) |")
    }
    # Per-tick aggregates across the subtree, so the A/B compares OBS as a whole.
    $ticks = @($obsRows | Group-Object elapsed_s)
    $tickCpu = @(); $tickWs = @(); $tickPriv = @(); $tickGpu = @(); $tickBrowser = @(); $tickBrowserWs = @()
    foreach ($tick in $ticks) {
        $rows = @($tick.Group)
        $tickCpu += [double](($rows | ForEach-Object { if ($_.cpu_pct -ne "") { [double]$_.cpu_pct } else { 0 } } | Measure-Object -Sum).Sum)
        $tickWs += [double](($rows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } else { 0 } } | Measure-Object -Sum).Sum)
        $tickPriv += [double](($rows | ForEach-Object { if ($_.private_mb -ne "") { [double]$_.private_mb } else { 0 } } | Measure-Object -Sum).Sum)
        $tickGpuValues = @($rows | Where-Object { $_.gpu_sum -ne "" } | ForEach-Object { [double]$_.gpu_sum })
        if ($tickGpuValues.Count -gt 0) { $tickGpu += ($tickGpuValues | Measure-Object -Sum).Sum }
        $browserRows = @($rows | Where-Object { $_.cef_type -eq "browser-source" -or $_.cef_type -eq "browser-renderer" })
        $tickBrowser += @($rows | Where-Object { $_.cef_type -eq "browser-source" }).Count
        $tickBrowserWs += [double](($browserRows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } else { 0 } } | Measure-Object -Sum).Sum)
    }
    $cpuStats = Get-Stats $tickCpu
    $wsStats = Get-Stats $tickWs
    $privStats = Get-Stats $tickPriv
    $gpuStats = Get-Stats $tickGpu
    $browserStats = Get-Stats $tickBrowser
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("| OBS subtree total | Median | P95 | Max | Mean | Min | StdDev |")
    [void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
    Add-StatsRow $sb "CPU % (all OBS processes)" $cpuStats "%"
    Add-StatsRow $sb "Working set MB" $wsStats ""
    Add-StatsRow $sb "Private MB" $privStats ""
    Add-StatsRow $sb "GPU engine sum" $gpuStats ""
    Add-StatsRow $sb "Browser sources (count)" $browserStats ""
    Add-StatsRow $sb "Browser WS MB (page + renderer)" (Get-Stats $tickBrowserWs) ""
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## OBS internal stats (obs-websocket GetStats)")
[void]$sb.AppendLine("")
$wsRows = @()
if (Test-Path $systemCsv) { $wsRows = @(Import-Csv $systemCsv | Where-Object { $_.ws_active_fps -ne "" }) }
if ($wsRows.Count -eq 0) {
    [void]$sb.AppendLine("_No websocket samples. Enable OBS Tools -> WebSocket Server Settings and pass -ObsWebSocketPassword (or disable authentication), then re-run._")
} else {
    $fps = @($wsRows | ForEach-Object { [double]$_.ws_active_fps })
    $renderMs = @($wsRows | ForEach-Object { if ($_.ws_render_ms -ne "") { [double]$_.ws_render_ms } })
    $obsCpu = @($wsRows | ForEach-Object { if ($_.ws_cpu_pct -ne "") { [double]$_.ws_cpu_pct } })
    $obsMem = @($wsRows | ForEach-Object { if ($_.ws_mem_mb -ne "") { [double]$_.ws_mem_mb } })
    $renderSkipped = @($wsRows | ForEach-Object { if ($_.ws_render_skipped -ne "") { [double]$_.ws_render_skipped } })
    $outputSkipped = @($wsRows | ForEach-Object { if ($_.ws_output_skipped -ne "") { [double]$_.ws_output_skipped } })
    $renderTotal = @($wsRows | ForEach-Object { if ($_.ws_render_total -ne "") { [double]$_.ws_render_total } })
    $outputTotal = @($wsRows | ForEach-Object { if ($_.ws_output_total -ne "") { [double]$_.ws_output_total } })
    $renderDelta = "-"; if ($renderSkipped.Count -ge 2) { $renderDelta = [double]($renderSkipped[$renderSkipped.Count - 1] - $renderSkipped[0]) }
    $outputDelta = "-"; if ($outputSkipped.Count -ge 2) { $outputDelta = [double]($outputSkipped[$outputSkipped.Count - 1] - $outputSkipped[0]) }
    $renderTotalDelta = "-"; if ($renderTotal.Count -ge 2) { $renderTotalDelta = [double]($renderTotal[$renderTotal.Count - 1] - $renderTotal[0]) }
    $outputTotalDelta = "-"; if ($outputTotal.Count -ge 2) { $outputTotalDelta = [double]($outputTotal[$outputTotal.Count - 1] - $outputTotal[0]) }
    $fpsStats = Get-Stats $fps
    $renderStats = Get-Stats $renderMs
    $cpuStats = Get-Stats $obsCpu
    $memStats = Get-Stats $obsMem
    [void]$sb.AppendLine("| Metric | Median | P95 | Max | Mean | Min | StdDev |")
    [void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
    Add-StatsRow $sb "OBS active FPS" $fpsStats ""
    Add-StatsRow $sb "OBS average render ms" $renderStats ""
    Add-StatsRow $sb "OBS CPU %" $cpuStats "%"
    Add-StatsRow $sb "OBS memory MB" $memStats ""
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("- Render skipped frames over the window: **$renderDelta** (of +$renderTotalDelta rendered).")
    [void]$sb.AppendLine("- Output skipped frames over the window: **$outputDelta** (of +$outputTotalDelta output).")
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## System-wide CPU (answers the idle-time question)")
[void]$sb.AppendLine("")
$systemRows = @()
if (Test-Path $systemCsv) { $systemRows = @(Import-Csv $systemCsv) }
if ($systemRows.Count -eq 0) {
    [void]$sb.AppendLine("_No system samples (Get-Counter unavailable)._")
} else {
    $sysCpu = @($systemRows | ForEach-Object { if ($_.system_cpu_pct -ne "") { [double]$_.system_cpu_pct } })
    $sysIdle = @($systemRows | ForEach-Object { if ($_.system_idle_pct -ne "") { [double]$_.system_idle_pct } })
    $sysGpu = @($systemRows | ForEach-Object { if ($_.total_gpu_pct -ne "") { [double]$_.total_gpu_pct } })
    $cpuStats = Get-Stats $sysCpu
    $idleStats = Get-Stats $sysIdle
    $gpuStats = Get-Stats $sysGpu
    [void]$sb.AppendLine("| Metric | Median | P95 | Max | Mean | Min | StdDev |")
    [void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|")
    Add-StatsRow $sb "System CPU %" $cpuStats "%"
    Add-StatsRow $sb "System CPU idle %" $idleStats "%"
    Add-StatsRow $sb "Host GPU %" $gpuStats "%"
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Background load (per-tick totals: Firefox, Warudo, VTS)")
[void]$sb.AppendLine("")
$bgRoles = @("firefox", "warudo", "vts")
$bgAny = @($processes | Where-Object { $bgRoles -contains $_.role })
if ($bgAny.Count -eq 0) {
    [void]$sb.AppendLine("_No background load processes detected._")
} else {
    [void]$sb.AppendLine("| Role | Samples | CPU median | CPU p95 | CPU max | GPU median | GPU p95 | WS MB median |")
    [void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|---:|---:|")
    foreach ($role in $bgRoles) {
        $rows = @($processes | Where-Object { $_.role -eq $role })
        if ($rows.Count -eq 0) { continue }
        $cpuStats = Get-Stats @($rows | ForEach-Object { if ($_.cpu_pct -ne "") { [double]$_.cpu_pct } })
        $gpuStats = Get-Stats @($rows | ForEach-Object { if ($_.gpu_sum -ne "") { [double]$_.gpu_sum } })
        $wsStats  = Get-Stats @($rows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } })
        $gpuMed = if ($gpuStats) { "$($gpuStats.Median)%" } else { "-" }
        $gpuP95 = if ($gpuStats) { "$($gpuStats.P95)%" } else { "-" }
        [void]$sb.AppendLine("| $role | $($rows.Count) | $($cpuStats.Median)% | $($cpuStats.P95)% | $($cpuStats.Max)% | $gpuMed | $gpuP95 | $($wsStats.Median) |")
    }
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## App instances (multi-sender stress)")
[void]$sb.AppendLine("")
$instances = @($processes | Where-Object { $_.role -eq "app" -or $_.role -eq "worker" } | Group-Object pid)
if ($instances.Count -eq 0) {
    [void]$sb.AppendLine("_No app or worker samples._")
} else {
    [void]$sb.AppendLine("| Role | PID | Path | Samples | CPU median | CPU p95 | CPU max | GPU median | WS MB median | Threads median |")
    [void]$sb.AppendLine("|---|---:|---|---:|---:|---:|---:|---:|---:|---:|")
    foreach ($group in $instances) {
        $rows = @($group.Group)
        $last = $rows[$rows.Count - 1]
        $cpu = @($rows | ForEach-Object { if ($_.cpu_pct -ne "") { [double]$_.cpu_pct } })
        $gpu = @($rows | ForEach-Object { if ($_.gpu_sum -ne "") { [double]$_.gpu_sum } })
        $ws = @($rows | ForEach-Object { if ($_.ws_mb -ne "") { [double]$_.ws_mb } })
        $threads = @($rows | ForEach-Object { if ($_.threads -ne "") { [double]$_.threads } })
        $cpuStats = Get-Stats $cpu
        $gpuStats = Get-Stats $gpu
        $wsStats = Get-Stats $ws
        $threadStats = Get-Stats $threads
        [void]$sb.AppendLine("| $($last.role) | $($last.pid) | $($last.path) | $($rows.Count) | $($cpuStats.Median) | $($cpuStats.P95) | $($cpuStats.Max) | $($gpuStats.Median) | $($wsStats.Median) | $($threadStats.Median) |")
    }
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Receive cards (live diagnostics JSON)")
[void]$sb.AppendLine("")
$cards = @()
if (Test-Path $cardCsv) { $cards = @(Import-Csv $cardCsv) }
if ($cards.Count -eq 0) {
    [void]$sb.AppendLine("_No card samples. Enable Help -> Record Diagnostics JSON to Log Folder while a card is live, then re-run._")
} else {
    [void]$sb.AppendLine("| Sender | Card indices | fps mean | fps min | fps max | fps stddev | bitrate mean | late_drops delta | reconnects delta | decoder |")
    [void]$sb.AppendLine("|---|---|---:|---:|---:|---:|---:|---:|---:|---|")
    # Group by sender name rather than card index: with several publishers the receiver's
    # card array order can change as cards are added or restarted.
    $cardGroups = @($cards | Group-Object { if ([string]::IsNullOrWhiteSpace($_.sender_name)) { "pid " + $_.pid } else { $_.sender_name } })
    foreach ($group in $cardGroups) {
        $rows = @($group.Group)
        $sender = $group.Name
        $indices = @($rows | ForEach-Object { $_.card } | Sort-Object -Unique) -join ","
        $fps = @($rows | ForEach-Object { if ($_.fps -ne "") { [double]$_.fps } })
        $fpsStats = Get-Stats $fps
        $bitrate = @($rows | ForEach-Object { if ($_.bitrate_kbps -ne "") { [double]$_.bitrate_kbps } })
        $bitrateStats = Get-Stats $bitrate
        $drops = @($rows | ForEach-Object { if ($_.late_drops -ne "") { [double]$_.late_drops } })
        $dropsDelta = "-"
        if ($drops.Count -ge 2) { $dropsDelta = [double]($drops[$drops.Count - 1] - $drops[0]) }
        $reconnects = @($rows | ForEach-Object { if ($_.reconnects -ne "") { [double]$_.reconnects } })
        $reconnectDelta = "-"
        if ($reconnects.Count -ge 2) { $reconnectDelta = [double]($reconnects[$reconnects.Count - 1] - $reconnects[0]) }
        $decoder = ($rows | Select-Object -Last 1).decoder_backend
        if ($null -eq $fpsStats) {
            [void]$sb.AppendLine("| $sender | $indices | - | - | - | - | - | $dropsDelta | $reconnectDelta | $decoder |")
        } else {
            [void]$sb.AppendLine("| $sender | $indices | $($fpsStats.Mean) | $($fpsStats.Min) | $($fpsStats.Max) | $($fpsStats.StdDev) | $($bitrateStats.Mean) | $dropsDelta | $reconnectDelta | $decoder |")
        }
    }
    [void]$sb.AppendLine("")
    $states = @($cards | ForEach-Object { $_.state } | Sort-Object -Unique)
    [void]$sb.AppendLine("- States observed: $($states -join ', ')")
    $errors = @($cards | ForEach-Object { $_.last_error } | Where-Object { $_ } | Sort-Object -Unique)
    if ($errors.Count -gt 0) { [void]$sb.AppendLine("- last_error values: $($errors -join ' | ')") }
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Sender-side cadence (captured app logs)")
[void]$sb.AppendLine("")
if ($sendRows.Count -eq 0) {
    [void]$sb.AppendLine("_No 'Received N frames in last 5s' lines in the captured window. The captured logs may belong to an idle instance, or this build does not emit the capture-cadence line._")
} else {
    [void]$sb.AppendLine("| Log | Windows | fps mean | fps min | fps max | fps stddev |")
    [void]$sb.AppendLine("|---|---:|---:|---:|---:|---:|")
    foreach ($group in @($sendRows | Group-Object log_file)) {
        $fps = @($group.Group | ForEach-Object { [double]$_.fps })
        $stats = Get-Stats $fps
        [void]$sb.AppendLine("| $($group.Name) | $($group.Count) | $($stats.Mean) | $($stats.Min) | $($stats.Max) | $($stats.StdDev) |")
    }
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Artifacts")
[void]$sb.AppendLine("")
foreach ($name in @("processes.csv", "system.csv", "cards.csv", "send-windows.csv", "events.txt", "app-log-tail.txt", "app-logs", "card-logs", "diagnostics")) {
    $path = Join-Path $OutputDir $name
    if (Test-Path -LiteralPath $path) { [void]$sb.AppendLine("- ``$name``") }
}
[void]$sb.AppendLine("")
[void]$sb.AppendLine("## Caveats")
[void]$sb.AppendLine("")
[void]$sb.AppendLine("- The diagnostics JSON refreshes on a timer while a card is live; at ${IntervalSeconds}s sampling a card row can repeat the previous snapshot.")
[void]$sb.AppendLine("- fps is the worker's one-second latch; late_drops and reconnects are cumulative, so the summary reports deltas.")
[void]$sb.AppendLine("- CPU is system-wide percent (100 = all cores); GPU engine sums can exceed 100.")
[void]$sb.AppendLine("- GPU per process is sampled every ${GpuEverySamples} tick(s) and carried forward between samples; total_gpu_pct comes from nvidia-smi every tick. Unsampled ticks are never written as 0.")
[void]$sb.AppendLine("- The capture adds small observer overhead (PowerShell sampling and occasional nvidia-smi).")
Set-Content -Path $summaryMd -Value $sb.ToString() -Encoding utf8

Write-Host ""
Write-Host "Done. Summary: $summaryMd" -ForegroundColor Green
Write-Host "Artifacts:  $OutputDir"

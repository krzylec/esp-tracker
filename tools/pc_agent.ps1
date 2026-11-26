# PC agent for the ESP Tracker "PC" app, no Python needed (Windows PowerShell 5.1 is built in).
# Sends one line per second over the board's USB port:  PC {"cpu":12,"ram":43,...}
# Run it with tools\pc_agent.bat (double click). Options: -DryRun prints the lines instead of sending them.
param([switch]$DryRun, [string]$Port = "")

$ErrorActionPreference = "Stop"
$LhmUrl = "http://localhost:8085/data.json"   # optional LibreHardwareMonitor web server: only used for the CPU temperature

$script:lastPorts = ""
$script:cachedPort = $null
function Find-BoardPortCheap {
    # called every second while waiting: the (slow) PnP query only runs when the set of COM ports changes
    $now = ([System.IO.Ports.SerialPort]::GetPortNames() | Sort-Object) -join ","
    if ($now -ne $script:lastPorts) {
        $script:lastPorts = $now
        $script:cachedPort = if ($now) { Find-BoardPort } else { $null }
    }
    return $script:cachedPort
}

function Find-BoardPort {
    # the board is a USB Serial/JTAG device: VID 303A, PID 1001
    $dev = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
           Where-Object { $_.PNPDeviceID -like 'USB\VID_303A&PID_1001*' -and $_.Name -match '\((COM\d+)\)' } | Select-Object -First 1
    if ($dev -and $dev.Name -match '\((COM\d+)\)') { return $Matches[1] }
    return $null
}

function Open-Board($name) {
    $sp = New-Object System.IO.Ports.SerialPort $name, 115200, 'None', 8, 'One'
    $sp.DtrEnable = $false      # never toggle DTR/RTS: on this chip they can reset the board
    $sp.RtsEnable = $false
    $sp.WriteTimeout = 2000
    $sp.NewLine = "`n"
    $sp.Open()
    return $sp
}

# performance counters are created once and read every second (cheap)
$cpuCtr = New-Object System.Diagnostics.PerformanceCounter "Processor", "% Processor Time", "_Total"
[void]$cpuCtr.NextValue()
$netCtrs = @()
try {
    $cat = New-Object System.Diagnostics.PerformanceCounterCategory "Network Interface"
    foreach ($inst in $cat.GetInstanceNames()) {
        if ($inst -match 'Loopback|isatap|Teredo') { continue }
        $netCtrs += ,@((New-Object System.Diagnostics.PerformanceCounter "Network Interface", "Bytes Sent/sec", $inst),
                       (New-Object System.Diagnostics.PerformanceCounter "Network Interface", "Bytes Received/sec", $inst))
    }
} catch { }
$hostName = $env:COMPUTERNAME.Substring(0, [Math]::Min(20, $env:COMPUTERNAME.Length))
$hasNvidia = [bool](Get-Command nvidia-smi -ErrorAction SilentlyContinue)
$script:diskPct = 0
$script:gpuCache = $null
$script:tempCache = $null

function Get-GpuStats {
    # per-field parsing: one "[N/A]" must not drop the other values; with several GPUs the busiest one is reported
    if (-not $hasNvidia) { return $null }
    try {
        $best = $null
        foreach ($row in (& nvidia-smi --query-gpu=utilization.gpu,temperature.gpu,memory.used,memory.total --format=csv,noheader,nounits 2>$null)) {
            $f = @($row.Split(',') | ForEach-Object { $v = 0.0; if ([double]::TryParse($_.Trim(), [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$v)) { $v } else { $null } })
            if ($f.Count -ne 4) { continue }
            $g = @{ gpu = $null; gtemp = $null; vram = $null }
            if ($null -ne $f[0]) { $g.gpu = [int]$f[0] }
            if ($null -ne $f[1]) { $g.gtemp = [int]$f[1] }
            if ($null -ne $f[2] -and $f[3]) { $g.vram = [int][Math]::Round(100 * $f[2] / $f[3]) }
            if (-not $best -or [int]$g.gpu -gt [int]$best.gpu) { $best = $g }
        }
        return $best
    } catch { return $null }
}

function Find-CpuTemp($node, $path) {
    # only sensors under CPU-named nodes count (a GPU "Temperature" must not be shown as the CPU one); depth-first, first match wins
    $p = "$path/$($node.Text)".ToLower()
    if ($node.Value -match '([\d\.,]+)\s*\S?C' -and $p -match 'cpu package|cpu \(tctl|tdie|core \(tctl|cpu total') {
        return [int][Math]::Round([double]($Matches[1] -replace ',', '.'), [MidpointRounding]::AwayFromZero)
    }
    foreach ($c in @($node.Children)) {
        if (-not $c) { continue }
        $t = Find-CpuTemp $c $p
        if ($null -ne $t) { return $t }
    }
    return $null
}

function Get-CpuTemp {
    try { return Find-CpuTemp (Invoke-RestMethod -Uri $LhmUrl -TimeoutSec 1) "" } catch { return $null }
}

function New-Sample($tick) {
    $os = Get-CimInstance Win32_OperatingSystem
    $totalGb = $os.TotalVisibleMemorySize / 1MB
    $usedGb = ($os.TotalVisibleMemorySize - $os.FreePhysicalMemory) / 1MB
    $up = 0.0; $dn = 0.0
    foreach ($c in $netCtrs) { $up += $c[0].NextValue(); $dn += $c[1].NextValue() }
    if ($tick % 30 -eq 0) {
        $d = New-Object System.IO.DriveInfo "C"
        $script:diskPct = [int][Math]::Round(100 * ($d.TotalSize - $d.AvailableFreeSpace) / $d.TotalSize)
    }
    $s = [ordered]@{
        cpu = [int][Math]::Round($cpuCtr.NextValue()); ram = [int][Math]::Round(100 * $usedGb / $totalGb)
        ramgb = [Math]::Round($usedGb, 1); ramtot = [Math]::Round($totalGb, 1)
        up = [Math]::Round($up / 1024, 1); dn = [Math]::Round($dn / 1024, 1); disk = $script:diskPct; host = $hostName
    }
    if ($tick % 2 -eq 0) { $script:gpuCache = Get-GpuStats; if ($tick % 6 -eq 0) { $script:tempCache = Get-CpuTemp } }
    if ($script:gpuCache) { foreach ($k in 'gpu', 'gtemp', 'vram') { if ($null -ne $script:gpuCache[$k]) { $s[$k] = $script:gpuCache[$k] } } }
    if ($null -ne $script:tempCache) { $s.ctemp = $script:tempCache }
    return "PC " + ($s | ConvertTo-Json -Compress)
}

$sp = $null
$tick = 0
Write-Host "ESP Tracker PC agent (Ctrl+C to stop)"
try {
    while ($true) {
        if (-not $DryRun -and (-not $sp -or -not $sp.IsOpen)) {
            $name = if ($Port) { $Port } else { Find-BoardPortCheap }
            if (-not $name) { $tick++; if ($tick % 60 -eq 1) { Write-Host "waiting for the board on USB..." }; Start-Sleep -Seconds 1; continue }
        }
        try { $line = New-Sample $tick }
        catch {
            # one failing query (WMI, counters) must not stop the agent
            Write-Host "sample failed ($($_.Exception.Message))"
            $tick++; Start-Sleep -Seconds 1; continue
        }
        $tick++
        if ($DryRun) { Write-Host $line }
        else {
            try {
                if (-not $sp -or -not $sp.IsOpen) {
                    $name = if ($Port) { $Port } else { Find-BoardPortCheap }
                    if (-not $name) { if ($tick % 30 -eq 1) { Write-Host "waiting for the board on USB..." }; Start-Sleep -Seconds 1; continue }
                    $sp = Open-Board $name
                    Write-Host "connected to $name"
                }
                $sp.WriteLine($line)
            } catch {
                Write-Host "port lost ($($_.Exception.Message)): retrying"
                try { if ($sp) { $sp.Close(); $sp.Dispose() } } catch { }
                $sp = $null
                Start-Sleep -Seconds 2
                continue
            }
        }
        Start-Sleep -Milliseconds 1000
    }
} finally {
    if ($sp) { try { $sp.Close() } catch { } }
}

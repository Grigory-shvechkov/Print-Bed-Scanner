<#
  Builds (and optionally uploads) the three firmwares.

    .\build.ps1                          compile all three (nano, espA, espB)
    .\build.ps1 espA                     compile only Cam A
    .\build.ps1 espA -Upload -Port COM5  compile and upload Cam A on COM5
    .\build.ps1 -List                    show which COM ports have a board

  Targets: nano, espA, espB, all (default).
  Uses the arduino-cli that comes with the Arduino IDE, so nothing else needs
  installing. Close the Serial Monitor / control page first: only one program
  can use a COM port at a time.
#>
param(
  [ValidateSet('all', 'nano', 'espA', 'espB')]
  [string]$Target = 'all',
  [switch]$Upload,
  [string]$Port,
  [switch]$List
)

$ErrorActionPreference = 'Stop'
$cli = Join-Path $env:LOCALAPPDATA 'Programs\arduino-ide\resources\app\lib\backend\resources\arduino-cli.exe'
if (-not (Test-Path $cli)) {
  $found = Get-Command arduino-cli -ErrorAction SilentlyContinue
  if ($found) { $cli = $found.Source } else { throw "arduino-cli not found. Install the Arduino IDE 2.x." }
}

if ($List) { & $cli board list; exit $LASTEXITCODE }

$fw = $PSScriptRoot
$fwFwd = $fw -replace '\\', '/'
# The ESP sketches share firmware/common/cam_core.h and firmware/wifi_config.h.
# Arduino only looks inside a sketch's own folder, so add both to the include path.
$espFlags = "compiler.cpp.extra_flags=-I$fwFwd/common -I$fwFwd"

$targets = @{
  nano = @{ Dir = "$fw\nano\VCarriageControl"; Fqbn = 'arduino:mbed_nano:nano33ble'; Props = @() }
  espA = @{ Dir = "$fw\espA"; Fqbn = 'esp32:esp32:esp32cam:UploadSpeed=921600'; Props = @('--build-property', $espFlags) }
  espB = @{ Dir = "$fw\espB"; Fqbn = 'esp32:esp32:esp32cam:UploadSpeed=921600'; Props = @('--build-property', $espFlags) }
}
$names = @(if ($Target -eq 'all') { 'nano', 'espA', 'espB' } else { $Target })

if ($Upload -and -not $Port) { throw "Give the COM port for -Upload, e.g. -Port COM5 (see .\build.ps1 -List)" }
if ($Upload -and $names.Count -gt 1) { throw "Upload one board at a time: .\build.ps1 espA -Upload -Port COM5" }

if ($names | Where-Object { $_ -like 'esp*' }) {
  if (-not (Test-Path "$fw\wifi_config.h")) {
    Write-Warning "No firmware\wifi_config.h: the cameras will make their own Wi-Fi network instead of joining yours. Copy wifi_config.example.h to wifi_config.h and fill it in."
  }
}

$sw = [Diagnostics.Stopwatch]::StartNew()

if ($Upload) {
  $n = $names[0]; $t = $targets[$n]
  Write-Host "`n=== $n : compiling and uploading to $Port ===" -ForegroundColor Cyan
  & $cli compile --fqbn $t.Fqbn @($t.Props) --upload -p $Port $t.Dir
  if ($LASTEXITCODE -ne 0) { throw "$n failed (compile error, wrong port, Serial Monitor still open, or ESP not in boot mode)" }
  Write-Host ("$n uploaded in {0:N0} s." -f $sw.Elapsed.TotalSeconds) -ForegroundColor Green
  exit 0
}

# Compile only: build every target AT THE SAME TIME (one background job each),
# so "all" takes about as long as the slowest board instead of the sum.
# Most of an ESP32 build is the final link, which can't be cached, so running
# them side by side is the big win.
$jobs = foreach ($n in $names) {
  $t = $targets[$n]
  Start-Job -Name $n -ArgumentList $cli, $t.Fqbn, $t.Props, $t.Dir -ScriptBlock {
    param($cli, $fqbn, $props, $dir)
    $out = & $cli compile --fqbn $fqbn @($props) $dir 2>&1 | Out-String
    [pscustomobject]@{ Ok = ($LASTEXITCODE -eq 0); Out = $out }
  }
}
Wait-Job $jobs | Out-Null
$failed = @()
foreach ($j in $jobs) {
  $r = Receive-Job $j
  Remove-Job $j
  Write-Host "`n=== $($j.Name) ===" -ForegroundColor Cyan
  if ($r.Ok) {
    ($r.Out -split "`r?`n") | Where-Object { $_ -match 'Sketch uses|Global variables' } | ForEach-Object { Write-Host $_ }
  } else {
    Write-Host $r.Out
    $failed += $j.Name
  }
}
Write-Host ("`nTook {0:N0} s." -f $sw.Elapsed.TotalSeconds)
if ($failed) { throw "Failed to compile: $($failed -join ', ')" }
Write-Host "All compiled." -ForegroundColor Green

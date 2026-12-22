# Build the firmware. Usage:  .\build.ps1                    (Pico / RP2040)
#                             .\build.ps1 -Board pico2       (Pico 2 / RP2350)
#                             .\build.ps1 -FastClock        (RP2040 at its certified 200 MHz)
#                             .\build.ps1 -FastClock -Ram   (... and run from RAM)
#        add -DeviceTest to build the hardware tests instead (test/device_test.c)
#        ..\release.ps1 uses -BuildDir to keep its builds apart from these
param(
    [string]$Board = "pico",
    [switch]$FastClock,
    [switch]$Ram,
    [switch]$DeviceTest,
    [string]$BuildDir = $(if ($Board -eq "pico") { "build" } else { "build-$Board" }),
    [string]$SdkPath = $(if ($env:PICO_SDK_PATH) { $env:PICO_SDK_PATH } else { "C:/tools/pico-sdk" }),
    [string]$ToolchainBin = "C:/tools/arm-gnu-toolchain-14.3.rel1/bin",
    [string]$PicotoolDir = "$env:USERPROFILE/.pico-sdk/picotool/2.2.0-a4/picotool"
)
$ErrorActionPreference = "Stop"
$env:PATH = "$ToolchainBin;$env:PATH"
$target = if ($DeviceTest) { "device_test" } else { "pico_stream" }

$cfg = @("-B", $buildDir, "-G", "Ninja", "-DPICO_SDK_PATH=$SdkPath", "-DPICO_BOARD=$Board",
         "-DPICO_STREAM_FAST_CLOCK=$(if ($FastClock) { 'ON' } else { 'OFF' })",
         "-DPICO_STREAM_RUN_FROM_RAM=$(if ($Ram) { 'ON' } else { 'OFF' })")
if (Test-Path "$PicotoolDir/picotoolConfig.cmake") { $cfg += "-Dpicotool_DIR=$PicotoolDir" }

Push-Location $PSScriptRoot
try {
    cmake @cfg
    if ($LASTEXITCODE) { throw "cmake configure failed" }
    cmake --build $buildDir --target $target
    if ($LASTEXITCODE) { throw "build failed" }
    Write-Host "OK: $PSScriptRoot\$buildDir\$target.uf2"
} finally {
    Pop-Location
}

# Make the zip for a GitHub release:  .\release.ps1
# Builds every firmware variant from scratch and writes dist/pico-stream-<version>.zip.
# The version is the one in firmware/CMakeLists.txt; the tag must be v<version>.
#Requires -Version 7
param(
    [switch]$AllowDirty,  # for trying the script: accept uncommitted changes
    [string]$Picotool = "$env:USERPROFILE/.pico-sdk/picotool/2.2.0-a4/picotool/picotool.exe"
)
$ErrorActionPreference = "Stop"
$repoUrl = "https://github.com/Shannon-toppo/pico-stream"

$variants = @(
    @{ Name = "pico-200mhz"; Board = "pico"; Options = @{ FastClock = $true; Ram = $true } }
    @{ Name = "pico-125mhz"; Board = "pico"; Options = @{} }
    @{ Name = "pico2-untested"; Board = "pico2"; Options = @{} }  # never run on a real Pico 2
)
# Everything that is compiled into the .uf2 files.
$licenses = @(
    @("pico-stream (firmware and stream.py)", "LICENSE"),
    @("JPEG decoder of pico-stream (jpeg420.c, jpeg420_m0.S): modified from`nbitbank2/JPEGDEC, Copyright 2020 BitBank Software, Inc.", "LICENSES/JPEGDEC-Apache-2.0.txt"),
    @("Raspberry Pi Pico SDK", "LICENSES/pico-sdk-BSD-3-Clause.txt"),
    @("printf in the Pico SDK", "LICENSES/printf-MIT.txt"),
    @("TinyUSB", "LICENSES/TinyUSB-MIT.txt"),
    @("newlib (C library)", "LICENSES/newlib.txt")
)

Push-Location $PSScriptRoot
try {
    if (-not $AllowDirty -and (git status --porcelain)) { throw "uncommitted changes: commit them first (or -AllowDirty to try)" }
    if ((Get-Content firmware/CMakeLists.txt -Raw) -notmatch 'project\(pico_stream VERSION ([\d.]+)') { throw "no version in firmware/CMakeLists.txt" }
    $version = $Matches[1]
    $root = "dist/pico-stream-$version"
    if (Test-Path $root) { Remove-Item $root -Recurse -Force }
    New-Item -ItemType Directory "$root/firmware", "$root/host" | Out-Null

    foreach ($v in $variants) {
        $buildDir = "build-release-$($v.Name)"
        if (Test-Path "firmware/$buildDir") { Remove-Item "firmware/$buildDir" -Recurse -Force }
        $options = $v.Options
        & ./firmware/build.ps1 -Board $v.Board -BuildDir $buildDir @options | Out-Host
        $uf2 = "$root/firmware/pico_stream-$version-$($v.Name).uf2"
        Copy-Item "firmware/$buildDir/pico_stream.uf2" $uf2
        $info = (& $Picotool info -a $uf2) -join "`n"
        if ($info -notmatch "version: +$([regex]::Escape($version))\s" -or $info -notmatch "pico_board: +$($v.Board)\s") {
            throw "$uf2 has the wrong version or board:`n$info"
        }
    }

    Copy-Item host/stream.py, host/requirements.txt "$root/host"
    # The links of the README point into the repository, which is not in the zip.
    $readme = (Get-Content README.md -Raw) -replace '\]\((?!https?:|#)', "]($repoUrl/blob/v$version/"
    [IO.File]::WriteAllText("$PWD/$root/README.md", $readme)
    $text = foreach ($l in $licenses) { "=" * 78; $l[0]; "=" * 78; ""; (Get-Content $l[1] -Raw).TrimEnd(); ""; "" }
    [IO.File]::WriteAllText("$PWD/$root/LICENSES.txt", (($text -join "`n") -replace "`r`n", "`n"))

    Compress-Archive $root "$root.zip" -Force
    Write-Host "OK: $PSScriptRoot\dist\pico-stream-$version.zip  (tag: v$version)"
} finally {
    Pop-Location
}

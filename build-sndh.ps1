param([string]$Output = "SNDHPaula")

$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
$bin=$env:AMIGA_GCC_BIN
if (!$bin) { throw "Set AMIGA_GCC_BIN to the AmigaPorts toolchain bin directory." }
$env:Path="$bin;$env:Path"
& "$bin\m68k-amigaos-gcc.exe" -m68060 -O3 -flto -Wall -mcrt=nix20 -c src/sndh_paula.c -o sndh_paula.o
if ($LASTEXITCODE) {exit $LASTEXITCODE}
& "$bin\m68k-amigaos-gcc.exe" -m68060 -O3 -flto -Wall -mcrt=nix20 -c src/sndh_gui.c -o sndh_gui.o
if ($LASTEXITCODE) {exit $LASTEXITCODE}
$sources=Get-ChildItem AtariAudio/src -Filter *.cpp -Recurse | ForEach-Object FullName
& "$bin\m68k-amigaos-g++.exe" -m68060 -O3 -flto -DNDEBUG -DST060_MUSASHI_NO_BUS_ERROR -DST060_PCM_PROFILE -mcrt=nix20 -I AtariAudio/src -o $Output src/sndh_main.cpp sndh_paula.o sndh_gui.o @sources -lamiga
exit $LASTEXITCODE

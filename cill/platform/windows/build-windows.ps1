# Local Windows build front-end for the Cill Swift frontend.
# Run AFTER scripts/build-backend.sh in MSYS2 CLANG64 (it produces
# build/objs/*.obj, build/libcurl.lib, build/winpthread.lib,
# build/mingwex.lib, build/libgcc.lib, build/sqlite3.lib).
# Prerequisites: Visual Studio 2022 (C++ tools + Windows SDK),
# Swift for Windows (winget Swift.Toolchain or swift.org installer),
# Rust MSVC target (rustup target add x86_64-pc-windows-msvc).
# Steps: stage full SDK ucrt.lib, cargo-build flint_std (MSVC),
# swift build -c release, build+run the ABI check with lld-link.
$ErrorActionPreference = 'Continue'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\\..\\..')).Path
$winDir = $PSScriptRoot
$buildDir = Join-Path $winDir 'build'
New-Item -ItemType Directory -Force $buildDir | Out-Null

# 1) Full SDK ucrt.lib (Swift stub ucrt.lib lacks __imp_vfprintf).
$sdkLib = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\Lib\*\ucrt\x64\ucrt.lib' | Sort-Object FullName -Descending | Select-Object -First 1
if (-not $sdkLib) { throw 'ucrt.lib not found under Windows Kits 10 Lib' }
Copy-Item $sdkLib.FullName (Join-Path $buildDir 'ucrt.lib') -Force
Write-Host "staged ucrt.lib from $($sdkLib.FullName)"

# 2) Rust flint_std (MSVC staticlib -> build/flint_std.lib).
$env:RUSTFLAGS = "-L native=$buildDir"
cargo build --release --manifest-path (Join-Path $root 'runtime/rust/Cargo.toml') --target x86_64-pc-windows-msvc 2>&1 | Tee-Object -FilePath (Join-Path $buildDir 'cargo-flint-std.log')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Copy-Item (Join-Path $root 'runtime/rust/target/x86_64-pc-windows-msvc/release/flint_std.lib') (Join-Path $buildDir 'flint_std.lib') -Force

# 3) Swift frontend.
Push-Location $winDir
swift build -c release 2>&1 | Tee-Object -FilePath (Join-Path $buildDir 'swift-build.log')
$swiftRc = $LASTEXITCODE
Pop-Location
if ($swiftRc -ne 0) { exit $swiftRc }
$exe = Join-Path $winDir '.build/release/CillWindowsApp.exe'
if (-not (Test-Path $exe)) { throw "expected executable not found: $exe" }
Write-Host "built $exe"

# 4) ABI check (lld-link: MSVC link.exe rejects MinGW COMDAT sections).
New-Item -ItemType Directory -Force (Join-Path $buildDir 'abi-check') | Out-Null
$objs = @('mingw_shim','cill_backend','runtime','flint_aegis','flint_util','flint_net','sqlite3') | ForEach-Object { Join-Path $buildDir "objs/$_.obj" }
$libs = @('flint_std.lib','libcurl.lib','winpthread.lib','mingwex.lib','libgcc.lib','ucrt.lib') | ForEach-Object { Join-Path $buildDir $_ }
clang-cl /O2 -fuse-ld=lld "/Fe:$(Join-Path $buildDir 'abi-check.exe')" "/I$(Join-Path $root 'cill/ABI')" (Join-Path $winDir 'tests/abi-check.c') $objs $libs ws2_32.lib ntdll.lib bcrypt.lib crypt32.lib secur32.lib advapi32.lib iphlpapi.lib wldap32.lib msvcrt.lib ucrt.lib 2>&1 | Tee-Object -FilePath (Join-Path $buildDir 'abi-check-build.log')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& (Join-Path $buildDir 'abi-check.exe') (Join-Path $buildDir 'abi-check') 2>&1 | Tee-Object -FilePath (Join-Path $buildDir 'abi-check-run.log')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host 'build-windows ok: run tests/run-tests.ps1 for window/GUI/WebView2 runtime tests'

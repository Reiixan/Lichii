# SPDX-License-Identifier: GPL-3.0-or-later

# Installs the pinned LLVM release that the Windows CI jobs compile with (clang-cl, lld-link,
# llvm-lib, llvm-readobj, llvm-rc, llvm-mt) and exports its location as LLVM_ROOT for later steps.
# When a cached minimal installation is already present in RUNNER_TEMP/llvm, it is verified and
# reused directly. On a cache miss, the checksum-pinned installer is unpacked and pruned to only
# the binaries and clang resource directory CI needs (~80 MB compressed in the Actions cache).

$ErrorActionPreference = 'Stop'

$version = '22.1.8'
$sha256 = '16e5709785fef73c854646241c4a92c5cd574318d1b33c63330dd7721903e55c'

$root = Join-Path $env:RUNNER_TEMP 'llvm'
$clangCl = Join-Path $root 'bin/clang-cl.exe'

if (Test-Path $clangCl -PathType Leaf) {
    $reported = & $clangCl --version
    $reported
    if ($reported -match "clang version $([regex]::Escape($version))") {
        "LLVM_ROOT=$($root.Replace('\', '/'))" | Out-File -Append -Encoding utf8 $env:GITHUB_ENV
        return
    }
    Remove-Item -Recurse -Force $root
}

$installer = Join-Path $env:RUNNER_TEMP 'llvm.exe'
$url = "https://github.com/llvm/llvm-project/releases/download/llvmorg-$version/LLVM-$version-win64.exe"
if (Get-Command curl.exe -ErrorAction SilentlyContinue) {
    & curl.exe -fsSL --retry 3 --retry-delay 2 -o $installer $url
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to download LLVM installer (curl exit $LASTEXITCODE)"
    }
} else {
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest -OutFile $installer $url
}

if ((Get-FileHash -Algorithm SHA256 $installer).Hash -ne $sha256) {
    throw 'LLVM installer checksum mismatch'
}

$stage = Join-Path $env:RUNNER_TEMP 'llvm-full'
if (Test-Path $stage) {
    Remove-Item -Recurse -Force $stage
}
Start-Process -Wait -FilePath $installer -ArgumentList '/S', "/D=$stage"
Remove-Item -Force $installer

New-Item -ItemType Directory -Force (Join-Path $root 'bin') | Out-Null
New-Item -ItemType Directory -Force (Join-Path $root 'lib') | Out-Null

$keepBins = @(
    'clang-cl.exe',
    'lld-link.exe',
    'llvm-lib.exe',
    'llvm-readobj.exe',
    'llvm-rc.exe',
    'llvm-mt.exe',
    'llvm-cvtres.exe'
)
foreach ($bin in $keepBins) {
    $src = Join-Path $stage "bin/$bin"
    if (Test-Path $src -PathType Leaf) {
        Move-Item $src (Join-Path $root "bin/$bin")
    }
}
Get-ChildItem (Join-Path $stage 'bin') -Filter '*.dll' -ErrorAction SilentlyContinue | ForEach-Object {
    Move-Item $_.FullName (Join-Path $root "bin/$($_.Name)")
}
Move-Item (Join-Path $stage 'lib/clang') (Join-Path $root 'lib/clang')
Remove-Item -Recurse -Force $stage

$reported = & $clangCl --version
$reported
if (-not ($reported -match "clang version $([regex]::Escape($version))")) {
    throw "Unexpected clang-cl: $reported"
}
foreach ($tool in 'lld-link.exe', 'llvm-lib.exe', 'llvm-readobj.exe') {
    if (-not (Test-Path (Join-Path $root "bin/$tool") -PathType Leaf)) {
        throw "Missing expected LLVM tool: $tool"
    }
}
"LLVM_ROOT=$($root.Replace('\', '/'))" | Out-File -Append -Encoding utf8 $env:GITHUB_ENV

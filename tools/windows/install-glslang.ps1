# SPDX-License-Identifier: GPL-3.0-or-later

# Installs the standalone Khronos glslang shader compiler on Windows CI runners (13 MB) instead of
# the full 300+ MB LunarG Vulkan SDK installer, since Windows builds bundle Vulkan headers and
# utility libraries via CPM and only need glslangValidator.exe to compile host GLSL shaders.

$ErrorActionPreference = 'Stop'

$version = '16.7.0'
$sha256 = '33ac52645145fe2f31f4d7bd451d9b5b8843a38d43efb8945aab49cc9fe28ae1'
$root = Join-Path $env:RUNNER_TEMP "glslang-$version"
$binDir = Join-Path $root 'bin'
$validator = Join-Path $binDir 'glslangValidator.exe'

if (-not (Test-Path $validator -PathType Leaf)) {
    $zip = Join-Path $env:RUNNER_TEMP 'glslang.zip'
    $url = "https://github.com/KhronosGroup/glslang/releases/download/$version/glslang-$version-windows-x86_64-release.zip"
    if (Get-Command curl.exe -ErrorAction SilentlyContinue) {
        & curl.exe -fsSL --retry 3 --retry-delay 2 -o $zip $url
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to download glslang archive (curl exit $LASTEXITCODE)"
        }
    } else {
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -OutFile $zip $url
    }

    $actual = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
    if ($actual -ne $sha256) {
        throw "glslang archive checksum mismatch: got $actual, expected $sha256"
    }

    Expand-Archive -Force $zip -DestinationPath $root
    Remove-Item -Force $zip

    $glslang = Join-Path $binDir 'glslang.exe'
    if (-not (Test-Path $glslang -PathType Leaf)) {
        throw "Expected $glslang in glslang archive"
    }
    Copy-Item $glslang $validator
}

& $validator --version
$binDir | Out-File -Append -Encoding utf8 $env:GITHUB_PATH

# Sanitizer runtime environment: put MSVC/SDK DLL dirs on PATH in THIS pwsh session.
# Usage (same pwsh session as build/test):
#   Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
#   . tools/ci/sanitizer_env.ps1
#   ctest --preset asan
# Missing PATH can make the Windows loader show a "DLL not found" dialog.
# This script fails fast instead (no popup).

$msvcBin = 'D:\Apps\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.52.37025\bin\Hostx64\x64'
$sdkBin = 'D:\Windows Kits\10\bin\10.0.26100.0\x64'

$asanDll = Join-Path $msvcBin 'clang_rt.asan_dynamic-x86_64.dll'
if (-not (Test-Path -LiteralPath $asanDll)) {
    Write-Error "sanitizer_env: ASan runtime not found: $asanDll"
    exit 1
}
if (-not (Test-Path -LiteralPath $msvcBin)) {
    Write-Error "sanitizer_env: MSVC bin not found: $msvcBin"
    exit 1
}

# Idempotent: do not append duplicates.
$parts = $env:PATH -split ';'
if ($parts -notcontains $msvcBin) { $env:PATH = "$msvcBin;$env:PATH" }
if ((Test-Path -LiteralPath $sdkBin) -and ($parts -notcontains $sdkBin)) {
    $env:PATH = "$sdkBin;$env:PATH"
}

Write-Verbose "sanitizer_env: PATH contains $msvcBin and $sdkBin"
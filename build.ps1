#requires -Version 7.2
param(
    [ValidateSet('test','build','run')][string]$Action = 'test',
    [string]$Toolchain,
    [string]$Compiler = 'xtsc',
    [ValidateSet('hello','island','tiles')][string]$Example = 'hello',
    [switch]$Warp
)

$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'The Windows backend needs Windows x64.' }
$exe = Get-Item -LiteralPath (Get-Command $Compiler -CommandType Application).Source
if ($exe.LinkType) { $exe = $exe.ResolveLinkTarget($true) }
if (-not $Toolchain) { $Toolchain = Join-Path $exe.Directory.Parent.FullName 'toolchain' }
$Toolchain = (Resolve-Path -LiteralPath $Toolchain).Path
$libs = Join-Path $Toolchain 'x86_64-w64-mingw32/lib'

function Invoke-XFrameBuild([string]$Source, [string]$Name, [string[]]$Options, [string[]]$Bridge, [switch]$Canvas) {
    $output = "build/$Name.exe"
    $flags = @($Source, '--no-cache', '-o', $output) + $Options
    foreach ($file in $Bridge) { $flags += @('--link', $file) }
    if ($Canvas) {
        foreach ($lib in 'd2d1', 'dwrite', 'gdi32') {
            $flags += @('--link', (Resolve-Path -LiteralPath "$libs/lib$lib.a").Path)
        }
    }
    & $exe.FullName @flags
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $Source ($LASTEXITCODE). XFrame tests and examples require xtsc Windows v120 or later (ReadonlyPtr)." }
    if ($Action -eq 'test') {
        $dump = Join-Path $Toolchain 'bin/llvm-objdump.exe'
        $imports = & $dump -p $output
        if ($LASTEXITCODE -ne 0) { throw "Could not inspect $output" }
        foreach ($lib in 'd2d1', 'dwrite', 'gdi32') {
            $linked = [bool]($imports -match "DLL Name:\s+$lib\.dll\s*$")
            if ($linked -ne [bool]$Canvas) { throw "Unexpected $lib dependency state for $Name" }
        }
        if ($imports -match 'DLL Name:\s+(d3d11|d3dcompiler_\d+|dxgi)\.dll\s*$') {
            throw "Unexpected static GPU dependency for $Name"
        }
    }
    if ($Action -ne 'build') {
        & "./$output"
        if ($LASTEXITCODE -ne 0) { throw "$Name exited with $LASTEXITCODE" }
    }
}

Push-Location $PSScriptRoot
try {
    [void][IO.Directory]::CreateDirectory((Join-Path $PSScriptRoot 'build'))
    if ($Action -eq 'test') {
        ./tests/pointer_abi.ps1 -Compiler $exe.FullName -Toolchain $Toolchain
        Invoke-XFrameBuild 'tests/window.xts' 'window' @()
        Invoke-XFrameBuild 'tests/unsupported.xts' 'unsupported' @('--feature','noBackend')
        Invoke-XFrameBuild 'tests/graphics.xts' 'pixels-debug' @() 'tests/pixels.c' -Canvas
        Invoke-XFrameBuild 'tests/graphics.xts' 'pixels-release' @('--release') 'tests/pixels.c' -Canvas
        Invoke-XFrameBuild 'tests/layers.xts' 'layers' @('--release') 'tests/layers.c' -Canvas
        Invoke-XFrameBuild 'examples/hello.xts' 'smoke' @('--release','--feature','smoke') 'src/win/graphics.c' -Canvas
        Invoke-XFrameBuild 'tests/gpuUnsupported.xts' 'gpu-none' @('--feature','noBackend')
        Invoke-XFrameBuild 'tests/gpu.xts' 'gpu-debug' @() 'tests/gpu_probe.c'
        Invoke-XFrameBuild 'tests/gpu.xts' 'gpu-release' @('--release') 'tests/gpu_probe.c'
        Invoke-XFrameBuild 'tests/batches.xts' 'batches' @('--release') 'bench/batch_probe.c'
        foreach ($demo in 'island','tiles') {
            Invoke-XFrameBuild "examples/$demo.xts" "$demo-smoke" @('--release','--feature','smoke','--feature','warp') 'src/win/gpu.c'
        }
        Invoke-XFrameBuild 'tests/mixed.xts' 'mixed' @('--release') @('src/win/graphics.c','src/win/gpu.c') -Canvas
    } elseif ($Example -ne 'hello') {
        $options = @('--release')
        if ($Warp) { $options += @('--feature','warp') }
        Invoke-XFrameBuild "examples/$Example.xts" $Example $options 'src/win/gpu.c'
    } else {
        Invoke-XFrameBuild 'examples/hello.xts' 'hello' @('--release') 'src/win/graphics.c' -Canvas
    }
} finally {
    Pop-Location
}

#requires -Version 7.2
# Compile the declarations from XTS alongside the actual C definitions. This
# catches mismatches even when a writable pointer can be passed as read-only.
param([Parameter(Mandatory)][string]$Compiler, [Parameter(Mandatory)][string]$Toolchain)
$ErrorActionPreference = 'Stop'

function Test-XFramePointerAbi([string]$Entry, [string]$Source, [string[]]$Prefixes) {
    $flags = @('-std=c11','-fsyntax-only')
    foreach ($prefix in $Prefixes) {
        $header = "build/$prefix.imports.h"
        & $Compiler $Entry --release --no-cache --emit=import-header --import-prefix $prefix -o $header
        if ($LASTEXITCODE -ne 0) { throw "Cannot generate $header. XFrame requires xtsc Windows v120 or later (ReadonlyPtr)." }
        if (!(Select-String -LiteralPath $header -SimpleMatch " $prefix(" -Quiet)) { throw "Missing import for $prefix" }
        $flags += @('-include',$header)
    }
    & "$Toolchain/bin/clang.exe" @flags $Source
    if ($LASTEXITCODE -ne 0) { throw "XTS and C pointer declarations disagree in $Source" }
}

Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    [void][IO.Directory]::CreateDirectory("$pwd/build")
    Test-XFramePointerAbi 'tests/layers.xts' 'tests/layers.c' @('xf_frame','xf_upload','same_frame')
    Test-XFramePointerAbi 'src/win/gpu.xts' 'src/win/gpu.c' @('xf_gpu_draw','xf_gpu_set_instance','xf_gpu_shader_error')
    if (!(Select-String -LiteralPath 'build/xf_gpu_draw.imports.h' -SimpleMatch ' xf_gpu_draw_batch(' -Quiet)) {
        throw 'Missing batch draw declaration in xf_gpu_draw imports'
    }
    Write-Host 'XFrame pixel, matrix and writable shader error declarations match C.'
} finally { Pop-Location }

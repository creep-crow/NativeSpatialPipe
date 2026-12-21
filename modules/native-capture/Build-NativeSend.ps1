$ErrorActionPreference='Stop'
$root=(Resolve-Path "$PSScriptRoot/../..").Path
$clang=Join-Path (& "$root/tools/Resolve-LlvmBin.ps1" -Root $root -Tool 'clang.exe') 'clang.exe'
$out=Join-Path $root 'build/native-send'
New-Item -ItemType Directory -Force -Path $out|Out-Null
& $clang -O2 -shared -Wall -Wextra "$PSScriptRoot/Native-Send.c" -o "$out/nsp_native_send.dll" -ladvapi32
if($LASTEXITCODE){throw 'Native send build failed'}

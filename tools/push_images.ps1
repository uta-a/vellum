<#
.SYNOPSIS
  tools/out/*.png を Quest に転送し、vellum を再起動する。
.PARAMETER Clean
  転送前にデバイス上の images ディレクトリを削除する。
#>
[CmdletBinding()]
param(
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'

$Package = 'dev.uta.vellum'
$Activity = 'dev.uta.vellum/android.app.NativeActivity'
$RemoteDir = "/sdcard/Android/data/$Package/files/images"
$LocalDir = Join-Path $PSScriptRoot 'out'

# 単純関数 + $args にする (advanced function だと -p / -n が共通パラメーターと衝突する)
function Invoke-Adb {
    & adb @args
    if ($LASTEXITCODE -ne 0) {
        throw "adb $($args -join ' ') failed (exit $LASTEXITCODE)"
    }
}

if (-not (Get-Command adb -ErrorAction SilentlyContinue)) {
    throw 'adb が見つかりません。PATH を確認してください。'
}

$files = @(Get-ChildItem -Path $LocalDir -Filter '*.png' -File -ErrorAction SilentlyContinue)
if ($files.Count -eq 0) {
    throw "$LocalDir に PNG がありません。先に make_test_images.py を実行してください。"
}

if ($Clean) {
    Write-Host "Removing $RemoteDir"
    Invoke-Adb shell rm -rf $RemoteDir
}

Invoke-Adb shell mkdir -p $RemoteDir

foreach ($f in $files) {
    Write-Host "push $($f.Name)"
    Invoke-Adb push $f.FullName "$RemoteDir/$($f.Name)"
}

Invoke-Adb shell am force-stop $Package
Invoke-Adb shell am start -n $Activity

Write-Host "Pushed $($files.Count) file(s) to $RemoteDir"

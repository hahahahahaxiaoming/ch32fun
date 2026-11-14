param(
    [Parameter(Mandatory)][ValidateSet('daplink', 'uart', 'rs485')][string]$Mode,
    [switch]$ValidateOnly,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$app = & (Join-Path $PSScriptRoot 'flash_wch_isp.ps1') -Mode $Mode -ValidateOnly
if ($ValidateOnly) { exit 0 }

$userDirectory = Split-Path $PSScriptRoot -Parent
$minichlink = Join-Path $userDirectory '..\minichlink\minichlink.exe'
if (!(Test-Path -LiteralPath $minichlink -PathType Leaf)) {
    throw "Missing $minichlink. Build minichlink first."
}

$flashArgs = @('-C', 'b003boot', '-w', $app.Path, '0x1000', '-b')
if ($DryRun) {
    Write-Host "`"$minichlink`" -C b003boot -w `"$($app.Path)`" 0x1000 -b"
    exit 0
}

Write-Host 'Writing APP. Only the target board should be in HID Boot mode.'
& $minichlink @flashArgs
exit $LASTEXITCODE

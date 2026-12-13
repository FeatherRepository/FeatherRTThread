<#
.SYNOPSIS
    Regenerates the Device Configurator output for the board design.

.DESCRIPTION
    The Smart I/O I2S route of `sound2` needs three design-time connections
    (the port 11 Smart I/O instance, the SCB6 SPI instance and the nets
    between them).  They are already in design.modus, but the generated code
    in `GeneratedSource/` still predates that change, and the Smart I/O chip
    terminals have no runtime register that could replace the generated
    configuration.  This script regenerates the code.

    It needs the Infineon device database and the ModusToolbox base tools:

      * the device database is a checkout of https://github.com/Infineon/device-db
      * the base tools are the `hardware-config-server` and `mtbquery`
        directories of a ModusToolbox installation (`tools_3.x`)

    Example:

      $env:MTB_TOOLS_DIR = 'C:\Infineon\Tools\ModusToolbox\tools_3.9'
      .\generate-config.ps1 -DeviceDb 'D:\Develop\Edgi-Talk\official-resources\sdk\device-db'
#>
[CmdletBinding()]
param(
    [string]$DeviceDb = 'D:\Develop\Edgi-Talk\official-resources\sdk\device-db',
    [string]$ToolsDir = $env:MTB_TOOLS_DIR,
    [string]$OutputDir = '',
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$design = Join-Path $repoRoot 'projects\libs\TARGET_APP_KIT_PSE84_EVAL_EPC2\config\design.modus'
$dsl = Join-Path $repoRoot 'libraries\components\mtb-device-support-pse8xxgp\props.json'
$cli = Join-Path $PSScriptRoot 'device-configurator-cli.exe'

if (-not (Test-Path $design)) { throw "design not found: $design" }
if (-not (Test-Path $cli)) { throw "device-configurator-cli not found: $cli" }
if (-not (Test-Path (Join-Path $DeviceDb 'props.json'))) {
    throw "device database not found: $DeviceDb (clone https://github.com/Infineon/device-db)"
}
if (-not $ToolsDir) {
    throw "pass -ToolsDir or set MTB_TOOLS_DIR to the ModusToolbox tools_3.x directory"
}
if (-not (Test-Path $ToolsDir)) { throw "tools directory not found: $ToolsDir" }

if (-not $OutputDir) {
    $OutputDir = Join-Path $repoRoot 'projects\FeatherTalk_M55\libs\TARGET_APP_KIT_PSE84_EVAL_EPC2\config\GeneratedSource'
}

$env:MTB_TOOLS_DIR = $ToolsDir
$library = "$DeviceDb\props.json,$dsl"

Write-Host "design : $design"
Write-Host "output : $OutputDir"
Write-Host "tools  : $ToolsDir"
Write-Host "library: $library"

if ($DryRun) { return }

& $cli --build $design --output-dir $OutputDir --library $library
if ($LASTEXITCODE -ne 0) {
    throw "device-configurator-cli failed with exit code $LASTEXITCODE"
}

$smartio = Join-Path $OutputDir 'cycfg_smartio.c'
if (Test-Path $smartio) {
    Write-Host "OK: $smartio was generated"
} else {
    Write-Warning "no cycfg_smartio.c in the output - the Smart I/O personality is still missing"
}

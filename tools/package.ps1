#requires -Version 7.0
param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
$stage = (Resolve-Path -LiteralPath $Source).Path
$archive = [IO.Path]::GetFullPath($Destination)
if ([IO.Path]::GetDirectoryName($archive) -ne [IO.Path]::GetDirectoryName($stage) -or
    -not (Test-Path -LiteralPath (Join-Path $stage '盒子助手.exe') -PathType Leaf)) {
    throw '请通过 CPack 从助手的临时安装目录打包。'
}
[IO.Compression.ZipFile]::CreateFromDirectory(
    $stage, $archive, [IO.Compression.CompressionLevel]::Optimal, $false, [Text.Encoding]::UTF8)

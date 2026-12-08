# Builds the portable NODIX OptiScaler from the command line, exactly as Visual
# Studio's Publish button does: both use Properties\PublishProfiles\FolderProfile.pubxml.
# One self-contained .exe, named with its version (<Version> in the .fsproj),
# into .\dist. It carries no OptiScaler: the app downloads each OptiScaler
# version from the GitHub releases (.rar).
#
#   powershell -ExecutionPolicy Bypass -File publish.ps1

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$project = Join-Path $root 'NODIX OPTICSALER\NODIX OPTICSALER.fsproj'

dotnet publish $project -p:PublishProfile=FolderProfile
if ($LASTEXITCODE -ne 0) { throw "dotnet publish failed" }

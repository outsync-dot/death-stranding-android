# Recompile your own copy of Death Stranding Director's Cut for the Android app.
#   Recompile.bat [-Game <folder with ds.exe>] [-Out <folder>] [-Device new|older]
param([string]$Game, [string]$Out, [ValidateSet('new', 'older')][string]$Device, [string[]]$BuildArgs = @(), [string[]]$ToolArgs = @())
$root = Split-Path -Parent $PSScriptRoot

function Find-Game {
    $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
    if (-not $steam) { return }
    $libs = @($steam)
    $vdf = Join-Path $steam 'steamapps\libraryfolders.vdf'
    if (Test-Path $vdf) { $libs += [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"') | ForEach-Object { $_.Groups[1].Value -replace '\\\\', '\' } }
    foreach ($l in $libs) {
        $d = Join-Path $l 'steamapps\common\DEATH STRANDING DIRECTORS CUT'
        if (Test-Path (Join-Path $d 'ds.exe')) { return (Resolve-Path $d).Path }
    }
}

Write-Host "`nThis turns the code of your own copy of Death Stranding Director's Cut into ARM code for your Android device."
Write-Host "The result contains the game's code: keep it on your own devices and do not share it.`n"
if (-not (Get-Command docker -ErrorAction SilentlyContinue)) { Write-Host 'Docker Desktop is needed. Get it from https://www.docker.com/products/docker-desktop, start it, and run this again.'; exit 1 }
$null = cmd /c 'docker info >nul 2>&1'
if ($LASTEXITCODE) { Write-Host 'Docker Desktop is not running. Start it, wait until it says it is running, and run this again.'; exit 1 }
$asked = -not $Game
if (-not $Game) { $Game = Find-Game }
if (-not $Game) { $Game = (Read-Host 'Folder with ds.exe').Trim('"') }
if (-not (Test-Path -LiteralPath (Join-Path $Game 'ds.exe'))) { Write-Host "There is no ds.exe in: $Game"; exit 1 }
Write-Host "Game: $Game"
if (-not $Device) {
    $Device = 'new'
    if ($asked) { if ((Read-Host 'Device: press Enter for Snapdragon 8 Gen 1 or newer, or type 2 for an older one') -eq '2') { $Device = 'older' } }
}
if (-not $Out) { $Out = Join-Path $root 'out\recompiled' }
$Out = (New-Item -ItemType Directory -Force $Out).FullName

Write-Host "`nPreparing the tools (the first time downloads about 2 GB)..."
docker build -t ds-recompile -f (Join-Path $root 'docker\recompile\Dockerfile') @BuildArgs $root
if ($LASTEXITCODE) { Write-Host 'The tools could not be prepared. Check the internet connection and the message above.'; exit 1 }
Write-Host 'Recompiling. This takes 10 to 60 minutes and uses most of the PC.'
docker run --rm --mount "type=bind,source=$Game,target=/game,readonly" --mount "type=bind,source=$Out,target=/out" ds-recompile --device $Device @ToolArgs
if ($LASTEXITCODE) { exit 1 }
Write-Host "`nCopy this file to your device, then tap Import Recompiled Code in the app:`n$(Join-Path $Out 'ds-recompiled.zip')"

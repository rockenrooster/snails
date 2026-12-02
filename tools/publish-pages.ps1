# Publishes the browser build (build\web\site) to GitHub Pages: the gh-pages branch of
# rockenrooster/snails, served at https://rockenrooster.github.io/snails/ (the owner, 2026-12-01:
# bundle the game files into the public web build).  Only the built site is pushed, not the
# source.  Each publish is one commit on top of the branch (no force push).
#   tools\publish-pages.ps1 [-Build]
param([switch]$Build)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if ($Build) { & "$PSScriptRoot\build-web.ps1" }
$site = Join-Path $root 'build\web\site'
if (-not (Test-Path (Join-Path $site 'index.html'))) { throw "publish-pages: no site in $site (run with -Build)" }
$git = 'C:\Program Files\Git\cmd\git.exe'
$auth = @('-c', 'http.sslBackend=schannel', '-c', 'http.sslcainfo=', '-c', 'credential.helper=',
          '-c', 'credential.helper=!gh auth git-credential')
$url = 'https://github.com/rockenrooster/snails.git'
$work = Join-Path $root 'build\pages'
if (Test-Path $work) { Remove-Item -Recurse -Force $work }
& $git @auth clone --quiet --depth 1 --branch gh-pages $url $work 2>$null
if ($LASTEXITCODE) {
    New-Item -ItemType Directory -Force $work | Out-Null
    & $git -C $work init --quiet -b gh-pages
    & $git -C $work remote add origin $url
}
Get-ChildItem $work -Force | Where-Object { $_.Name -ne '.git' } | Remove-Item -Recurse -Force
Copy-Item (Join-Path $site '*') $work -Recurse
New-Item -ItemType File (Join-Path $work '.nojekyll') | Out-Null
& $git -C $work add -A
& $git -C $work commit --quiet -m 'Snails in the browser' 2>$null
if ($LASTEXITCODE) { Write-Host '[pages] nothing changed'; exit 0 }
& $git -C $work @auth push --quiet origin gh-pages
if ($LASTEXITCODE) { throw 'publish-pages: the push failed' }
Write-Host '[pages] published: https://rockenrooster.github.io/snails/'

# Assemble the player package: dist\SBF-PC-Setup\ and dist\SBF-PC-Setup.zip
# - the repo's tracked files (sources, setup, deps, docs)
# - Zig and embeddable Python, unpacked from the official zips after their SHA-256 is checked
# Then scan_package.py proves no disc content is in it (needs the developer's disc).
param(
  [string]$ZigZip = (Join-Path $PSScriptRoot '..\..\tools-ref\dl-zig\zig-x86_64-windows-0.17.1.zip'),
  [string]$ZigSha = 'b03f477a1943673e02aca0f570e8030dffd536ce1f45cbc4d3326ec31159562e',
  [string]$PyZip  = (Join-Path $PSScriptRoot '..\..\tools-ref\dl-python\python-3.12.10-embed-amd64.zip'),
  [string]$PySha  = '4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3',
  [string]$Disc   = ''
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $repo 'dist'; $pkg = Join-Path $dist 'SBF-PC-Setup'
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
New-Item -ItemType Directory -Force $pkg | Out-Null

Push-Location $repo
# Only what a player needs: the GitHub page's pictures and the developer tools stay in the repo.
$skip = '^(docs/|tools/|\.github/|\.gitignore$|CONTRIBUTING\.md$|README\.md$|TESTING\.md$|PUBLISHING\.md$)'
foreach ($f in (git ls-files | Where-Object { $_ -notmatch $skip })) {
  $dst = Join-Path $pkg $f
  New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
  Copy-Item $f $dst
}
Pop-Location
New-Item -ItemType Directory -Force (Join-Path $pkg 'tools') | Out-Null

function Expand-Checked($zip, $sha, $dest, $what) {
  $h = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
  if ($sha -and $h -ne $sha.ToLower()) { throw "$what zip SHA-256 $h does not match $sha" }
  $tmp = Join-Path $dist ('tmp_' + $what)
  if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
  Expand-Archive $zip $tmp
  $inner = Get-ChildItem $tmp
  $src = if ($inner.Count -eq 1 -and $inner[0].PSIsContainer) { $inner[0].FullName } else { $tmp }
  Move-Item $src $dest
  if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
  "$what  $(Split-Path $zip -Leaf)  sha256=$h"
}
$lines = @('Bundled toolchain, unpacked unmodified from the official downloads:')
$lines += Expand-Checked $ZigZip $ZigSha (Join-Path $pkg 'tools\zig') 'zig'
$lines += Expand-Checked $PyZip  $PySha  (Join-Path $pkg 'tools\python') 'python'
$lines | Set-Content (Join-Path $pkg 'tools\TOOLCHAIN.txt') -Encoding ascii
$lines

if ($Disc) {
  & python -I (Join-Path $repo 'tools\scan_package.py') $pkg $Disc
  if ($LASTEXITCODE -ne 0) { throw 'scan_package found disc content; not zipping' }
}
$zip = Join-Path $dist 'SBF-PC-Setup.zip'
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $pkg -DestinationPath $zip -CompressionLevel Optimal
"{0}  {1:N1} MB" -f $zip, ((Get-Item $zip).Length / 1MB)

# 只读校验。版本来自本次编译的源文件，安装包来自 dist/ 和 website/downloads/。
param([string]$Version = '')
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
function Read-ReleaseText([string]$RelativePath) {
    return [System.IO.File]::ReadAllText((Join-Path $root $RelativePath), [System.Text.Encoding]::UTF8)
}
$config = Read-ReleaseText 'src\app\Config.h'
$sourceVersion = [regex]::Match($config, 'kMacDockVersionStr\[\]\s*=\s*L"(\d+\.\d+\.\d+)"').Groups[1].Value
if (!$Version) { $Version = $sourceVersion }
if (!$Version -or $Version -ne $sourceVersion) { throw 'Source version mismatch.' }

$name = "MacDock-Setup-$Version-x64.exe"
$setup = Get-Item -LiteralPath (Join-Path $root "dist\$name")
$copies = @(Get-ChildItem -LiteralPath (Join-Path $root 'website\downloads') -File)
if ($setup.Length -le 0 -or $copies.Count -ne 1 -or $copies[0].Name -cne $name -or
    $copies[0].Length -ne $setup.Length) { throw "Missing or inconsistent release files for $name." }
$sha = (Get-FileHash -LiteralPath $setup.FullName -Algorithm SHA256).Hash
if ((Get-FileHash -LiteralPath $copies[0].FullName -Algorithm SHA256).Hash -ne $sha) {
    throw 'The download copy differs from the dist installer.'
}

$meta = (Read-ReleaseText 'website\version.json') | ConvertFrom-Json
$url = "https://macdock-win.pages.dev/downloads/$name"
if ($meta.version -ne $Version -or $meta.tag_name -cne "v$Version" -or $meta.download_url -cne $url -or
    $meta.setupSizeBytes -ne $setup.Length -or $meta.sha256_setup -ne $sha -or
    $meta.assets.Count -ne 1 -or $meta.assets[0].name -cne $name -or
    $meta.assets[0].size -ne $setup.Length -or $meta.assets[0].browser_download_url -cne $url) {
    throw 'The website manifest does not describe the dist installer.'
}

$html = Read-ReleaseText 'website\index.html'
$js = Read-ReleaseText 'website\app.js'
foreach ($text in @($html, $js)) {
    $names = [regex]::Matches($text, 'MacDock-Setup-[0-9]+\.[0-9]+\.[0-9]+-x64\.exe') |
        ForEach-Object { $_.Value } | Select-Object -Unique
    if (($names -join ',') -cne $name -or $text -match 'MacDock-v[\d.]+-win64-portable\.zip') {
        throw 'Stale or missing Windows package reference in website.'
    }
}
$versions = [regex]::Matches($html, '(?:MacDock v?|MAC DOCK |桌面端 · v|"softwareVersion":\s*"|CHANGELOG-v|立即下载 |class="intro-ver">|id="navVerChip">v)(\d+\.\d+\.\d+)') |
    ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique
$sizeLine = [regex]::Match($html, 'id="dlSetupSize">[^<]*<strong>[^<]+</strong>\s*\(([^)]*)\)').Groups[1].Value
if (($versions -join ',') -ne $Version -or !$html.Contains("<title>MacDock $Version ") -or
    !$html.Contains("CHANGELOG-v$Version.md") -or !$html.Contains(('id="shaSetup">' + $sha + '</code>')) -or
    ($sizeLine -replace '[^\d]', '') -ne [string]$setup.Length) {
    throw 'The Windows page version, changelog, size or digest is stale.'
}
$log = Read-ReleaseText "changelogs\CHANGELOG-v$Version.md"
$readme = Read-ReleaseText 'README.md'
if ($log -notmatch ('^#\s+MacDock\s+v?' + [regex]::Escape($Version) + '(?:\s|$)') -or
    !$readme.Contains("v$Version 更新日志](changelogs/CHANGELOG-v$Version.md)")) {
    throw 'The release notes or README link do not match the source version.'
}
Write-Host "Verified Windows package $name ($($setup.Length) bytes), SHA-256 $sha" -ForegroundColor Green

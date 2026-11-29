<#
  check_version_sync.ps1 <version>

  Refuses a release unless every place Tiro's version number is written agrees.

  make_release.bat runs this before it creates a tag, so a release cannot be
  produced from a tree where the exe, the resource block, the changelog, the
  specification and the commands in the documentation name different versions.

  Exit 0 = everything agrees, 1 = at least one place disagrees (each is named).

  Run it on its own while preparing a release:
      powershell -NoProfile -ExecutionPolicy Bypass -File tools\check_version_sync.ps1 -Version 1.4.1
#>
param([Parameter(Mandatory = $true)][string]$Version)

$ErrorActionPreference = 'Stop'
$fail = New-Object System.Collections.Generic.List[string]
$q = [char]34

if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    Write-Host "error: '$Version' is not a three-part version number"
    exit 1
}

# 1. the banner the app prints and the About box shows
$m = Get-Content -Raw 'src\main.cpp'
if ($m -notmatch ('kAppVersion\s*=\s*L' + $q + [regex]::Escape($Version) + $q)) {
    $fail.Add("src\main.cpp kAppVersion is not $Version")
}

# 2. the resource block - the numeric pair AND the strings Explorer shows.
#    The original gate checked FILEVERSION only, so a stale "FileVersion" string
#    could ship in the one place a user right-clicks to read it.
$rc = Get-Content -Raw 'src\Tiro.rc'
$numeric = ($Version -split '\.') -join ','
foreach ($key in 'FILEVERSION', 'PRODUCTVERSION') {
    if (-not $rc.Contains("$key $numeric,0")) { $fail.Add("src\Tiro.rc has no '$key $numeric,0'") }
}
foreach ($key in 'FileVersion', 'ProductVersion') {
    $want = 'VALUE ' + $q + $key + $q + ', ' + $q + $Version + '.0' + $q
    if (-not $rc.Contains($want)) { $fail.Add("src\Tiro.rc has no string '$key $Version.0'") }
}

# 3. the changelog section for this version
if (-not (Select-String -Path 'CHANGELOG.md' -Pattern ('^## ' + [regex]::Escape($Version) + '$') -Quiet)) {
    $fail.Add("CHANGELOG.md has no '## $Version' section")
}

# 4. the specification header - it describes this version as built and shipped
$spec = Get-Content -Raw 'requirements_and_bdd.md'
foreach ($pat in ('\*\*Version ' + [regex]::Escape($Version) + '\*\*'),
                  ('specification for Tiro ' + [regex]::Escape($Version)),
                  ('Out of scope for ' + [regex]::Escape($Version))) {
    if ($spec -notmatch $pat) { $fail.Add("requirements_and_bdd.md does not carry '$($pat -replace '\\','')'") }
}

# 5. every command example and prose line that names this program's version.
#    Steps 1-4 cover the places the build and the publisher read. This covers
#    the places a person copies a command out of: the verification one-liners in
#    BUILD.md and AGENTS.md, the release command, the artifact name in
#    PROVENANCE.md, the About-box sample in the spec. A stale number there sends
#    the next reader to the previous build's log line and has them call it proof.
#    CHANGELOG.md is excluded on purpose: its older sections are history.
#    Deliberately no git call: this must run under any shell, and the git on PATH
#    may be a build-tool copy the shell cannot execute.
$pattern = '(Tiro[- ]|make_release\.bat |specification for Tiro |Out of scope for |\*\*Version )([0-9]+\.[0-9]+\.[0-9]+)'
$exts = @('.md', '.bat', '.ps1', '.cpp', '.h', '.rc', '.txt', '.html')
$scan = Get-ChildItem -Path . -Recurse -File |
        Where-Object {
            $_.FullName -notmatch '\\\.git\\|\\bin\\|\\build\\|\\models\\|\\third_party\\|\\\.vs\\' -and
            $exts -contains $_.Extension.ToLower() -and
            $_.Name -ne 'CHANGELOG.md'
        }
foreach ($file in $scan) {
    $n = 0
    foreach ($line in (Get-Content -LiteralPath $file.FullName)) {
        $n++
        $hit = [regex]::Match($line, $pattern)
        if (-not $hit.Success) { continue }
        if ($hit.Groups[2].Value -ne $Version) {
            $rel = $file.FullName.Substring((Get-Location).Path.Length).TrimStart('\')
            $fail.Add("stale '$($hit.Groups[2].Value)' (want $Version): ${rel}:${n}: $($line.Trim())")
        }
    }
}

if ($fail.Count -eq 0) {
    Write-Host "version: $Version - stamped places, changelog, spec and command examples all agree"
    exit 0
}

foreach ($f in $fail) { Write-Host "error: $f" }
Write-Host "error: $($fail.Count) place(s) disagree with $Version - fix them before tagging."
exit 1

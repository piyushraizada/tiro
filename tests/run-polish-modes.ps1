<#
  Polish-modes suite - the three punctuation options, end to end through --live.

    1. off     Polish and PolishStyle keys deleted (fresh-install state): the suite
               asserts the resolved mode is "off" and that the ASR model's own
               punctuation lands untouched.
    2. patch   Polish=1, PolishStyle=0 (Auto-Correct After Dictating): the stop-time
               polish pass must run and the final text must be punctuated.
    3. stream  Polish=1, PolishStyle=1 (Auto-Correct While Dictating): the lookbehind
               pre-polish must run and the landed text must be punctuated.

  Each run feeds punct_selftest.wav into a fresh, uniquely named document in a
  dedicated Notepad++ instance (-multiInst) and reads back what landed, through
  the same --live path the app suite uses. The instance is killed and the temp
  file deleted afterwards, so no document is retained. Verdicts come from
  SuiteCheck in main.cpp (word match >= 80%, polish actually applied where
  required); the punctuation-quality section of the report is descriptive.

  Usage:
    powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-polish-modes.ps1

  Exit code: 0 when all three runs pass with the expected resolved mode,
  1 when any does not, 2 when setup is wrong. The registry values the run
  borrowed are restored on exit.
#>
param(
    [string] $Exe        = (Join-Path $PSScriptRoot '..\bin\Release\Tiro.exe'),
    [string] $Wav        = (Join-Path $PSScriptRoot '..\test\fixtures\punct_selftest.wav'),
    [string] $Expect     = 'Hello there who are you I like tea but not coffee',
    [string] $Ideal      = 'Hello there. Who are you? I like tea but not coffee.',
    [int]    $TimeoutSec = 120,
    [string] $Log        = (Join-Path $env:LOCALAPPDATA 'Tiro\logs\app.log'),
    [string] $Out        = (Join-Path $PSScriptRoot '..\test\results'),
    [string] $NotepadPlusPlus = ''
)

$ErrorActionPreference = 'Stop'

function Set-Polish([int] $v, [int] $style) {
    New-Item -Path 'HKCU:\Software\Tiro' -Force | Out-Null
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish      -Value $v     -PropertyType DWord -Force | Out-Null
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -Value $style -PropertyType DWord -Force | Out-Null
}
function Clear-Polish {
    Remove-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish      -ErrorAction SilentlyContinue
    Remove-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -ErrorAction SilentlyContinue
}
function Get-LogTail([int] $offset) {
    if (-not (Test-Path $Log)) { return @() }
    $lines = Get-Content $Log
    if ($lines.Count -le $offset) { return @() }
    return $lines[$offset..($lines.Count - 1)]
}
function Run-Mode {
    param([string] $Name, [string] $SuiteMode, [string] $ExpectResolved, [scriptblock] $Configure)
    & $Configure
    # A fresh, uniquely named document in a dedicated Notepad++ instance. The unique
    # filename is the --target token, so Tiro can only ever type into this document;
    # the instance is killed afterwards, discarding unsaved edits with no prompt,
    # and the temp file is deleted. The user's own documents are never touched.
    $doc = Join-Path $env:TEMP ("tiro-polish-{0}-{1}.txt" -f $Name, [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType File -Path $doc -Force | Out-Null
    $np = Start-Process -FilePath $NotepadPlusPlus -ArgumentList @('-multiInst', $doc) -PassThru
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Date) -lt $deadline -and -not $np.HasExited -and
           ($np.MainWindowHandle -eq 0 -or $np.MainWindowTitle -notlike "*$(Split-Path $doc -Leaf)*")) {
        Start-Sleep -Milliseconds 300; $np.Refresh()
    }
    if ($np.HasExited -or $np.MainWindowHandle -eq 0) {
        Remove-Item $doc -Force -ErrorAction SilentlyContinue
        return @{ Name = $Name; Verdict = 'FAIL_SETUP'; Pct = 0; Text = ''; Resolved = '?' }
    }
    $offset = if (Test-Path $Log) { (Get-Content $Log).Count } else { 0 }
    $tmp = Join-Path $env:TEMP "tiro-polish-$Name.txt"
    if (Test-Path $tmp) { Remove-Item $tmp -Force }
    $cli = @('--debug', '--live', $Wav, '--target', (Split-Path $doc -Leaf), '--focus', '--stop',
             '--expect', $Expect, '--mode', $SuiteMode, '--result', $tmp)
    $t0 = Get-Date
    $p = Start-Process -FilePath $Exe -ArgumentList $cli -PassThru -WindowStyle Hidden
    $verdict = 'FAIL_TIMEOUT'; $pct = 0; $text = ''
    if ($p.WaitForExit($TimeoutSec * 1000)) {
        if (Test-Path $tmp) {
            $parts = ((Get-Content -Raw -Path $tmp).Trim() -split '\|', 4)
            if ($parts.Count -ge 4) { $verdict = $parts[1]; $pct = [int]$parts[2]; $text = $parts[3] }
        }
    } else { try { $p.Kill() } catch { } }
    $resolved = '?'
    foreach ($line in (Get-LogTail $offset)) {
        if ($line -match 'suite: polish mode resolved = (\w+)') { $resolved = $Matches[1] }
    }
    Stop-Process -Id $np.Id -Force -ErrorAction SilentlyContinue
    Remove-Item $doc -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 1
    return @{ Name = $Name; SuiteMode = $SuiteMode; ExpectResolved = $ExpectResolved;
              Verdict = $verdict; Pct = $pct; Text = $text; Resolved = $resolved;
              Seconds = [int]((Get-Date) - $t0).TotalSeconds }
}

# ---- setup ------------------------------------------------------------------
if (-not (Test-Path $Exe)) { Write-Host "SETUP: no Tiro.exe at $Exe"; exit 2 }
if (-not (Test-Path $Wav)) { Write-Host "SETUP: fixture missing: $Wav"; exit 2 }
if (-not $NotepadPlusPlus) {
    $NotepadPlusPlus = @("$env:ProgramFiles\Notepad++\notepad++.exe",
                         "${env:ProgramFiles(x86)}\Notepad++\notepad++.exe",
                         "$env:LOCALAPPDATA\Programs\Notepad++\notepad++.exe") |
        Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $NotepadPlusPlus) { Write-Host 'SETUP: notepad++.exe not found'; exit 2 }
if (-not (Test-Path $Out)) { New-Item -ItemType Directory -Path $Out | Out-Null }

$hadPolish = $false; $oldPolish = 0; $hadStyle = $false; $oldStyle = 0
try { $oldPolish = (Get-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish -ErrorAction Stop).Polish; $hadPolish = $true } catch { }
try { $oldStyle  = (Get-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -ErrorAction Stop).PolishStyle; $hadStyle = $true } catch { }

try {
    Write-Host ''
    Write-Host 'Polish modes: off (default) / patch (after) / stream (while) - fixture punct_selftest.wav'
    Write-Host '-------------------------------------------------------------------------------'
    $runs = @(
        Run-Mode 'off'    'basic'  'off'    { Clear-Polish }
        Run-Mode 'patch'  'polish' 'patch'  { Set-Polish 1 0 }
        Run-Mode 'stream' 'stream' 'stream' { Set-Polish 1 1 }
    )
    foreach ($r in $runs) {
        Write-Host ("{0,-7} resolved={1,-7} (expected {2,-7})  {3,-16} {4,3}%  {5,3}s  {6}" -f `
            $r.Name, $r.Resolved, $r.ExpectResolved, $r.Verdict, $r.Pct, $r.Seconds, $r.Text)
    }
} finally {
    if ($hadPolish) { Set-Polish $oldPolish $oldStyle } else { Clear-Polish }
    if (-not $hadStyle -and $hadPolish) { Remove-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -ErrorAction SilentlyContinue }
}

# ---- report -----------------------------------------------------------------
function Quality([string] $t) {
    $marks = @()
    if ($t -match '\?') { $marks += 'question-mark' }
    if ($t.TrimEnd() -match '\.$') { $marks += 'closing-period' }
    if ($t -match ',') { $marks += 'comma' }
    if ($t -match '^\s*[A-Z]') { $marks += 'initial-capital' }
    if ($t -match '\bWho\b') { $marks += 'sentence-capital' }
    if ($t -match '\bI\b') { $marks += 'pronoun-I' }
    return $marks
}
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$md = Join-Path $Out "polish-modes-$stamp.md"
$lines = @("# Polish modes $stamp", '',
    "Fixture: ``punct_selftest.wav`` (expected words: ``$Expect``)",
    "Ideal punctuation: ``$Ideal``", '',
    '| Mode | Resolved | Verdict | Word match | Landed text | Punctuation found |',
    '|---|---|---|---|---|---|')
$allOk = $true
foreach ($r in $runs) {
    $ok = ($r.Verdict -eq 'PASS' -or $r.Verdict -eq 'PASS_DELIVERED') -and $r.Resolved -eq $r.ExpectResolved
    if (-not $ok) { $allOk = $false }
    $q = Quality $r.Text
    $lines += ("| {0} | {1} ({2}) | {3} | {4}% | {5} | {6} |" -f $r.Name, $r.Resolved,
        $(if ($r.Resolved -eq $r.ExpectResolved) { 'expected' } else { 'UNEXPECTED' }),
        $r.Verdict, $r.Pct, ($r.Text -replace '\|', '/'), $(if ($q) { $q -join ', ' } else { '(none)' }))
}
$lines += ''
$lines += 'Quality notes: word match is the pass gate; punctuation marks are descriptive. The ASR model'
$lines += 'itself emits a comma after "there" rather than a full stop; the polish modes are expected'
$lines += 'to preserve the question mark and closing period and to fill any gaps they left.'
$lines | Set-Content -Path $md -Encoding UTF8
Copy-Item $md (Join-Path $Out 'polish-modes-latest.md') -Force
Write-Host ''
Write-Host "Report: $md"
if ($allOk) { Write-Host 'RESULT: all three punctuation modes passed'; exit 0 }
Write-Host 'RESULT: a mode did not pass as expected'; exit 1

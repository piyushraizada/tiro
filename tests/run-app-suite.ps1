<#
  App suite - the cross-application regression run.

  Two passes over each application, every time:
    basic   polish off. The statement under test is the product promise: speech lands in the
            writeable area, as typed, with no polish. A failure here is a release blocker.
    polish  polish on. Recorded, not fatal: the point is the inventory of which application
            can take the one-shot rewrite, so a refusal is data, not a crash.

  Preconditions the operator owns:
    - each application is running, with its window title containing the token below
    - the caret is inside a text area in each one (a scratch document, an empty compose box)
    - nobody touches the machine while it runs: the suite brings each window forward and types

  Usage:
    powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-app-suite.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-app-suite.ps1 -Apps Word,Teams
    powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-app-suite.ps1 -PreflightOnly

  Exit code: 0 when every basic run passed, 1 when any did not, 2 when setup is wrong.
#>
param(
    [string] $Exe        = (Join-Path $PSScriptRoot '..\bin\Release\Tiro.exe'),
    [string] $Wav        = (Join-Path $PSScriptRoot '..\test\fixtures\voice_suite.wav'),
    [string] $Expect     = 'The quick brown fox jumps over the lazy dog near the river bank.',
    [string[]] $Apps     = @('Word', 'Teams', 'Outlook', 'Notepad++', 'VS Code'),
    [int]    $TimeoutSec = 120,
    [switch] $PreflightOnly,
    [string] $Out        = (Join-Path $PSScriptRoot '..\test\results')
)

$ErrorActionPreference = 'Stop'
# -File passes a list as one string, so accept "Word,Teams" as well as separate values.
$Apps = @($Apps | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$sets = @{
    'Word'      = @{ Match = @('Word');                  Where = 'document body' }
    'Teams'     = @{ Match = @('Teams');                 Where = 'chat compose box';
                     FocusName = 'Type a message'; ClickFocus = $true }
    'Outlook'   = @{ Match = 'Outlook';               Where = 'mail body (Edge)' }
    'Notepad++' = @{ Match = @('Notepad++');             Where = 'editor pane' }
    # VS Code dictates into the assistant's chat box, not the code editor: that is the
    # surface with a caret a user reaches by voice, and the one every rewrite test has
    # proved. The box is a ComboBox named "Message input"; it is focused by name before
    # each pass, because activating the window alone leaves focus on the workbench and
    # the session then lands nowhere.
    'VS Code'   = @{ Match = @('Visual Studio Code');    Where = 'chat input (Message input)';
                     FocusName = 'Message input'; ClickFocus = $true }
}

Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes, Microsoft.VisualBasic
# Place the caret where the user would place it, by accessibility name rather than by
# clicking coordinates that move when a window moves. Best effort: a missing element is
# reported and the run continues, because a row that cannot be judged must say so.
function Set-UiaFocusOn([string] $titleToken, [string] $elementName, [switch] $ClickBox) {
    $p = Get-Process | Where-Object { $_.MainWindowTitle -like "*$titleToken*" } | Select-Object -First 1
    if (-not $p) { return 'no window' }
    $win = [System.Windows.Automation.AutomationElement]::FromHandle($p.MainWindowHandle)
    if (-not $win) { return 'no automation element for the window' }
    $nameCond = New-Object System.Windows.Automation.PropertyCondition(
        [System.Windows.Automation.AutomationElement]::NameProperty, $elementName)
    # A chat box names its placeholder the same as the editable control ("Type a
    # message"), and a name-only search is free to land on the label - which is not
    # focusable, so the keystrokes go to whatever the application had focused
    # instead and the run proves nothing. Prefer the control that can actually take
    # focus, and fall back to the name alone only if nothing focusable answers.
    $orType = New-Object System.Windows.Automation.OrCondition(
        (New-Object System.Windows.Automation.PropertyCondition(
            [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
            [System.Windows.Automation.ControlType]::Edit)),
        (New-Object System.Windows.Automation.PropertyCondition(
            [System.Windows.Automation.AutomationElement]::ControlTypeProperty,
            [System.Windows.Automation.ControlType]::ComboBox)))
    $cond = New-Object System.Windows.Automation.AndCondition($nameCond, $orType)
    $el = $win.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $cond)
    $kind = 'Edit/ComboBox'
    if (-not $el) {
        $el = $win.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $nameCond)
        $kind = 'name only'
    }
    if (-not $el) { return "no element named '$elementName'" }
    # UIA refuses SetFocus to an element of a background window, and the harness
    # activates the window only after this call, so bring it up and try once more.
    foreach ($attempt in 1..2) {
        try { $el.SetFocus(); Start-Sleep -Milliseconds 350; break }
        catch {
            if ($attempt -eq 1) {
                try { [Microsoft.VisualBasic.Interaction]::AppActivate($p.Id) | Out-Null } catch { }
                Start-Sleep -Milliseconds 600
            } else { return "SetFocus refused: $($_.Exception.Message)" }
        }
    }
    # A Chromium editing surface takes UIA SetFocus and still refuses keystrokes:
    # DOM focus is only given to a pointer. When the application is known to behave
    # that way, click the centre of the element's own rectangle - measured, not
    # remembered - and say so in the note, because a row that types into a box the
    # surface never accepted input for proves nothing about the application.
    if ($ClickBox) {
        $bb = $el.Current.BoundingRectangle
        if ($bb.Width -le 0 -or $bb.Height -le 0) {
            return "cannot click '$elementName': the surface reports no rectangle (window may be off-screen)"
        }
        $cx = [int]($bb.X + $bb.Width / 2); $cy = [int]($bb.Y + $bb.Height / 2)
        [void][TiroSuiteClick]::SetCursorPos($cx, $cy); Start-Sleep -Milliseconds 250
        [void][TiroSuiteClick]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
        [void][TiroSuiteClick]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 700
    }
    # SetFocus on the box's own element is not the same as putting a caret in it: the
    # element a chat input exposes as a ComboBox is a wrapper, and its text provider
    # does not follow the caret the way the inner editing area does. Press Ctrl+End once
    # the focus has landed - the keystroke has to be handled by whatever really edits the
    # text, and after it the text provider reports the caret where the text actually is.
    # Ctrl+End and not End: a compose box that has wrapped onto a second line puts a bare
    # End at the end of the *visual* line, halfway through the sentence, and a rewrite
    # measured from there is being asked to correct text that is not at the caret.
    try {
        [void][TiroSuiteClick]::keybd_event(0x11, 0, 0, [UIntPtr]::Zero)
        [void][TiroSuiteClick]::keybd_event(0x23, 0, 0, [UIntPtr]::Zero)
        [void][TiroSuiteClick]::keybd_event(0x23, 0, 2, [UIntPtr]::Zero)
        [void][TiroSuiteClick]::keybd_event(0x11, 0, 2, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 450
        return "focused '$elementName' ($kind), caret sent to the end of the text"
    } catch { return "focused '$elementName' ($kind; caret nudge failed: $($_.Exception.Message))" }
}

Add-Type @"
using System;
using System.Runtime.InteropServices;
public class TiroSuiteClick {
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
"@

Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class TiroSuiteWindows {
    public delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    public static List<string> Visible() {
        var list = new List<string>();
        EnumWindows((h, l) => {
            if (!IsWindowVisible(h)) return true;
            var t = new StringBuilder(512);
            GetWindowTextW(h, t, 512);
            if (t.Length > 0) list.Add(t.ToString());
            return true;
        }, IntPtr.Zero);
        return list;
    }
}
"@

# Same rule Tiro uses to pin a target: a visible top-level window whose title contains the token.
# The first token in the list that matches wins, so a compose window ("New mail") is preferred to
# the inbox that happens to be open behind it.
function Find-Window([string[]] $tokens) {
    $visible = [TiroSuiteWindows]::Visible()
    foreach ($token in $tokens) {
        $hit = $visible | Where-Object { $_.Contains($token) } | Select-Object -First 1
        if ($hit) { return [pscustomobject]@{ Token = $token; Title = $hit } }
    }
    return $null
}

function Set-Polish([int] $v, [int] $style = 0) {
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish -Value $v -PropertyType DWord -Force |
        Out-Null
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -Value $style -PropertyType DWord -Force |
        Out-Null
}

# ---- setup ------------------------------------------------------------------
if (-not (Test-Path $Exe)) { Write-Host "SETUP: no Tiro.exe at $Exe"; exit 2 }
if (-not (Test-Path $Wav)) {
    Write-Host "fixture missing: generating it with the Windows voice"
    & (Join-Path $PSScriptRoot 'make-voice.ps1') -Out $Wav | Out-Null
    if (-not (Test-Path $Wav)) { Write-Host "SETUP: could not generate $Wav"; exit 2 }
}
if (-not (Test-Path $Out)) { New-Item -ItemType Directory -Path $Out | Out-Null }

$hadPolish = $false; $oldPolish = 0
$hadPolishStyle = $false; $oldPolishStyle = 0
try {
    $oldPolish = (Get-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish -ErrorAction Stop).Polish
    $hadPolish = $true
} catch { }
try {
    $oldPolishStyle = (Get-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -ErrorAction Stop).PolishStyle
    $hadPolishStyle = $true
} catch { }

Write-Host ''
Write-Host 'Application        Running as                                  Text area'
Write-Host '-------------------------------------------------------------------------------'
$runList = @()
foreach ($name in $Apps) {
    $set = $sets[$name]
    if (-not $set) { Write-Host ("{0,-18} {1}" -f $name, 'unknown application name'); exit 2 }
    $found = Find-Window $set.Match
    if ($found) {
        Write-Host ("{0,-18} {1,-43} {2}" -f $name, $found.Title.Substring(0, [Math]::Min(43, $found.Title.Length)), $set.Where)
        $runList += @{ Name = $name; Match = $found.Token; Title = $found.Title
                       FocusName = $set.FocusName; ClickFocus = $set.ClickFocus }
    } else {
        Write-Host ("{0,-18} {1}" -f $name, 'NOT RUNNING - skipped')
    }
}
Write-Host ''
if ($runList.Count -eq 0) { Write-Host 'SETUP: none of the applications are running'; exit 2 }
if ($PreflightOnly) { Write-Host 'Preflight only: nothing was typed.'; exit 0 }

# ---- runs -------------------------------------------------------------------
$results = @()
foreach ($app in $runList) {
    foreach ($mode in @('basic', 'polish')) {
        if ($mode -eq 'polish') { Set-Polish 1 0 } else { Set-Polish 0 0 }
        # A surface with no caret holds nothing: focus the named element first when the
        # application map names one, and say what happened in the console line so an
        # unreadable row cannot be mistaken for a passing one.
        $focusNote = ''
        if ($app.FocusName) {
            $focusNote = ' focus=' + (Set-UiaFocusOn $app.Match $app.FocusName -ClickBox:([bool]$app.ClickFocus))
        }
        $tmp = Join-Path $env:TEMP ("tiro-suite-{0}-{1}.txt" -f ($app.Name -replace '[^A-Za-z]',''), $mode)
        if (Test-Path $tmp) { Remove-Item $tmp -Force }
        $cli = @('--debug', '--live', $Wav, '--target', $app.Match, '--focus', '--stop',
                 '--expect', $Expect, '--mode', $mode, '--result', $tmp)
        $t0 = Get-Date
        $p = Start-Process -FilePath $Exe -ArgumentList $cli -PassThru -WindowStyle Hidden
        $verdict = 'FAIL_TIMEOUT'; $pct = 0; $text = ''
        if ($p.WaitForExit($TimeoutSec * 1000)) {
            if (Test-Path $tmp) {
                $line = (Get-Content -Raw -Path $tmp).Trim()
                $parts = $line -split '\|', 4
                if ($parts.Count -ge 4) { $verdict = $parts[1]; $pct = [int]$parts[2]; $text = $parts[3] }
            }
        } else {
            try { $p.Kill() } catch { }
        }
        $secs = [int]((Get-Date) - $t0).TotalSeconds
        $results += [pscustomobject]@{
            App = $app.Name; Mode = $mode; Verdict = $verdict; Match = $pct; Seconds = $secs; Text = $text
        }
        Write-Host ("{0,-18} {1,-7} {2,-14} {3,3}%  {4,3}s  {5}{6}" -f $app.Name, $mode, $verdict, $pct, $secs, $text, $focusNote)
    }
}

# ---- restore the setting the run borrowed -----------------------------------
if ($hadPolish) {
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish -Value $oldPolish -PropertyType DWord -Force | Out-Null
} else {
    Remove-ItemProperty -Path 'HKCU:\Software\Tiro' -Name Polish -ErrorAction SilentlyContinue
}
if ($hadPolishStyle) {
    New-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -Value $oldPolishStyle -PropertyType DWord -Force | Out-Null
} else {
    Remove-ItemProperty -Path 'HKCU:\Software\Tiro' -Name PolishStyle -ErrorAction SilentlyContinue
}

# ---- report -----------------------------------------------------------------
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$md = Join-Path $Out ("app-suite-{0}.md" -f $stamp)
$lines = @()
$lines += "# App suite $stamp"
$lines += ''
$lines += "Fixture: synthetic voice, `"$Expect`""
$lines += ''
$lines += '| Application | Basic dictation | Polish pass | What landed |'
$lines += '|---|---|---|---|'
foreach ($app in $runList) {
    $b = $results | Where-Object { $_.App -eq $app.Name -and $_.Mode -eq 'basic' }
    $p = $results | Where-Object { $_.App -eq $app.Name -and $_.Mode -eq 'polish' }
    $cell = ($p.Text) -replace '\|', '/'
    if ($cell.Length -gt 160) { $cell = '...' + $cell.Substring($cell.Length - 160) }
    $lines += ("| {0} | {1} | {2} | {3} |" -f $app.Name, $b.Verdict, $p.Verdict, $cell)
}
$lines += ''
$lines += 'Basic pass is mandatory; a polish failure is recorded as the inventory of what the'
$lines += 'application can accept today.'
$lines | Set-Content -Path $md -Encoding UTF8
Copy-Item $md (Join-Path $Out 'app-suite-latest.md') -Force
Write-Host ''
Write-Host "Report: $md"

$soft = $results | Where-Object { $_.Mode -eq 'basic' -and $_.Verdict -eq 'PASS_DELIVERED' }
foreach ($s in $soft) {
    Write-Host ("NOTE: {0} received the keystrokes but its text is not readable by the harness -" -f $s.App)
    Write-Host "      put the caret inside a text area in that application and run it again."
}
$bad = $results | Where-Object { $_.Mode -eq 'basic' -and $_.Verdict -ne 'PASS' }
if ($bad) { Write-Host ("RESULT: {0} basic run(s) did not pass cleanly" -f $bad.Count); exit 1 }
Write-Host 'RESULT: every basic run passed'
exit 0

[CmdletBinding()]
param(
    [switch] $NoFocus,
    [Parameter(Mandatory = $true, Position = 0,
               ValueFromRemainingArguments = $true)]
    [string[]] $Command
)

# Run a program with all of its windows on a dedicated test virtual desktop,
# never on the working desktop (desktop 1), and without stealing focus from a
# fullscreen application there.
#
# Mechanism: no virtual-desktop switch happens (a switch would move the
# foreground away from the working desktop). The program is started on the
# current desktop, its first window is relocated to the test virtual desktop
# immediately, and later windows are relocated as they appear.
#
# For programs that activate their window on show (mpv does this on Windows),
# pass -NoFocus: the program is started with --window-minimized=yes appended
# so its first window is shown minimized without activation
# (SW_SHOWMINNOACTIVE), then restored non-activating (SW_SHOWNOACTIVATE)
# after the relocation. The foreground application on desktop 1 never loses
# focus. -NoFocus is only valid for programs that accept --window-minimized.
#
# Usage:
#   powershell -File TOOLS/spawn-on-virtual-desktop.ps1 -NoFocus -- build/mpv.com --no-config <file>
#   & TOOLS/spawn-on-virtual-desktop.ps1 -- some-program.exe --args

$ErrorActionPreference = 'Stop'

if (-not $Command -or $Command.Count -eq 0) {
    throw 'Pass a program and its arguments, e.g. -- build/mpv.com --no-config <file>'
}

$repo = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'virtual-desktop-lib.ps1')

function Get-ProcessTreeIds([int]$RootPid) {
    $all = @(Get-CimInstance Win32_Process -ErrorAction SilentlyContinue)
    $ids = [System.Collections.Generic.HashSet[int]]::new()
    [void]$ids.Add($RootPid)
    $changed = $true
    while ($changed) {
        $changed = $false
        foreach ($p in $all) {
            if ($p.ProcessId -and $ids.Contains([int]$p.ParentProcessId) -and
                -not $ids.Contains([int]$p.ProcessId)) {
                [void]$ids.Add([int]$p.ProcessId)
                $changed = $true
            }
        }
    }
    return $ids
}

$activeBefore = Get-ActiveVirtualDesktopId
$scope = Enter-TestVirtualDesktop
Write-Host "spawn-on-virtual-desktop: test desktop created=$scope active=$activeBefore"
try {
    $commandArgs = @($Command)
    if ($NoFocus) {
        # mpv-specific: first show without activation, restored below.
        $commandArgs += '--window-minimized=yes'
    }
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $commandArgs[0]
    $psi.WorkingDirectory = $repo
    $psi.UseShellExecute = $false
    if ($commandArgs.Count -gt 1) {
        $args = $commandArgs[1..($commandArgs.Count - 1)]
        if ($null -ne $psi.ArgumentList) {
            foreach ($arg in $args) {
                [void]$psi.ArgumentList.Add([string]$arg)
            }
        } else {
            # Windows PowerShell 5.1/.NET Framework has no ArgumentList.
            $quoted = foreach ($arg in $args) {
                '"' + ([string]$arg).Replace('"', '\"') + '"'
            }
            $psi.Arguments = [string]::Join(' ', $quoted)
        }
    }

    Write-Host "spawn-on-virtual-desktop: spawning (no desktop switch): $($commandArgs -join ' ')"
    $process = [System.Diagnostics.Process]::Start($psi)

    $seenWindows = [System.Collections.Generic.HashSet[IntPtr]]::new()
    $restoredFirst = -not $NoFocus
    $tree = $null
    $lastTreeRefresh = [DateTime]::MinValue
    while ($true) {
        # Refresh the process tree at most every 500 ms (CIM is slow).
        if ([DateTime]::UtcNow - $lastTreeRefresh -gt
            [TimeSpan]::FromMilliseconds(500)) {
            $tree = @(Get-ProcessTreeIds $process.Id)
            $lastTreeRefresh = [DateTime]::UtcNow
        }
        $alive = @($tree | Where-Object {
            Get-Process -Id $_ -ErrorAction SilentlyContinue
        })
        if ($alive.Count -eq 0) {
            break
        }
        foreach ($id in $alive) {
            $p = Get-Process -Id $id -ErrorAction SilentlyContinue
            if (-not $p) {
                continue
            }
            $p.Refresh()
            $hwnd = $p.MainWindowHandle
            if ($hwnd -eq [IntPtr]::Zero -or
                $seenWindows.Contains($hwnd)) {
                continue
            }
            [void]$seenWindows.Add($hwnd)
            try {
                if (Move-WindowToTestVirtualDesktop -Hwnd $hwnd) {
                    if (-not $restoredFirst) {
                        # First window was started minimized without
                        # activation; restore it the same way.
                        Restore-WindowWithoutActivation -Hwnd $hwnd
                        $restoredFirst = $true
                    }
                    Write-Host "spawn-on-virtual-desktop: window on test desktop (pid $id, no focus steal)"
                }
            } catch {
                Write-Warning "Could not relocate window of pid=${id}: $($_.Exception.Message)"
            }
        }
        Start-Sleep -Milliseconds 20
    }
    if (-not $process.HasExited) {
        $process.WaitForExit()
    }
    Write-Host 'spawn-on-virtual-desktop: process tree exited'
} finally {
    Exit-TestVirtualDesktop
    Write-Host 'spawn-on-virtual-desktop: test desktop removed'
}

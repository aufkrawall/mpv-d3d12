[CmdletBinding()]
param(
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]] $AcceptanceArgs
)

# Run the D3D12 acceptance matrix with every mpv window on a dedicated test
# virtual desktop, never on the working desktop (desktop 1) and without ever
# stealing focus from a fullscreen application there.
#
# Mechanism: the acceptance script gets D3D12_ACCEPTANCE_EXTRA_MPV_ARGS=
# --window-minimized=yes, so each mpv window is first shown minimized without
# activation (SW_SHOWMINNOACTIVE). This script then relocates the window to
# the test virtual desktop and restores it non-activating (SW_SHOWNOACTIVATE).
# No virtual-desktop switch happens, so the foreground window (e.g. a game)
# on the working desktop is never disturbed.

$ErrorActionPreference = 'Stop'

if (-not $AcceptanceArgs -or $AcceptanceArgs.Count -eq 0) {
    throw 'Pass arguments for TOOLS/d3d12-acceptance.py, for example --mode warp.'
}

$repo = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'virtual-desktop-lib.ps1')
Set-Location -LiteralPath $repo

$activeBefore = Get-ActiveVirtualDesktopId
$scope = Enter-TestVirtualDesktop
Write-Host "D3D12 acceptance virtual desktop: created=$scope active=$activeBefore"
$exitCode = 1
try {
    $acceptance = Join-Path $repo 'TOOLS/d3d12-acceptance.py'
    $runArgs = @($AcceptanceArgs)
    $hasMpv = @($runArgs | Where-Object {
        $_ -eq '--mpv' -or $_ -like '--mpv=*'
    }).Count -gt 0
    if (-not $hasMpv) {
        $runArgs = @('--mpv', 'build-clangcl-26100/mpv.exe') + $runArgs
    }
    $python = (Get-Command python -ErrorAction Stop).Source
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $python
    $psi.WorkingDirectory = $repo
    $psi.UseShellExecute = $false
    $env:D3D12_ACCEPTANCE_EXTRA_MPV_ARGS = '--window-minimized=yes'
    $childArgs = @($acceptance) + @($runArgs)
    if ($null -ne $psi.ArgumentList) {
        foreach ($arg in $childArgs) {
            [void]$psi.ArgumentList.Add([string]$arg)
        }
    } else {
        # Windows PowerShell 5.1/.NET Framework has no ArgumentList. All
        # arguments used by the acceptance runner are path/option strings;
        # quote them individually so spaces in the media/repository paths
        # remain one argument when Python is started.
        $quoted = foreach ($arg in $childArgs) {
            '"' + ([string]$arg).Replace('"', '\"') + '"'
        }
        $psi.Arguments = [string]::Join(' ', $quoted)
    }

    # Corral every mpv window onto the test virtual desktop: the window is
    # created minimized without activation, so finding and relocating it
    # never disturbs the foreground on the working desktop.
    $existingMpv = @((Get-Process -Name mpv -ErrorAction SilentlyContinue).Id)
    $settledMpv = [System.Collections.Generic.HashSet[int]]::new()
    $acceptanceProcess = [System.Diagnostics.Process]::Start($psi)
    while (-not $acceptanceProcess.HasExited) {
        foreach ($process in @(Get-Process -Name mpv -ErrorAction SilentlyContinue)) {
            if ($existingMpv -contains $process.Id -or
                $settledMpv.Contains($process.Id)) {
                continue
            }
            $process.Refresh()
            $hwnd = $process.MainWindowHandle
            if ($hwnd -eq [IntPtr]::Zero) {
                continue
            }
            try {
                if (Move-WindowToTestVirtualDesktop -Hwnd $hwnd) {
                    Restore-WindowWithoutActivation -Hwnd $hwnd
                    [void]$settledMpv.Add($process.Id)
                    Write-Host "D3D12 acceptance: mpv pid=$($process.Id) on test desktop (no focus steal)"
                }
            } catch {
                Write-Warning "Could not relocate mpv pid=$($process.Id): $($_.Exception.Message)"
            }
        }
        Start-Sleep -Milliseconds 20
        $acceptanceProcess.Refresh()
    }
    $acceptanceProcess.WaitForExit()
    $exitCode = $acceptanceProcess.ExitCode
    Remove-Item Env:D3D12_ACCEPTANCE_EXTRA_MPV_ARGS -ErrorAction SilentlyContinue
    $activeAfter = Get-ActiveVirtualDesktopId
    if ($activeAfter -ne $activeBefore) {
        throw "Active virtual desktop changed unexpectedly: $activeBefore -> $activeAfter"
    }
    Write-Host "D3D12 acceptance: active desktop unchanged ($activeAfter); relocated=$($settledMpv.Count)"
} finally {
    Remove-Item Env:D3D12_ACCEPTANCE_EXTRA_MPV_ARGS -ErrorAction SilentlyContinue
    Exit-TestVirtualDesktop
    Write-Host 'D3D12 acceptance virtual desktop: removed (no desktop switch)'
}

exit $exitCode

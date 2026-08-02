[CmdletBinding()]
param(
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]] $AcceptanceArgs
)

$ErrorActionPreference = 'Stop'

if (-not $AcceptanceArgs -or $AcceptanceArgs.Count -eq 0) {
    throw 'Pass arguments for TOOLS/d3d12-acceptance.py, for example --mode warp.'
}

Add-Type @'
using System;
using System.Runtime.InteropServices;

namespace MpvD3D12VirtualDesktop {
    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown),
        Guid("3F07F4BE-B107-441A-AF0F-39D82529072C")]
    interface IVirtualDesktop {
        bool IsViewVisible(IApplicationView view);
        Guid GetId();
        [return: MarshalAs(UnmanagedType.HString)] string GetName();
        [return: MarshalAs(UnmanagedType.HString)] string GetWallpaperPath();
        bool IsRemote();
    }

    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown),
        Guid("372E1D3B-38D3-42E4-A15B-8AB2B178F513")]
    interface IApplicationView {
        int GetIids(out uint count, out IntPtr iids);
        int GetRuntimeClassName(out IntPtr className);
        int GetTrustLevel(out int trustLevel);
        int SetFocus();
        int SwitchTo();
        int TryInvokeBack(IntPtr callback);
        int GetThumbnailWindow(out IntPtr hwnd);
        int GetMonitor(out IntPtr monitor);
        int GetVisibility(out int visibility);
        int SetCloak(int cloakType, int unknown);
        int GetPosition(ref Guid guid, out IntPtr position);
        int SetPosition(ref IntPtr position);
        int InsertAfterWindow(IntPtr hwnd);
        int GetExtendedFramePosition(out Rect rect);
        int GetAppUserModelId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        int SetAppUserModelId([MarshalAs(UnmanagedType.LPWStr)] string id);
        int IsEqualByAppUserModelId([MarshalAs(UnmanagedType.LPWStr)] string id,
                                    out int result);
        int GetViewState(out uint state);
        int SetViewState(uint state);
        int GetNeediness(out int neediness);
        int GetLastActivationTimestamp(out ulong timestamp);
        int SetLastActivationTimestamp(ulong timestamp);
        int GetVirtualDesktopId(out Guid guid);
        int SetVirtualDesktopId(ref Guid guid);
    }

    [StructLayout(LayoutKind.Sequential)]
    struct Rect { public int Left, Top, Right, Bottom; }

    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown),
        Guid("53F5CA0B-158F-4124-900C-057158060B27")]
    interface IVirtualDesktopManagerInternal {
        int GetCount();
        void MoveViewToDesktop(IApplicationView view, IVirtualDesktop desktop);
        bool CanViewMoveDesktops(IApplicationView view);
        IVirtualDesktop GetCurrentDesktop();
        void GetDesktops(out IntPtr desktops);
        [PreserveSig] int GetAdjacentDesktop(IVirtualDesktop from, int direction,
                                               out IVirtualDesktop desktop);
        void SwitchDesktop(IVirtualDesktop desktop);
        void SwitchDesktopAndMoveForegroundView(IVirtualDesktop desktop);
        IVirtualDesktop CreateDesktop();
        void MoveDesktop(IVirtualDesktop desktop, int index);
        void RemoveDesktop(IVirtualDesktop desktop, IVirtualDesktop fallback);
        IVirtualDesktop FindDesktop(ref Guid desktopId);
        void GetDesktopSwitchIncludeExcludeViews(IVirtualDesktop desktop,
                                                   out IntPtr include, out IntPtr exclude);
        void SetDesktopName(IVirtualDesktop desktop,
                            [MarshalAs(UnmanagedType.HString)] string name);
        void SetDesktopWallpaper(IVirtualDesktop desktop,
                                 [MarshalAs(UnmanagedType.HString)] string path);
        void UpdateWallpaperPathForAllDesktops([MarshalAs(UnmanagedType.HString)] string path);
        void CopyDesktopState(IApplicationView first, IApplicationView second);
        void CreateRemoteDesktop([MarshalAs(UnmanagedType.HString)] string path,
                                 out IVirtualDesktop desktop);
        void SwitchRemoteDesktop(IVirtualDesktop desktop, IntPtr switchType);
        void SwitchDesktopWithAnimation(IVirtualDesktop desktop);
        void GetLastActiveDesktop(out IVirtualDesktop desktop);
        void WaitForAnimationToComplete();
    }

    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown),
        Guid("1841C6D7-4F9D-42C0-AF41-8747538F10E5")]
    interface IApplicationViewCollection {
        int GetViews(out IntPtr views);
        int GetViewsByZOrder(out IntPtr views);
        int GetViewsByAppUserModelId(
            [MarshalAs(UnmanagedType.LPWStr)] string appId, out IntPtr views);
        int GetViewForHwnd(IntPtr hwnd, out IApplicationView view);
    }

    [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown),
        Guid("6D5140C1-7436-11CE-8034-00AA006009FA")]
    interface IServiceProvider10 {
        [return: MarshalAs(UnmanagedType.IUnknown)] object QueryService(
            ref Guid service, ref Guid riid);
    }

    public static class DesktopScope {
        static readonly Guid ShellClsid = new Guid(
            "C2F03A33-21F5-47FA-B4BB-156362A2F239");
        static readonly Guid InternalClsid = new Guid(
            "C5E0CDCA-7B6E-41B2-9FC4-D93975CC467B");
        static readonly Guid ViewCollectionIid = new Guid(
            "1841C6D7-4F9D-42C0-AF41-8747538F10E5");
        static IVirtualDesktopManagerInternal manager;
        static IApplicationViewCollection viewCollection;
        static IVirtualDesktop original;
        static IVirtualDesktop testDesktop;
        static Guid originalId;

        static void EnsureManager() {
            if (manager != null)
                return;
            var shell = (IServiceProvider10)Activator.CreateInstance(
                Type.GetTypeFromCLSID(ShellClsid));
            var service = InternalClsid;
            var iid = typeof(IVirtualDesktopManagerInternal).GUID;
            manager = (IVirtualDesktopManagerInternal)shell.QueryService(
                ref service, ref iid);
            var viewIid = ViewCollectionIid;
            viewCollection = (IApplicationViewCollection)shell.QueryService(
                ref viewIid, ref viewIid);
            Marshal.ReleaseComObject(shell);
        }

        public static string Enter() {
            EnsureManager();
            original = manager.GetCurrentDesktop();
            originalId = original.GetId();
            testDesktop = manager.CreateDesktop();
            var testId = testDesktop.GetId();
            return originalId.ToString("D") + "|" + testId.ToString("D");
        }

        public static string CurrentId() {
            EnsureManager();
            return manager.GetCurrentDesktop().GetId().ToString("D");
        }

        public static bool MoveWindow(IntPtr hwnd) {
            if (viewCollection == null || testDesktop == null)
                return false;
            IApplicationView view;
            var hr = viewCollection.GetViewForHwnd(hwnd, out view);
            if (hr != 0 || view == null)
                return false;
            var id = testDesktop.GetId();
            var setHr = view.SetVirtualDesktopId(ref id);
            try { Marshal.ReleaseComObject(view); } catch {}
            return setHr == 0;
        }

        public static void Leave() {
            if (manager == null || testDesktop == null)
                return;
            try {
                var fallback = manager.FindDesktop(ref originalId);
                manager.RemoveDesktop(testDesktop, fallback);
            } finally {
                try { Marshal.ReleaseComObject(testDesktop); } catch {}
                try { Marshal.ReleaseComObject(original); } catch {}
                testDesktop = null;
                original = null;
            }
        }
    }
}
'@

$repo = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $repo

$activeBefore = [MpvD3D12VirtualDesktop.DesktopScope]::CurrentId()
$scope = [MpvD3D12VirtualDesktop.DesktopScope]::Enter()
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

    $existingMpv = @((Get-Process -Name mpv -ErrorAction SilentlyContinue).Id)
    $movedMpv = [System.Collections.Generic.HashSet[int]]::new()
    $acceptanceProcess = [System.Diagnostics.Process]::Start($psi)
    while (-not $acceptanceProcess.HasExited) {
        foreach ($process in @(Get-Process -Name mpv -ErrorAction SilentlyContinue)) {
            if ($existingMpv -contains $process.Id -or
                $movedMpv.Contains($process.Id)) {
                continue
            }
            $hwnd = $process.MainWindowHandle
            if ($hwnd -eq [IntPtr]::Zero) {
                continue
            }
            try {
                if ([MpvD3D12VirtualDesktop.DesktopScope]::MoveWindow($hwnd)) {
                    [void]$movedMpv.Add($process.Id)
                    Write-Host "D3D12 acceptance: moved mpv pid=$($process.Id) to test desktop"
                }
            } catch {
                Write-Warning "Could not move mpv pid=$($process.Id): $($_.Exception.Message)"
            }
        }
        Start-Sleep -Milliseconds 50
        $acceptanceProcess.Refresh()
    }
    $acceptanceProcess.WaitForExit()
    $exitCode = $acceptanceProcess.ExitCode
    $activeAfter = [MpvD3D12VirtualDesktop.DesktopScope]::CurrentId()
    if ($activeAfter -ne $activeBefore) {
        throw "Active virtual desktop changed unexpectedly: $activeBefore -> $activeAfter"
    }
    Write-Host "D3D12 acceptance: active desktop unchanged ($activeAfter); moved=$($movedMpv.Count)"
} finally {
    [MpvD3D12VirtualDesktop.DesktopScope]::Leave()
    Write-Host 'D3D12 acceptance virtual desktop: removed (no desktop switch)'
}

exit $exitCode

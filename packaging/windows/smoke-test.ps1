# Opens dist/Robot-vs-exMBO-windows.zip as a player gets it, on a Windows without MSYS2: no game or
# player file ships, exmbo.exe finds every DLL it links, the package's Python imports what
# the preparation scripts need and the launcher's window stays open.
# Usage: powershell -File smoke-test.ps1 path\to\Robot-vs-exMBO-windows.zip
# Native signoff: run elevated (G7 firewall), result JSON defaults to the Desktop and the
# extracted temp tree is always removed; pass -ResultPath to choose another outside location.
param(
    [Parameter(Mandatory)][string]$Package,
    [switch]$NativeSignoff,
    [switch]$ConsentFirewall,
    [switch]$Vulkan,
    [switch]$AcknowledgeManual,
    [string]$ResultPath
)
$ErrorActionPreference = 'Stop'
# A player's PATH: a DLL found only in MSYS2 or another toolchain must not hide a missing one.
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\WindowsPowerShell\v1.0"
$work = Join-Path ([IO.Path]::GetTempPath()) ("sanctuary-smoke-" + [guid]::NewGuid())
# The whole run is inside try/finally: an exception during extraction or the pre-native checks
# must not leave the extracted tree behind either.
try {
Expand-Archive -LiteralPath $Package -DestinationPath $work
$tree = Join-Path $work 'Robot-vs-exMBO-windows'
$failed = @()

# The same names package.sh refuses to ship: game files and anything a player makes.
$forbidden = 'eboot.bin', 'sce_module', 'sce_sys', 'savedata', 'user', 'cache', '*.log', 'exmbo.ini',
    'settings.json', 'mods.json', 'patches.json', 'fsr4_shaders', 'nvngx_dlss*.dll', '*.spv', '*.pkg',
    '*.sprx', '*.prx'
$found = Get-ChildItem -LiteralPath $tree -Recurse -Force |
    Where-Object { $name = $_.Name; $forbidden | Where-Object { $name -like $_ } }
if ($found) { $failed += "files that must not ship: $($found.FullName -join ', ')" }

# A missing DLL stops the probe before main (0xC0000135).
$probe = Start-Process -FilePath (Join-Path $tree 'bin\exmbo.exe') -ArgumentList '--cpu-features' `
    -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $work 'probe.log')
$null = $probe.Handle  # without it ExitCode stays empty after WaitForExit(timeout)
if (-not $probe.WaitForExit(60000)) {
    Stop-Process -Id $probe.Id -Force
    $probe.WaitForExit()
    $failed += 'exmbo.exe --cpu-features did not finish in 60 s'
} elseif ($probe.ExitCode -ne 0) {
    $failed += ('exmbo.exe --cpu-features exited 0x{0:X}' -f $probe.ExitCode)
}
Get-Content (Join-Path $work 'probe.log')

# Online module: load the packed module the way the game loader does and resolve the three C
# exports. The loader lives in bin\ and opens bin\gpu\exmbonet.dll with
# LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 (0xA00), so libc++.dll and
# libwinpthread-1.dll resolve from bin\. PowerShell's own application directory is its install
# directory, so add bin\ as a user DLL directory and load with LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
# (application + AddDllDirectory paths + System32), which gives the module the same search set.
# Older packages put the DLL directly in bin\; accept that only as a fallback and name both paths
# when neither exists.
$netDll = Join-Path $tree 'bin\gpu\exmbonet.dll'
if (-not (Test-Path $netDll)) { $netDll = Join-Path $tree 'bin\exmbonet.dll' }
if (-not (Test-Path $netDll)) {
    $failed += 'exmbonet.dll not found at bin\gpu\exmbonet.dll or bin\exmbonet.dll'
} else {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NetLoad {
    [DllImport("kernel32", SetLastError = true)]
    public static extern bool SetDefaultDllDirectories(uint directoryFlags);
    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr AddDllDirectory(string path);
    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr LoadLibraryExW(string path, IntPtr file, uint flags);
    [DllImport("kernel32", SetLastError = true, CharSet = CharSet.Ansi)]
    public static extern IntPtr GetProcAddress(IntPtr module, string name);
    [DllImport("kernel32")]
    public static extern bool FreeLibrary(IntPtr module);
}
'@
    $binDir = Join-Path $tree 'bin'
    if (-not [NetLoad]::SetDefaultDllDirectories(0x1000)) {
        $failed += ('SetDefaultDllDirectories failed (0x{0:X})' -f [Runtime.InteropServices.Marshal]::GetLastWin32Error())
    } elseif ([NetLoad]::AddDllDirectory($binDir) -eq [IntPtr]::Zero) {
        $failed += ('AddDllDirectory failed (0x{0:X})' -f [Runtime.InteropServices.Marshal]::GetLastWin32Error())
    }
    $module = [NetLoad]::LoadLibraryExW($netDll, [IntPtr]::Zero, 0x1000)
    if ($module -eq [IntPtr]::Zero) {
        $failed += ('exmbonet.dll did not load (0x{0:X})' -f [Runtime.InteropServices.Marshal]::GetLastWin32Error())
    } else {
        foreach ($export in 'exmbonet_init', 'exmbonet_resolve', 'exmbonet_user_authenticated') {
            if ([NetLoad]::GetProcAddress($module, $export) -eq [IntPtr]::Zero) {
                $failed += "exmbonet.dll is missing $export"
            }
        }
        $null = [NetLoad]::FreeLibrary($module)
    }
    # Patch 0: the module must carry libcrypto's pinned version string (net_deps_build_info.cpp).
    $dllText = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($netDll))
    if ($dllText.IndexOf('OpenSSL 4.1.1 ') -lt 0) {
        $failed += 'exmbonet.dll does not carry the pinned OpenSSL 4.1.1 version text'
    }
    $server = Join-Path $tree 'bin\gvnet-server.exe'
    if (Test-Path $server) {
        $run = Start-Process -FilePath $server -ArgumentList '--help' -NoNewWindow -PassThru `
            -RedirectStandardOutput (Join-Path $work 'server.log')
        $null = $run.Handle
        if (-not $run.WaitForExit(30000)) {
            Stop-Process -Id $run.Id -Force
            $run.WaitForExit()
            $failed += 'gvnet-server.exe --help did not finish in 30 s'
        } elseif ($run.ExitCode -ne 0) {
            $failed += ('gvnet-server.exe --help exited 0x{0:X}' -f $run.ExitCode)
        }
    }
}

$launcher = Join-Path $tree 'exMBO-Launcher.exe'
$python = Join-Path $tree 'python\python.exe'
$check = Join-Path $work 'imports.py'
Set-Content -LiteralPath $check -Value @'
import sys, traceback
try:
    import PIL.Image, iced_x86
except Exception:
    traceback.print_exc()
    sys.exit(1)
print('imports: PIL', PIL.__version__, 'iced_x86')
'@
$script = Start-Process -FilePath $python -ArgumentList "`"$check`"" -NoNewWindow -PassThru `
    -RedirectStandardOutput (Join-Path $work 'script.log') -RedirectStandardError (Join-Path $work 'script.err')
$null = $script.Handle
if (-not $script.WaitForExit(60000)) {
    Stop-Process -Id $script.Id -Force
    $script.WaitForExit()
    $failed += 'python\python.exe did not finish in 60 s'
} elseif ($script.ExitCode -ne 0) {
    $failed += "python\python.exe could not import PIL or iced_x86 ($($script.ExitCode))"
}
Get-Content (Join-Path $work 'script.log'), (Join-Path $work 'script.err')

$window = Start-Process -FilePath $launcher -PassThru
Start-Sleep -Seconds 15
if ($window.HasExited) {
    $failed += "the launcher exited ($($window.ExitCode)) instead of staying open"
} else {
    Stop-Process -Id $window.Id -Force
    $window.WaitForExit()
}


$nativeExit = 0
if ($NativeSignoff) {
    # ---- Native-only shortlist (DESIGN §9.8) -------------------------------------------------
    # These are the checks Wine cannot prove. Game-driven items stay manual: this script records
    # them as MANUAL and exits 2 until the operator confirms with -AcknowledgeManual.
    $items = @()
    function Add-Item([string]$id, [string]$status, [string]$detail) {
        $script:items += [pscustomobject]@{ id = $id; status = $status; detail = $detail }
    }
    $nativeDir = Join-Path $work 'native'
    New-Item -ItemType Directory -Force -Path $nativeDir | Out-Null
    $serverPath = Join-Path $tree 'bin\gvnet-server.exe'
    $probePath = Join-Path $tree 'bin\exmbo.exe'
    $launcherPath = Join-Path $tree 'exMBO-Launcher.exe'

    if ($failed) { Add-Item 'hashes-exports' 'FAIL' ($failed -join '; ') }
    else { Add-Item 'hashes-exports' 'PASS' 'probe/DLL exports and package contents' }

    # G10: the server creates secret files with an owner-only, protected DACL at create.
    $codePath = Join-Path $nativeDir 'room-code'
    $server = Start-Process -FilePath $serverPath -PassThru -WindowStyle Hidden -ArgumentList @(
        '--port', '32400', '--status-port', '0', '--generate-room-code', '--room-code-out', $codePath)
    for ($i = 0; $i -lt 50 -and -not (Test-Path $codePath); $i++) { Start-Sleep -Milliseconds 100 }
    if (-not $server.HasExited) { Stop-Process -Id $server.Id -Force; $server.WaitForExit() }
    if (Test-Path $codePath) {
        $acl = Get-Acl $codePath
        $owner = (New-Object Security.Principal.NTAccount($acl.Owner)).Translate(
            [Security.Principal.SecurityIdentifier]).Value
        $foreign = @($acl.Access | Where-Object {
            $_.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value -ne $owner
        })
        $icacls = (& icacls $codePath 2>&1 | Out-String)
        Write-Host $icacls
        if ($acl.AreAccessRulesProtected -and $foreign.Count -eq 0) {
            Add-Item 'G10-secret-dacl' 'PASS' "owner-only protected DACL on $codePath"
        } else {
            Add-Item 'G10-secret-dacl' 'FAIL' "inherited or foreign ACEs on $codePath"
        }
    } else {
        Add-Item 'G10-secret-dacl' 'FAIL' 'gvnet-server.exe did not create the room-code file'
    }

    # G4: a second exclusive UDP bind on 3658 must fail.
    try {
        $a = New-Object Net.Sockets.Socket([Net.Sockets.AddressFamily]::InterNetwork,
            [Net.Sockets.SocketType]::Dgram, [Net.Sockets.ProtocolType]::Udp)
        $a.ExclusiveAddressUse = $true
        $a.Bind([Net.IPEndPoint]::new([Net.IPAddress]::Any, 3658))
        $b = New-Object Net.Sockets.Socket([Net.Sockets.AddressFamily]::InterNetwork,
            [Net.Sockets.SocketType]::Dgram, [Net.Sockets.ProtocolType]::Udp)
        $b.ExclusiveAddressUse = $true
        try {
            $b.Bind([Net.IPEndPoint]::new([Net.IPAddress]::Any, 3658))
            Add-Item 'G4-exclusive-bind' 'FAIL' 'second exclusive bind on 3658 succeeded'
        } catch {
            Add-Item 'G4-exclusive-bind' 'PASS' 'second exclusive bind on 3658 refused'
        } finally { $b.Dispose(); $a.Dispose() }
    } catch {
        Add-Item 'G4-exclusive-bind' 'SKIP' "3658 unavailable before the test: $($_.Exception.Message)"
    }

    # G11: WSAStartup -> WSACleanup -> WSAStartup on the real ws2_32, with a socket in between.
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativeNet {
    [DllImport("ws2_32")] public static extern int WSAStartup(ushort version, IntPtr data);
    [DllImport("ws2_32")] public static extern int WSACleanup();
    [DllImport("ws2_32")] public static extern IntPtr WSASocketW(int af, int type, int protocol,
        IntPtr info, uint group, uint flags);
    [DllImport("ws2_32")] public static extern int closesocket(IntPtr socket);
    [DllImport("kernel32", SetLastError = true)]
    public static extern bool GetHandleInformation(IntPtr handle, out uint flags);
}
'@
    $buf = [Runtime.InteropServices.Marshal]::AllocHGlobal(512)
    try {
        $first = [NativeNet]::WSAStartup(0x0202, $buf)
        $sock = [NativeNet]::WSASocketW(2, 2, 17, [IntPtr]::Zero, 0, 1) # WSA_FLAG_NO_HANDLE_INHERIT
        $flags = 0
        $inherit = [NativeNet]::GetHandleInformation($sock, [ref]$flags) -and (($flags -band 1) -ne 0)
        [void][NativeNet]::closesocket($sock)
        $clean = [NativeNet]::WSACleanup()
        $again = [NativeNet]::WSAStartup(0x0202, $buf)
        [void][NativeNet]::WSACleanup()
        if ($first -eq 0 -and $clean -eq 0 -and $again -eq 0 -and -not $inherit) {
            Add-Item 'G11-wsastartup' 'PASS' 'init/shutdown/init succeeded; socket handle not inheritable'
        } else {
            Add-Item 'G11-wsastartup' 'FAIL' "startup=$first cleanup=$clean again=$again inherit=$inherit"
        }
    } catch {
        Add-Item 'G11-wsastartup' 'FAIL' $_.Exception.Message
    } finally { [Runtime.InteropServices.Marshal]::FreeHGlobal($buf) }

    # G8 (loader half): decoys in CWD, the module's real bin\gpu directory and PATH must not be
    # the loaded modules. Use the directory of the DLL the loader found; do not assume bin\gpu.
    $decoyDir = Join-Path $nativeDir 'decoy'
    New-Item -ItemType Directory -Force -Path $decoyDir | Out-Null
    $decoys = 'wepoll.dll', 'libprotobuf.dll', 'libc++.dll'
    $netDllDir = if (Test-Path $netDll) { Split-Path $netDll -Parent } else { $null }
    if (-not $netDllDir) {
        Add-Item 'G8-decoy-loader' 'FAIL' 'exmbonet.dll not found; cannot place loader decoys'
    } else {
    # Only paths we actually created are decoys. Never overwrite a real dependency that the
    # fallback layout (bin\) puts beside the module, and compare exact paths so bin\libc++.dll
    # loaded normally is not mistaken for a decoy.
    $decoyPaths = @()
    foreach ($d in $decoys) {
        foreach ($dir in @($decoyDir, $tree, $netDllDir)) {
            if (-not $dir) { continue }
            $path = Join-Path $dir $d
            if (-not (Test-Path -LiteralPath $path)) {
                Set-Content -LiteralPath $path -Value 'decoy'
                $decoyPaths += $path
            }
        }
    }
    $oldPath = $env:PATH
    $env:PATH = "$decoyDir;$env:PATH"
    $decoyWindow = Start-Process -FilePath $launcherPath -PassThru
    Start-Sleep -Seconds 5
    # Mirror the normal smoke path: decide from the state *before* the forced stop. A killed
    # process has a non-zero ExitCode and must not be reported as a startup failure.
    $exitedEarly = $decoyWindow.HasExited
    $earlyCode = if ($exitedEarly) { $decoyWindow.ExitCode } else { $null }
    $bad = @()
    if (-not $exitedEarly) {
        $bad = @($decoyWindow.Modules | Where-Object { $decoyPaths -contains $_.FileName })
        Stop-Process -Id $decoyWindow.Id -Force; $decoyWindow.WaitForExit()
    }
    $env:PATH = $oldPath
    foreach ($path in $decoyPaths) {
        Remove-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
    }
    if ($exitedEarly) {
        Add-Item 'G8-decoy-loader' 'FAIL' "launcher exited before the loader check (code $earlyCode)"
    } elseif ($bad.Count -eq 0) {
        Add-Item 'G8-decoy-loader' 'PASS' 'no decoy wepoll/libprotobuf/libc++ module was loaded'
    } else {
        Add-Item 'G8-decoy-loader' 'FAIL' ($bad.FileName -join ', ')
    }
    }

    # G7: firewall status, and Add/Remove only with explicit consent (needs elevation).
    $firewall = Join-Path $tree 'firewall.ps1'
    if (Test-Path $firewall) {
        $status = (& powershell -NoProfile -ExecutionPolicy Bypass -File $firewall -Action Status 2>&1 | Out-String)
        Write-Host $status
        if ($ConsentFirewall) {
            $add = (& powershell -NoProfile -ExecutionPolicy Bypass -File $firewall -Action Add 2>&1 | Out-String)
            $addRc = $LASTEXITCODE
            $again = (& powershell -NoProfile -ExecutionPolicy Bypass -File $firewall -Action Status 2>&1 | Out-String)
            $remove = (& powershell -NoProfile -ExecutionPolicy Bypass -File $firewall -Action Remove 2>&1 | Out-String)
            $removeRc = $LASTEXITCODE
            if ($addRc -eq 0 -and $removeRc -eq 0) {
                Add-Item 'G7-firewall' 'PASS' 'Private-only rules added, shown and removed with consent'
            } else {
                Add-Item 'G7-firewall' 'FAIL' "add=$addRc remove=$removeRc"
            }
        } else {
            Add-Item 'G7-firewall' 'MANUAL' '-ConsentFirewall not given; run Add/Status/Remove on the cabinet'
        }
    } else {
        Add-Item 'G7-firewall' 'FAIL' 'firewall.ps1 missing from the package'
    }

    if ($Vulkan) {
        $v = Start-Process -FilePath $probePath -ArgumentList '--vulkan-only' -NoNewWindow -PassThru `
            -RedirectStandardOutput (Join-Path $nativeDir 'vulkan.log')
        $null = $v.Handle
        if ($v.WaitForExit(120000) -and $v.ExitCode -eq 0) {
            Add-Item 'V1-vulkan' 'PASS' ((Get-Content (Join-Path $nativeDir 'vulkan.log') | Select-Object -First 3) -join ' ')
        } else {
            Add-Item 'V1-vulkan' 'FAIL' "exit=$($v.ExitCode)"
        }
    }

    Add-Item 'G6-child-socket' 'MANUAL' 'start a child with bInheritHandles=TRUE and confirm recv on the login/P2P sockets fails'
    Add-Item 'G10-client-diag' 'MANUAL' 'run the game with EXMBO_NET_DIAGNOSTICS=1 and check user/net-diag + JSONL with icacls/GetSecurityInfo'
    Add-Item 'G8-modified-dll' 'MANUAL' 'flip a byte in bin\gpu\exmbonet.dll and confirm the startup hash check refuses it and plays offline'
    if ($AcknowledgeManual) {
        foreach ($item in $items) {
            if ($item.status -eq 'MANUAL') { $item.status = 'PASS'; $item.detail = 'operator-confirmed: ' + $item.detail }
        }
    }

    $manual = @($items | Where-Object { $_.status -eq 'MANUAL' })
    $fails = @($items | Where-Object { $_.status -eq 'FAIL' })
    $hostName = if ($env:COMPUTERNAME) { $env:COMPUTERNAME } else { 'unknown' }
    if (-not $ResultPath) {
        # Never write the result inside the temporary extraction: $work is removed below.
        $desktop = [Environment]::GetFolderPath('Desktop')
        if (-not $desktop) { $desktop = $env:USERPROFILE }
        if (-not $desktop) { $desktop = (Get-Location).Path }
        $ResultPath = Join-Path $desktop "sanctuary-native-signoff-$hostName.json"
    }
    $ResultPath = [IO.Path]::GetFullPath($ResultPath)
    if ($ResultPath.StartsWith($work, [StringComparison]::OrdinalIgnoreCase)) {
        throw "-ResultPath must be outside the temporary extraction ($work)"
    }
    [pscustomobject]@{
        host = $hostName
        date = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
        package = (Resolve-Path -LiteralPath $Package).Path
        items = $items
        manual_pending = $manual.Count
        passed = ($fails.Count -eq 0 -and $manual.Count -eq 0)
        note = 'Native Windows checks. Functional rows A1/A2/B1/B2/D1/A5/E1 still need the match run.'
    } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $ResultPath
    Write-Host "native signoff: $ResultPath"
    $items | ForEach-Object { Write-Host ("{0,-20} {1,-7} {2}" -f $_.id, $_.status, $_.detail) }
    if ($fails.Count -gt 0) { $nativeExit = 1 }
    elseif ($manual.Count -gt 0) {
        Write-Host 'MANUAL items remain; rerun with -AcknowledgeManual after the checklist.'
        $nativeExit = 2
    }
}
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
if ($NativeSignoff) { exit $nativeExit }

if ($failed) {
    $failed | ForEach-Object { Write-Host "FAIL: $_" }
    exit 1
}
Write-Host 'OK: the package opens without MSYS2'

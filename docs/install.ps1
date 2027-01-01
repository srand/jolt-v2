# Installs Jolt's client on Windows (DIST-011):
#
#   irm https://srand.github.io/jolt-v2/install.ps1 | iex
#
# It downloads the newest release from https://github.com/srand/jolt-v2,
# checks its SHA-256, puts jolt.exe in %LOCALAPPDATA%\Programs\jolt and adds
# that directory to your PATH. It needs no administrator. Run it again to
# upgrade.
#
# Environment:
#   JOLT_VERSION      the release to install, such as 2027.1.1
#   JOLT_INSTALL_DIR  the directory to install jolt.exe in
#
# It runs in Windows PowerShell 5.1 and PowerShell 7. It is one block, so
# that it leaves no variables in the session it is piped into, and it fails
# with throw, which leaves that session open.
& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'  # its drawing slows 5.1's downloads down
    $releases = 'https://github.com/srand/jolt-v2/releases'
    $platforms = 'linux-amd64, macos-arm64 and windows-amd64'

    function Get-File([string] $url, [string] $file, [string] $hint) {
        try {
            Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $file
        } catch {
            throw "can't download ${url}: $($_.Exception.Message)$hint"
        }
    }

    if ($PSVersionTable.PSEdition -eq 'Core' -and -not $IsWindows) {
        throw "install.ps1 is for Windows; install.sh installs Jolt on Linux and macOS."
    }
    # The machine's own, also in an emulated PowerShell.
    $arch = [Environment]::GetEnvironmentVariable('PROCESSOR_ARCHITECTURE', 'Machine').ToLowerInvariant()
    if ($arch -ne 'amd64') {
        throw "Jolt has no release for windows-$arch, only for $platforms."
    }

    $version = $env:JOLT_VERSION
    if ($version -and $version -notmatch '^[0-9.]+$') {
        throw "JOLT_VERSION is $version, which isn't a version such as 2027.1.1"
    }

    # Windows PowerShell 5.1 may offer older versions of TLS only.
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $dir = $env:JOLT_INSTALL_DIR
    if (-not $dir) { $dir = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'Programs\jolt' }
    $dir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($dir).TrimEnd('\')
    $program = Join-Path $dir 'jolt.exe'

    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    # In the directory itself, so that the last step replaces the program
    # within one volume: the old one or the new one, never a part of one.
    $tmp = Join-Path $dir ('.jolt-install.' + [IO.Path]::GetRandomFileName())
    New-Item -ItemType Directory -Path $tmp | Out-Null
    try {
        $sumsFile = Join-Path $tmp 'SHA256SUMS'
        if ($version) {
            Get-File "$releases/download/v$version/SHA256SUMS" $sumsFile " Is $version a release of Jolt? $releases lists them."
            $sums = @(Get-Content $sumsFile)
        } else {
            $url = "$releases/latest/download/SHA256SUMS"
            Get-File $url $sumsFile ''
            $sums = @(Get-Content $sumsFile)
            foreach ($line in $sums) {
                if ($line -match '\sjolt-([0-9][0-9.]*)-') { $version = $Matches[1]; break }
            }
            if (-not $version) { throw "$url names no version of Jolt" }
        }

        $archive = "jolt-$version-windows-amd64.zip"
        $expected = ''
        foreach ($line in $sums) {
            if ($line -match '^([0-9a-f]{64}) [ *](\S+)$' -and $Matches[2] -eq $archive) { $expected = $Matches[1] }
        }
        if (-not $expected) {
            throw "the release's SHA256SUMS has no checksum for $archive. Nothing is installed."
        }

        Write-Host "Downloading Jolt $version for windows-amd64"
        $zip = Join-Path $tmp $archive
        Get-File "$releases/download/v$version/$archive" $zip ''
        $stream = [IO.File]::OpenRead($zip)
        $hasher = [Security.Cryptography.SHA256]::Create()
        try {
            $actual = [BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '').ToLowerInvariant()
        } finally {
            $stream.Dispose()
            $hasher.Dispose()
        }
        if ($actual -ne $expected) {
            throw "the SHA-256 of $archive is $actual, and the release's SHA256SUMS says $expected. Nothing is installed."
        }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $unpacked = Join-Path $tmp 'unpacked'
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $unpacked)
        $new = Join-Path $unpacked 'jolt.exe'

        if (Test-Path -LiteralPath $program) {
            # Windows doesn't let a running program be replaced.
            try {
                [IO.File]::Open($program, 'Open', 'ReadWrite', 'None').Dispose()
            } catch {
                throw "can't replace ${program}: $($_.Exception.InnerException.Message) Is jolt running, in an editor for example? Close it and try again."
            }
            [IO.File]::Replace($new, $program, [NullString]::Value)
        } else {
            [IO.File]::Move($new, $program)
        }
    } finally {
        Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
    Write-Host "Installed Jolt $version as $program"

    # The user's PATH as the registry has it, with its %VARIABLES% left as
    # they are.
    $key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Environment')
    try {
        $path = [string] $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
        $entries = @($path -split ';' | Where-Object { $_ } |
            ForEach-Object { [Environment]::ExpandEnvironmentVariables($_).TrimEnd('\') })
        if ($entries -notcontains $dir) {
            $path = (@($path.TrimEnd(';'), $dir) | Where-Object { $_ }) -join ';'
            $key.SetValue('Path', $path, 'ExpandString')
            # Tells running programs, such as the desktop, that the
            # environment changed: a registry value alone doesn't.
            [Environment]::SetEnvironmentVariable('JOLT_INSTALL_NOTIFY', $null, 'User')
            Write-Host "Added $dir to your PATH. Terminals that are open already need a restart to see it."
        }
    } finally {
        $key.Dispose()
    }
    if (@($env:Path -split ';' | ForEach-Object { $_.TrimEnd('\') }) -notcontains $dir) {
        $env:Path = $env:Path.TrimEnd(';') + ';' + $dir
    }
    $first = Get-Command jolt -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($first -and $first.Source -ne $program) {
        Write-Warning "another jolt comes first on PATH: $($first.Source)"
    }
}

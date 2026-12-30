#!/usr/bin/env powershell
# Install Python 3.9 for x64 and x86 in order to build wheels on Windows.

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'
# Disable progress bar to avoid getting the
# '"Access is denied" 0x5 occurred while reading the console output buffer'
# error when running on kokoro (i.e. in non-interactive mode)
$global:ProgressPreference = 'SilentlyContinue'

trap {
    $ErrorActionPreference = "Continue"
    Write-Error $_
    exit 1
}

# Avoid "Could not create SSL/TLS secure channel"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Install-Python {
    Param(
        [string]$PythonVersion,
        [string]$PythonInstaller,
        [string]$PythonInstallPath,
        [string]$PythonInstallerHash,
        [string]$PythonInstallerHashAlgorithm = "MD5"
    )
    $PythonInstallerUrl = "https://www.python.org/ftp/python/$PythonVersion/$PythonInstaller.exe"
    $PythonInstallerPath = "C:\tools\$PythonInstaller.exe"

    # Downloads installer
    Write-Host "Downloading the Python installer: $PythonInstallerUrl => $PythonInstallerPath"
    Invoke-WebRequest -Uri $PythonInstallerUrl -OutFile $PythonInstallerPath

    # Validates checksum
    $HashFromDownload = Get-FileHash -Path $PythonInstallerPath -Algorithm $PythonInstallerHashAlgorithm
    if ($HashFromDownload.Hash -ne $PythonInstallerHash) {
        throw "Invalid Python installer: failed checksum!"
    }
    Write-Host "Python installer $PythonInstallerPath validated."

    # Installs Python
    & $PythonInstallerPath /passive InstallAllUsers=1 PrependPath=1 Include_test=0 TargetDir=$PythonInstallPath
    if (-Not $?) {
        throw "The Python installation exited with error!"
    }

    # NOTE(lidiz) Even if the install command finishes in the script, that
    # doesn't mean the Python installation is finished. If using "ps" to check
    # for running processes, you might see ongoing installers at this point.
    # So, we needs this "hack" to reliably validate that the Python binary is
    # functioning properly.

    # Wait for the installer process
    Wait-Process -Name $PythonInstaller -Timeout 300
    Write-Host "Installation process exits normally."

    # Validate Python binary
    $PythonBinary = "$PythonInstallPath\python.exe"
    & $PythonBinary -c 'print(42)'
    Write-Host "Python binary works properly."

    # Installs pip
    & $PythonBinary -m ensurepip --user

    Write-Host "Python $PythonVersion installed by $PythonInstaller at $PythonInstallPath."
}

# Python 3.10
$Python310x86Config = @{
    PythonVersion = "3.10.3"
    PythonInstaller = "python-3.10.3"
    PythonInstallPath = "C:\Python310_32bit"
    PythonInstallerHash = "6a336cb2aca62dd05805316ab3aaf2b5"
}
Install-Python @Python310x86Config

$Python310x64Config = @{
    PythonVersion = "3.10.3"
    PythonInstaller = "python-3.10.3-amd64"
    PythonInstallPath = "C:\Python310"
    PythonInstallerHash = "9ea305690dbfd424a632b6a659347c1e"
}
Install-Python @Python310x64Config

# Python 3.12
$Python312x86Config = @{
    PythonVersion = "3.12.0"
    PythonInstaller = "python-3.12.0rc2"
    PythonInstallPath = "C:\Python312_32bit"
    PythonInstallerHash = "c7bfbde3b07a7bd013043640ca475b8c"
}
Install-Python @Python312x86Config

$Python312x64Config = @{
    PythonVersion = "3.12.0"
    PythonInstaller = "python-3.12.0rc2-amd64"
    PythonInstallPath = "C:\Python312"
    PythonInstallerHash = "ea1993b5227fa4c8f45a06f5fbdd23b3"
}
Install-Python @Python312x64Config

# Python 3.10 and 3.12 above are enough to build the stable ABI wheels.
# Basic tests run against every supported version, so they also need
# Python 3.11 and 3.13-3.15. PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS is set
# by tools/internal_ci/windows/grpc_run_tests_matrix.bat and inherited through
# prepare_build_windows.bat as a regular environment variable.
Write-Host "PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS=$env:PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS"
if ($env:PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS -eq 'true') {
    # Python 3.11
    $Python311x86Config = @{
        PythonVersion = "3.11.0"
        PythonInstaller = "python-3.11.0rc1"
        PythonInstallPath = "C:\Python311_32bit"
        PythonInstallerHash = "d2e5420e53d9e71c82b4a19763dbaa12"
    }
    Install-Python @Python311x86Config

    $Python311x64Config = @{
        PythonVersion = "3.11.0"
        PythonInstaller = "python-3.11.0rc1-amd64"
        PythonInstallPath = "C:\Python311"
        PythonInstallerHash = "5943d8702e40a5ccd62e5a8d4c8852aa"
    }
    Install-Python @Python311x64Config

    # Python 3.13
    $Python313x86Config = @{
        PythonVersion = "3.13.0"
        PythonInstaller = "python-3.13.0rc2"
        PythonInstallPath = "C:\Python313_32bit"
        PythonInstallerHash = "647f429b5584d9ee2dd02fdc9c61a38e"
    }
    Install-Python @Python313x86Config

    $Python313x64Config = @{
        PythonVersion = "3.13.0"
        PythonInstaller = "python-3.13.0rc2-amd64"
        PythonInstallPath = "C:\Python313"
        PythonInstallerHash = "0af5ad8734962267323ef45f384de3aa"
    }
    Install-Python @Python313x64Config

    # Python 3.14
    $Python314x86Config = @{
        PythonVersion = "3.14.0"
        PythonInstaller = "python-3.14.0rc1"
        PythonInstallPath = "C:\Python314_32bit"
        PythonInstallerHash = "bad58261535240afd04f6e98510321df"
    }
    Install-Python @Python314x86Config

    $Python314x64Config = @{
        PythonVersion = "3.14.0"
        PythonInstaller = "python-3.14.0rc1-amd64"
        PythonInstallPath = "C:\Python314"
        PythonInstallerHash = "b674030fe04f2d5c4c1385237998a10c"
    }
    Install-Python @Python314x64Config

    # Python 3.15
    # python.org only publishes SHA-256 (not MD5) for 3.15.0rc1 installers,
    # so these configs override the default hash algorithm.
    $Python315x86Config = @{
        PythonVersion = "3.15.0"
        PythonInstaller = "python-3.15.0rc1"
        PythonInstallPath = "C:\Python315_32bit"
        PythonInstallerHash = "faddd74cbcfd5b7d8a66fafb49477ad45841fd61c20ff0664e702b0e0b02fa03"
        PythonInstallerHashAlgorithm = "SHA256"
    }
    Install-Python @Python315x86Config

    $Python315x64Config = @{
        PythonVersion = "3.15.0"
        PythonInstaller = "python-3.15.0rc1-amd64"
        PythonInstallPath = "C:\Python315"
        PythonInstallerHash = "be7efa348927146eec51e3f8fd8381a92882ff6e4275c7a2fe003624719e6e5e"
        PythonInstallerHashAlgorithm = "SHA256"
    }
    Install-Python @Python315x64Config
}

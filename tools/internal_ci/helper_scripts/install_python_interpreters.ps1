#!/usr/bin/env powershell
# Install the CPython interpreters (x64 and x86) needed to build and test
# gRPC Python on Windows.
#
# Which Python versions get installed comes from python_versions.ps1, which is
# generated from build_handwritten.yaml:
# - $StableAbiPythonVersions by default (enough to build stable ABI wheels).
# - $SupportedPythonVersions when PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS
#   is "true" (set by grpc_run_tests_matrix.bat for basic tests).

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

# Installer details for each Python version, as a list of Install-Python
# arguments (x86 first, then x64). When adding a new Python version to
# build_handwritten.yaml, add its installers here as well.
$PythonInstallerConfigs = @{
    "3.10" = @(
        @{
            PythonVersion = "3.10.3"
            PythonInstaller = "python-3.10.3"
            PythonInstallPath = "C:\Python310_32bit"
            PythonInstallerHash = "6a336cb2aca62dd05805316ab3aaf2b5"
        },
        @{
            PythonVersion = "3.10.3"
            PythonInstaller = "python-3.10.3-amd64"
            PythonInstallPath = "C:\Python310"
            PythonInstallerHash = "9ea305690dbfd424a632b6a659347c1e"
        }
    )
    "3.11" = @(
        @{
            PythonVersion = "3.11.0"
            PythonInstaller = "python-3.11.0rc1"
            PythonInstallPath = "C:\Python311_32bit"
            PythonInstallerHash = "d2e5420e53d9e71c82b4a19763dbaa12"
        },
        @{
            PythonVersion = "3.11.0"
            PythonInstaller = "python-3.11.0rc1-amd64"
            PythonInstallPath = "C:\Python311"
            PythonInstallerHash = "5943d8702e40a5ccd62e5a8d4c8852aa"
        }
    )
    "3.12" = @(
        @{
            PythonVersion = "3.12.0"
            PythonInstaller = "python-3.12.0rc2"
            PythonInstallPath = "C:\Python312_32bit"
            PythonInstallerHash = "c7bfbde3b07a7bd013043640ca475b8c"
        },
        @{
            PythonVersion = "3.12.0"
            PythonInstaller = "python-3.12.0rc2-amd64"
            PythonInstallPath = "C:\Python312"
            PythonInstallerHash = "ea1993b5227fa4c8f45a06f5fbdd23b3"
        }
    )
    "3.13" = @(
        @{
            PythonVersion = "3.13.0"
            PythonInstaller = "python-3.13.0rc2"
            PythonInstallPath = "C:\Python313_32bit"
            PythonInstallerHash = "647f429b5584d9ee2dd02fdc9c61a38e"
        },
        @{
            PythonVersion = "3.13.0"
            PythonInstaller = "python-3.13.0rc2-amd64"
            PythonInstallPath = "C:\Python313"
            PythonInstallerHash = "0af5ad8734962267323ef45f384de3aa"
        }
    )
    "3.14" = @(
        @{
            PythonVersion = "3.14.0"
            PythonInstaller = "python-3.14.0rc1"
            PythonInstallPath = "C:\Python314_32bit"
            PythonInstallerHash = "bad58261535240afd04f6e98510321df"
        },
        @{
            PythonVersion = "3.14.0"
            PythonInstaller = "python-3.14.0rc1-amd64"
            PythonInstallPath = "C:\Python314"
            PythonInstallerHash = "b674030fe04f2d5c4c1385237998a10c"
        }
    )
    # python.org only publishes SHA-256 (not MD5) for 3.15.0rc1 installers,
    # so these configs override the default hash algorithm.
    "3.15" = @(
        @{
            PythonVersion = "3.15.0"
            PythonInstaller = "python-3.15.0rc1"
            PythonInstallPath = "C:\Python315_32bit"
            PythonInstallerHash = "faddd74cbcfd5b7d8a66fafb49477ad45841fd61c20ff0664e702b0e0b02fa03"
            PythonInstallerHashAlgorithm = "SHA256"
        },
        @{
            PythonVersion = "3.15.0"
            PythonInstaller = "python-3.15.0rc1-amd64"
            PythonInstallPath = "C:\Python315"
            PythonInstallerHash = "be7efa348927146eec51e3f8fd8381a92882ff6e4275c7a2fe003624719e6e5e"
            PythonInstallerHashAlgorithm = "SHA256"
        }
    )
}

# Defines $SupportedPythonVersions and $StableAbiPythonVersions.
. "$PSScriptRoot\python_versions.ps1"

# PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS is set by
# tools/internal_ci/windows/grpc_run_tests_matrix.bat and inherited through
# prepare_build_windows.bat as a regular environment variable.
if ($env:PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS -eq 'true') {
    $PythonVersionsToInstall = $SupportedPythonVersions
} else {
    $PythonVersionsToInstall = $StableAbiPythonVersions
}
Write-Host "PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS=$env:PREPARE_BUILD_INSTALL_DEPS_PYTHON_BASIC_TESTS"
Write-Host "Installing Python versions: $($PythonVersionsToInstall -join ', ')"

foreach ($Version in $PythonVersionsToInstall) {
    if (-Not $PythonInstallerConfigs.ContainsKey($Version)) {
        throw "No installer configured for Python $Version in install_python_interpreters.ps1"
    }
    foreach ($Config in $PythonInstallerConfigs[$Version]) {
        Install-Python @Config
    }
}

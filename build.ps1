# Build the Windows ARM64 compiler and runtime using the repository Makefiles.
[CmdletBinding()]
param(
    [ValidateRange(1, 1024)][int]$Jobs = 4,
    [string]$MakePath,
    [string]$LlvmBin
)

$ErrorActionPreference = 'Stop'

function Find-GnuMake {
    if ($MakePath) {
        $candidates = @(Get-Item -LiteralPath $MakePath)
    } else {
        $names = 'make.exe', 'gmake.exe', 'mingw32-make.exe', 'gnumake.exe'
        $candidates = @(Get-Command $names -CommandType Application -All -ErrorAction SilentlyContinue |
            ForEach-Object { Get-Item -LiteralPath $_.Source })
        $dirs = @("$env:ProgramFiles\GnuWin32\bin", "${env:ProgramFiles(x86)}\GnuWin32\bin",
            "$env:USERPROFILE\scoop\apps\make\current\bin", "$env:ProgramData\chocolatey\bin",
            "$env:SystemDrive\msys64\ucrt64\bin", "$env:SystemDrive\msys64\clangarm64\bin",
            "$env:SystemDrive\msys64\mingw64\bin", "$env:LOCALAPPDATA\Microsoft\WinGet\Links",
            "$env:ProgramFiles\WinGet\Links")
        foreach ($dir in $dirs) {
            foreach ($name in $names) {
                $candidates += @(Get-Item -LiteralPath "$dir\$name" -ErrorAction SilentlyContinue)
            }
        }
        # Also recognize native builds from the GNU Make source distribution.
        $repo = Get-Item -LiteralPath $PSScriptRoot
        $primary = if ($repo.Parent.Name -eq '.worktrees') { $repo.Parent.Parent } else { $repo }
        $relative = 'bootstrap\build\gnu-make\make-*\WinRel\gnumake.exe'
        foreach ($pattern in "$PSScriptRoot\$relative", "$primary\.worktrees\*\$relative") {
            $candidates += @(Get-Item -Path $pattern -ErrorAction SilentlyContinue)
        }
    }
    foreach ($candidate in $candidates) {
        $version = & $candidate.FullName --version 2>$null
        if ($LASTEXITCODE -eq 0 -and $version -match '^GNU Make ' -and
            $version -match '(Windows32|mingw|windows-gnu|windows-msvc)') { return $candidate }
    }
    throw 'GNU Make was not found. Run winget install --exact --id ezwinports.make --source winget or pass -MakePath C:\path\to\make.exe.'
}

function Find-LlvmBin {
    if ($LlvmBin) {
        $dirs = @($LlvmBin)
    } else {
        $dirs = @(Get-Command clang.exe -CommandType Application -All -ErrorAction SilentlyContinue |
            ForEach-Object { Split-Path -Parent $_.Source })
        $dirs += "$env:ProgramFiles\LLVM\bin", "$env:USERPROFILE\scoop\apps\llvm\current\bin"
        if ($env:LLVMInstallDir) { $dirs += "$env:LLVMInstallDir\bin" }
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path -LiteralPath $vswhere) {
            $dirs += @(& $vswhere -products '*' -find 'VC\Tools\Llvm\**\bin\clang.exe' |
                ForEach-Object { Split-Path -Parent $_ })
        }
    }
    foreach ($dir in $dirs) {
        if ((Test-Path -LiteralPath "$dir\clang.exe" -PathType Leaf) -and
            (Test-Path -LiteralPath "$dir\llvm-ar.exe" -PathType Leaf) -and
            (Test-Path -LiteralPath "$dir\lld-link.exe" -PathType Leaf)) {
            $target = & "$dir\clang.exe" -dumpmachine
            if ($LASTEXITCODE -eq 0 -and $target -like 'aarch64-*-windows-msvc*') {
                return (Get-Item -LiteralPath $dir).FullName
            }
        }
    }
    throw 'ARM64 Windows LLVM (clang.exe, llvm-ar.exe and lld-link.exe) was not found. Install native LLVM or pass -LlvmBin C:\path\to\LLVM\bin.'
}

$make = Find-GnuMake
$llvm = Find-LlvmBin
Write-Host "GNU Make: $($make.FullName)"
Write-Host "LLVM:     $llvm"
$originalPath = $env:PATH
try {
    $env:PATH = "$llvm;$($make.DirectoryName);$originalPath"
    # Give recursive Make a bare command name even when its installation path has spaces.
    & $make.FullName -C $PSScriptRoot "-j$Jobs" "MAKE=$($make.Name)" CC=clang AR=llvm-ar compiler
    $code = $LASTEXITCODE
} finally {
    $env:PATH = $originalPath
}
if ($code -eq 0) { Write-Host "Built $PSScriptRoot\bootstrap\build\windows-arm64\bhopc.exe" }
exit $code

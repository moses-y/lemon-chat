# Windows desktop build. The batch launcher prepares the compiler and options.

$ErrorActionPreference = 'Stop'
$source = Split-Path -Parent $PSScriptRoot
Set-Location -LiteralPath $source
if ($env:LEMON_DESKTOP_BUILD_DIR)
{
    $build = [IO.Path]::GetFullPath($env:LEMON_DESKTOP_BUILD_DIR)
    $package = Join-Path $build 'package'
}
else
{
    $root = [IO.Path]::GetFullPath((Join-Path $source '..\..\..\buildresult'))
    $build = Join-Path $root 'intermediate\desktop\windows-x86_64'
    $package = Join-Path $root 'desktop\windows-x86_64'
}
$config = $env:DESKTOP_CONFIG
$checks = $env:DESKTOP_TESTS -eq 'ON'
$outputMode = $env:DESKTOP_OUTPUT
$interactive = ![Console]::IsInputRedirected
$color = ![Console]::IsOutputRedirected -and !(Test-Path Env:NO_COLOR) -and $env:TERM -ne 'dumb'
$stageCount = 3
if ($checks)
{
    $stageCount++
}
$stageNumber = 0
$warningCount = 0

function Write-DesktopLine
{
    param([string]$Text, [string]$Tint, [switch]$Hidden)

    if ($Hidden)
    {
        return
    }
    if ($color -and $Tint)
    {
        Write-Host $Text -ForegroundColor $Tint
    }
    else
    {
        Write-Host $Text
    }
}

function Get-DesktopJobs
{
    $maximum = [Environment]::ProcessorCount
    Write-DesktopLine "Maximum parallel jobs: $maximum (logical CPUs)"
    if ($env:DESKTOP_JOBS)
    {
        if ($env:DESKTOP_JOBS -notmatch '^[1-9][0-9]*$' -or [long]$env:DESKTOP_JOBS -gt $maximum)
        {
            throw "Choose between 1 and $maximum jobs."
        }
        return [int]$env:DESKTOP_JOBS
    }
    if ($env:CMAKE_BUILD_PARALLEL_LEVEL)
    {
        if ($env:CMAKE_BUILD_PARALLEL_LEVEL -notmatch '^[1-9][0-9]*$')
        {
            throw 'CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer.'
        }
        return [int]$env:CMAKE_BUILD_PARALLEL_LEVEL
    }
    if (!$interactive)
    {
        return $maximum
    }

    $suggested = $maximum
    try
    {
        Add-Type -AssemblyName Microsoft.VisualBasic
        $system = New-Object Microsoft.VisualBasic.Devices.ComputerInfo
        $available = [int][Math]::Floor($system.AvailablePhysicalMemory / 1MB)
        $memoryJobs = [int][Math]::Floor(($available - 1024) / 1536)
        $suggested = [Math]::Min($maximum, [Math]::Max(1, $memoryJobs))
        Write-DesktopLine "Suggested jobs: $suggested ($available MiB available)"
    }
    catch
    {
        Write-DesktopLine 'Memory information unavailable. Using the CPU count.'
    }
    while ($true)
    {
        $answer = (Read-Host "Parallel jobs (1 to $maximum) [$suggested]").Trim()
        if (!$answer)
        {
            return $suggested
        }
        if ($answer -match '^[1-9][0-9]*$' -and $answer.Length -le "$maximum".Length -and [int]$answer -le $maximum)
        {
            return [int]$answer
        }
        Write-DesktopLine "Enter a whole number from 1 to $maximum." Yellow
    }
}

function Invoke-DesktopStage
{
    param([string]$Name, [string]$Program, [string[]]$ToolArguments)

    $script:stageNumber++
    Write-DesktopLine "`n[$stageNumber/$stageCount] $Name" Cyan
    $timer = [Diagnostics.Stopwatch]::StartNew()
    # Compilers send ordinary warnings to stderr. Check the process exit code.
    $tool = Get-Command $Program -CommandType Application -ErrorAction Stop | Select-Object -First 1
    $renderLine =
    {
        $line = [string]$_
        if ($line -match 'error:|CMake Error|^FAILED:|^ninja: build stopped|error [A-Z]+\d+:')
        {
            Write-DesktopLine $line Red
        }
        elseif ($line -match 'warning:|CMake .*warning|warning [A-Z]+\d+:')
        {
            $script:warningCount++
            Write-DesktopLine $line Yellow
        }
        else
        {
            $progress = $line -match '^(\s*$|-- | *\* |\[[ 0-9]+[/%]| *[0-9]+/[0-9]+ Test)'
            Write-DesktopLine $line -Hidden:($outputMode -eq 'compact' -and $progress)
            if ($outputMode -eq 'compact' -and $line -match '^\[(\d+)/(\d+)\]')
            {
                $done = [int]$Matches[1]
                $total = [int]$Matches[2]
                if ($total -ge 20 -and $done -lt $total -and ($done * 4) % $total -lt 4)
                {
                    Write-DesktopLine "    $done of $total steps" Cyan
                }
            }
        }
    }
    $ErrorActionPreference = 'Continue'
    & $tool.Source @ToolArguments 2>&1 | ForEach-Object -Process $renderLine
    $status = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($status -ne 0)
    {
        throw "$Name failed with exit code $status."
    }
    Write-DesktopLine ('Finished in {0:F1}s' -f $timer.Elapsed.TotalSeconds) Green
}

try
{
    Write-DesktopLine "Lemon Chat desktop | Windows | $config" Cyan
    $jobs = Get-DesktopJobs
    if (!$outputMode -and $interactive)
    {
        $answer = (Read-Host 'Show compiler progress for each file? (Y/n) [y]').Trim()
        if ($answer -match '^(n|no)$')
        {
            $outputMode = 'compact'
        }
    }
    if (!$outputMode)
    {
        $outputMode = 'verbose'
    }

    & "$PSScriptRoot\clean-build.ps1" -SourceDirectory $source -BuildDirectory $build -Mode $env:DESKTOP_CLEAN_MODE
    if ($LASTEXITCODE -ne 0)
    {
        exit 1
    }
    $null = [IO.Directory]::CreateDirectory($build)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    Write-DesktopLine "Parallel jobs: $jobs    Output: $outputMode    Checks: $env:DESKTOP_TESTS"
    Write-DesktopLine "Build files: $build"

    $configure = @('-S', $source, '-B', $build, "-DCMAKE_BUILD_TYPE=$config",
        "-DBUILD_TESTING=$env:DESKTOP_TESTS", '-DCMAKE_POLICY_VERSION_MINIMUM=3.10')
    if (!(Test-Path -LiteralPath "$build\CMakeCache.txt") -and !$env:CMAKE_GENERATOR)
    {
        if (Get-Command ninja.exe -ErrorAction SilentlyContinue)
        {
            $configure += @('-G', 'Ninja')
        }
        elseif (Get-Command mingw32-make.exe -ErrorAction SilentlyContinue)
        {
            $configure += @('-G', 'MinGW Makefiles')
        }
    }

    Invoke-DesktopStage 'Configure' 'cmake.exe' $configure
    Invoke-DesktopStage 'Compile' 'cmake.exe' @('--build', $build, '--config', $config, '--parallel', $jobs)
    if ($checks)
    {
        Invoke-DesktopStage 'Check' 'ctest.exe' @('--test-dir', $build, '-C', $config, '--output-on-failure', '--parallel', '1')
    }
    Invoke-DesktopStage 'Package' 'cmake.exe' @('--install', $build, '--config', $config, '--prefix', $package)
    $exe = Get-Item -LiteralPath "$package\lemon-chat-desktop.exe"
    Write-DesktopLine "Executable: $($exe.FullName) ($($exe.Length) bytes)"
    Write-DesktopLine "Package: $package"
    Write-DesktopLine "Warnings: $warningCount"
    Write-DesktopLine ('Desktop build succeeded in {0:F1}s.' -f $timer.Elapsed.TotalSeconds) Green
    Write-DesktopLine 'Keep the shared libraries, assets and fonts beside the executable.'
}
catch
{
    Write-DesktopLine "ERROR: $($_.Exception.Message)" Red
    exit 1
}

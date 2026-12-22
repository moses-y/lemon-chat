@echo off
setlocal EnableExtensions DisableDelayedExpansion

:: Build and package the native desktop client without an IDE.
:: MINGWPATH selects the compiler directory.

set "DESKTOP_SOURCE=%~dp0"
set "DESKTOP_CONFIG=RelWithDebInfo"
set "DESKTOP_TESTS=OFF"
set "DESKTOP_CLEAN_MODE=ask"
set "DESKTOP_TOOL_MODE=ask"
set "DESKTOP_OUTPUT="
set "DESKTOP_JOBS="

:: Build options
:arguments
if "%~1"=="" goto tools
if /i "%~1"=="--help" goto help
if /i "%~1"=="-h" goto help
if /i "%~1"=="Debug" goto debug
if /i "%~1"=="Release" goto release
if /i "%~1"=="RelWithDebInfo" goto optimized_debug
if /i "%~1"=="--jobs" goto jobs
if /i "%~1"=="--verbose" goto verbose
if /i "%~1"=="--compact" goto compact
if /i "%~1"=="--test" goto tests
if /i "%~1"=="--clean" goto clean
if /i "%~1"=="--keep-build" goto keep_build
if /i "%~1"=="--download-tools" goto download_tools
if /i "%~1"=="--no-download" goto no_download
echo ERROR: Unknown option: %1
exit /b 2

:debug
set "DESKTOP_CONFIG=Debug"
shift
goto arguments

:release
set "DESKTOP_CONFIG=Release"
shift
goto arguments

:optimized_debug
set "DESKTOP_CONFIG=RelWithDebInfo"
shift
goto arguments

:jobs
if "%~2"=="" (
    echo ERROR: --jobs needs a number.
    exit /b 2
)
set "DESKTOP_JOBS=%~2"
shift
shift
goto arguments

:verbose
set "DESKTOP_OUTPUT=verbose"
shift
goto arguments

:compact
set "DESKTOP_OUTPUT=compact"
shift
goto arguments

:tests
set "DESKTOP_TESTS=ON"
shift
goto arguments

:clean
set "DESKTOP_CLEAN_MODE=clean"
shift
goto arguments

:keep_build
set "DESKTOP_CLEAN_MODE=keep"
shift
goto arguments

:: Tool preparation
:tools
if "%DESKTOP_TESTS%"=="ON" if not exist "%DESKTOP_SOURCE%checks\attachments_check.c" goto missing_tests
set "DESKTOP_TOOLS_FILE=%TEMP%\lemon-desktop-tools-%RANDOM%-%RANDOM%.txt"
set "DESKTOP_TEST_TOOL_OPTION="
if "%DESKTOP_TESTS%"=="ON" set "DESKTOP_TEST_TOOL_OPTION=-WithTests"
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%DESKTOP_SOURCE%tools\build-tools.ps1" -EnvironmentFile "%DESKTOP_TOOLS_FILE%" -Mode %DESKTOP_TOOL_MODE% %DESKTOP_TEST_TOOL_OPTION%
if errorlevel 1 exit /b 1
set "DESKTOP_TOOL_PATH="
set /p DESKTOP_TOOL_PATH=<"%DESKTOP_TOOLS_FILE%"
del /q "%DESKTOP_TOOLS_FILE%" >nul 2>nul
if not defined DESKTOP_TOOL_PATH exit /b 1
set "PATH=%DESKTOP_TOOL_PATH%;%PATH%"
goto cmake

:download_tools
set "DESKTOP_TOOL_MODE=download"
shift
goto arguments

:no_download
set "DESKTOP_TOOL_MODE=off"
shift
goto arguments

:: The desktop build keeps the selected tools on this process's PATH.
:cmake
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%DESKTOP_SOURCE%tools\build.ps1"
exit /b %errorlevel%

:missing_tests
echo ERROR: The local desktop checks are absent. They are intentionally ignored by Git.
echo Build without --test, or restore your local checks directory to run them.
exit /b 1

:help
echo Usage: build-windows.bat [Debug^|Release^|RelWithDebInfo] [--jobs N] [--verbose^|--compact] [--test] [--clean^|--keep-build] [--download-tools^|--no-download]
echo.
echo Default: optimized build with debug symbols and no tests.
echo Choose parallel jobs up to the number of logical CPUs. Enter accepts the suggestion.
echo --jobs N sets the count before startup. --verbose shows each file. --compact shows stages.
echo Output: buildresult\desktop\windows-x86_64\lemon-chat-desktop.exe and its libraries.
echo --test runs the small desktop checks, including an owned D3D11 fixture.
echo Existing builds prompt to clean all generated files: Y/n, default Yes.
echo --clean cleans without prompting; --keep-build keeps the incremental build.
echo Missing tools offer a verified portable download. No admin installation is needed.
echo --download-tools accepts that download; --no-download only uses installed tools.
echo Redirected input keeps build files unless --clean is explicitly supplied.
echo --test also offers Node.js if missing; normal client builds do not need Node.js.
echo.
echo Optional environment variables:
echo   MINGWPATH                   Compiler bin directory
echo   LEMON_DESKTOP_BUILD_DIR     Build directory, relative to this script or absolute
echo   CMAKE_BUILD_PARALLEL_LEVEL  Job count when --jobs is omitted
echo   CMAKE_GENERATOR            Generator for a new build directory
exit /b 0

#!/bin/sh
# Linux and macOS use the same desktop build steps.

set -eu

desktop_source=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
desktop_config=RelWithDebInfo
desktop_tests=OFF
desktop_output=
desktop_clean=
desktop_jobs=${CMAKE_BUILD_PARALLEL_LEVEL:-}
choose_jobs=no
desktop_platform=$(uname -s)

# Build options
while [ "$#" -gt 0 ]
do
    case "$1" in
        Debug|debug) desktop_config=Debug ;;
        Release|release) desktop_config=Release ;;
        RelWithDebInfo|relwithdebinfo) desktop_config=RelWithDebInfo ;;
        --test) desktop_tests=ON ;;
        --verbose) desktop_output=verbose ;;
        --compact) desktop_output=compact ;;
        --clean) desktop_clean=yes ;;
        --keep-build) desktop_clean=no ;;
        --jobs)
            if [ "$#" -lt 2 ]
            then
                printf '%s\n' 'ERROR: --jobs needs a number.' >&2
                exit 2
            fi
            shift
            desktop_jobs=$1
            choose_jobs=yes
            ;;
        --help|-h)
            cat <<'HELP'
Run sh build-linux.sh or sh build-mac.sh with these optional arguments.

  Debug | Release | RelWithDebInfo     Default is RelWithDebInfo
  --jobs N                            Choose the number of compiler jobs
  --verbose | --compact               Show each file or only progress and diagnostics
  --clean | --keep-build              Recompile targets or reuse the existing build
  --test                              Run the local desktop checks before packaging

Packages go to buildresult/desktop/<platform>-<architecture>.
Set LEMON_DESKTOP_BUILD_DIR to build and package in a custom directory.
CMAKE_BUILD_PARALLEL_LEVEL sets the job count unless --jobs is supplied.
Noninteractive builds keep existing files and show compiler progress by default.

Use a C11 compiler, CMake 3.22+, Ninja or make and libcurl 7.86+ with ws/wss.
Linux also needs pkg-config and X11/EGL/GLES development files. macOS needs the
Xcode command line tools. Node.js enables the optional WebSocket check.
CC and CMAKE_GENERATOR select tools for a new build. CMAKE_PREFIX_PATH adds
dependency locations such as Homebrew curl.
HELP
            exit 0
            ;;
        *)
            printf 'ERROR: Unknown option: %s\n' "$1" >&2
            exit 2
            ;;
    esac
    shift
done

if [ "$desktop_tests" = ON ] && [ ! -f "$desktop_source/checks/attachments_check.c" ]
then
    printf '%s\n' 'ERROR: Local checks are absent. Build without --test or restore the checks directory.' >&2
    exit 1
fi
if ! command -v cmake >/dev/null 2>&1
then
    printf '%s\n' 'ERROR: Install CMake 3.22 or newer and add it to PATH.' >&2
    exit 1
fi

# Detect the available processors.
case "$desktop_platform" in
    Linux)
        system=linux
        processors=$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || printf 1)
        ;;
    Darwin)
        system=macos
        processors=$(sysctl -n hw.logicalcpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || printf 1)
        ;;
    *)
        printf '%s\n' 'Use build-windows.bat on Windows. This script supports Linux and macOS.' >&2
        exit 1
        ;;
esac
case "$processors" in
    ''|0*|*[!0-9]*) processors=1 ;;
esac

cd "$desktop_source"
if [ -n "${LEMON_DESKTOP_BUILD_DIR:-}" ]
then
    desktop_build=$LEMON_DESKTOP_BUILD_DIR
    case "$desktop_build" in
        /*) ;;
        *) desktop_build="$desktop_source/$desktop_build" ;;
    esac
    package="$desktop_build/package"
else
    project=$(cd "$desktop_source/../../.." && pwd)
    target=$(sh "$project/tools/native-target.sh" "$system" "${CC:-cc}")
    desktop_build="$project/buildresult/intermediate/desktop/$target"
    package="$project/buildresult/desktop/$target"
fi

cyan='' green='' yellow='' red='' reset=''
if [ -t 1 ] && [ -z "${NO_COLOR+x}" ] && [ "${TERM:-}" != dumb ]
then
    cyan=$(printf '\033[96m')
    green=$(printf '\033[92m')
    yellow=$(printf '\033[93m')
    red=$(printf '\033[91m')
    reset=$(printf '\033[0m')
fi

# Interactive choices
printf '\n%sLemon Chat desktop | %s | %s%s\n' "$cyan" "$desktop_platform" "$desktop_config" "$reset"
printf 'Maximum parallel jobs: %s (logical CPUs)\n' "$processors"
if [ "$choose_jobs" = yes ] && ! ( [ "$desktop_jobs" -ge 1 ] && [ "$desktop_jobs" -le "$processors" ] ) 2>/dev/null
then
    printf 'ERROR: Choose between 1 and %s jobs.\n' "$processors" >&2
    exit 2
fi
if [ -t 0 ] && [ -z "$desktop_jobs" ]
then
    suggested=$processors
    available_mib=
    if [ "$desktop_platform" = Linux ] && [ -r /proc/meminfo ]
    then
        available_mib=$(awk '
        {
            if ($1 == "MemAvailable:")
            {
                print int($2 / 1024)
            }
        }' /proc/meminfo)
    elif command -v vm_stat >/dev/null 2>&1
    then
        available_mib=$(vm_stat | awk '
        {
            if (/page size of/)
            {
                size = $(NF - 1)
            }
            if (/^Pages (free|inactive):/)
            {
                pages += $NF
            }
        }
        END {
            if (size)
            {
                print int(pages * size / 1048576)
            }
        }')
    fi
    if [ -n "$available_mib" ]
    then
        memory_jobs=$(( (available_mib - 1024) / 1536 ))
        if [ "$memory_jobs" -lt "$suggested" ]
        then
            suggested=$memory_jobs
        fi
        if [ "$suggested" -lt 1 ]
        then
            suggested=1
        fi
        printf 'Suggested jobs: %s (about %s MiB available)\n' "$suggested" "$available_mib"
    fi
    while :
    do
        printf 'Parallel jobs (1 to %s) [%s]: ' "$processors" "$suggested"
        read -r choice || exit 1
        desktop_jobs=${choice:-$suggested}
        case "$desktop_jobs" in
            0*|*[!0-9]*) ;;
            *)
                if [ "$desktop_jobs" -le "$processors" ] 2>/dev/null
                then
                    break
                fi
                ;;
        esac
        printf 'Enter a whole number from 1 to %s.\n' "$processors"
    done
fi
desktop_jobs=${desktop_jobs:-$processors}
case "$desktop_jobs" in
    0*|*[!0-9]*)
        printf 'ERROR: Invalid job count: %s\n' "$desktop_jobs" >&2
        exit 2
        ;;
esac

if [ -t 0 ] && [ -z "$desktop_output" ]
then
    printf 'Show compiler progress for each file? (Y/n) [y]: '
    read -r choice || exit 1
    case "$choice" in
        n|N|no|No|NO) desktop_output=compact ;;
    esac
fi
desktop_output=${desktop_output:-verbose}
if [ -t 0 ] && [ -z "$desktop_clean" ] && [ -f "$desktop_build/CMakeCache.txt" ]
then
    printf 'Clean compiled targets before building? (y/N) [n]: '
    read -r choice || exit 1
    case "$choice" in
        y|Y|yes|Yes|YES) desktop_clean=yes ;;
    esac
fi

# Preserve the tool exit code across the output pipe.
mkdir -p "$desktop_build"
warnings=0
status_file=$(mktemp "$desktop_build/.lemon-status.XXXXXX")
trap 'rm -f "$status_file"' EXIT
start_time=$(date +%s)
stage_number=0
stage_count=3
if [ "$desktop_tests" = ON ]
then
    stage_count=4
fi
printf 'Parallel jobs: %s    Output: %s    Checks: %s\nBuild files: %s\n' \
    "$desktop_jobs" "$desktop_output" "$desktop_tests" "$desktop_build"

run_stage()
{
    stage=$1
    shift
    stage_number=$((stage_number + 1))
    stage_start=$(date +%s)
    heading="[$stage_number/$stage_count] $stage"
    printf '\n%s%s%s\n' "$cyan" "$heading" "$reset"
    : > "$status_file"
    {
        status=0
        "$@" 2>&1 || status=$?
        printf '%s\n' "$status" > "$status_file"
    } | awk -v mode="$desktop_output" -v result="$status_file" -v yellow="$yellow" -v red="$red" -v reset="$reset" '
    {
        lower = tolower($0)
        if (lower ~ /error:|cmake error|^failed:|^ninja: build stopped/)
        {
            print red $0 reset
        }
        else if (lower ~ /warning:|cmake .*warning/)
        {
            warnings++
            print yellow $0 reset
        }
        else if (mode == "verbose" || $0 !~ /^( *$|-- | *\* |\[[ 0-9]+[\/%]| *[0-9]+\/[0-9]+ Test)/)
        {
            print
        }
        else if ($0 ~ /^\[[0-9]+\/[0-9]+\]/)
        {
            split($1, counts, /[^0-9]+/)
            done = counts[2] + 0
            total = counts[3] + 0
            if (total >= 20 && done < total && (done * 4) % total < 4)
            {
                printf "    %d of %d steps\n", done, total
            }
        }
        fflush()
    }
    END {
        print warnings + 0 >> result
    }'
    if ! read -r status < "$status_file" || [ "$status" != 0 ]
    then
        printf '%s%s failed with exit code %s.%s\n' "$red" "$stage" "${status:-1}" "$reset" >&2
        exit "${status:-1}"
    fi
    elapsed=$(( $(date +%s) - stage_start ))
    printf '%sFinished in %ss%s\n' "$green" "$elapsed" "$reset"
    warnings=$((warnings + $(tail -n 1 "$status_file")))
}

# Keep the generator and dependency paths of an existing build.
set --
if [ ! -f "$desktop_build/CMakeCache.txt" ] && [ -z "${CMAKE_GENERATOR:-}" ] && command -v ninja >/dev/null 2>&1
then
    set -- -G Ninja
fi

run_stage 'Configure' cmake -S "$desktop_source" -B "$desktop_build" "$@" \
    -DCMAKE_BUILD_TYPE="$desktop_config" -DBUILD_TESTING="$desktop_tests" \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.10
set --
if [ "$desktop_clean" = yes ]
then
    set -- --clean-first
fi
run_stage 'Compile' cmake --build "$desktop_build" --config "$desktop_config" \
    --parallel "$desktop_jobs" "$@"
if [ "$desktop_tests" = ON ]
then
    run_stage 'Check' ctest --test-dir "$desktop_build" -C "$desktop_config" --output-on-failure --parallel 1
fi
run_stage 'Package' cmake --install "$desktop_build" --config "$desktop_config" --prefix "$package"

executable="$package/lemon-chat-desktop"
if [ -f "$executable" ]
then
    printf 'Executable: %s (%s bytes)\n' "$executable" "$(wc -c < "$executable" | tr -d ' ')"
fi
printf 'Package: %s\nWarnings: %s\n' "$package" "$warnings"
elapsed=$(( $(date +%s) - start_time ))
printf '%sDesktop build succeeded in %ss.%s\n' "$green" "$elapsed" "$reset"
printf 'Keep the shared libraries, assets and fonts beside the executable.\n'

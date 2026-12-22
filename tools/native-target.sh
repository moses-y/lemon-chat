#!/bin/sh
# Use the compiler target when available, otherwise keep the machine name.
set -eu
case "$1" in
    linux|macos) system=$1 ;;
    *) exit 1 ;;
esac
compiler=${2:-cc}
machine=$(uname -m)
triple=$("$compiler" -dumpmachine 2>/dev/null || :)
arch=${triple%%-*}
arch=${arch:-$machine}

case "$arch" in
    x86_64|amd64|x64) arch=x86_64 ;;
    i?86) arch=x86 ;;
    arm64|aarch64) arch=arm64 ;;
    aarch64_be|arm64_be) arch=arm64_be ;;
    arm64e) arch=arm64e ;;
    arm*)
        # The target triple can omit the instruction set version.
        macros=$("$compiler" -dM -E -x c - </dev/null 2>/dev/null || :)
        version=$(printf '%s\n' "$macros" | awk '$2 == "__ARM_ARCH" && $3 ~ /^[0-9]+$/ { print $3 }')
        if [ -n "$version" ]
        then
            arch="armv$version"
            case "$macros" in
                *__ARMEB__*) arch="${arch}be" ;;
            esac
        elif [ "$arch" = arm ]
        then
            case "$machine" in
                armv*) arch=$machine ;;
            esac
        fi
        case "$macros $triple" in
            *__ARM_PCS_VFP*|*eabihf*) arch="${arch}hf" ;;
            *__ARM_EABI__*|*eabi) arch="${arch}sf" ;;
        esac
        ;;
    sparcv9) arch=sparc64 ;;
    mips*|sparc*|ia64) ;;
esac
case "$arch" in
    ''|*[!a-z0-9_]*) exit 1 ;;
esac
printf '%s-%s\n' "$system" "$arch"

#!/bin/sh
set -eu

# Package staging must leave file capabilities to the package manager.
if [ -n "${DESTDIR:-}" ]; then
    exit 0
fi

if [ "$(id -u)" != 0 ]; then
    echo "Vortex: user install, skipping CAP_SYS_NICE on $1" >&2
    exit 0
fi

if ! setcap cap_sys_nice=ep "$1"; then
    echo "Vortex: could not grant CAP_SYS_NICE to $1, check setcap and filesystem support" >&2
fi

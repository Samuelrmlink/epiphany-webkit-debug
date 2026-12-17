#!/bin/bash
# Uninstall epiphany-webkit-debug installed from this .deb bundle.
#
#   ./uninstall.sh            # remove program & service; keep config, data and user
#   ./uninstall.sh --purge    # also delete config, all recorded sessions and the user
set -euo pipefail

PURGE=0
YES=0
ORIG_ARGS=("$@")

while [ $# -gt 0 ]; do
    case "$1" in
        --purge)  PURGE=1 ;;
        -y|--yes) YES=1 ;;
        -h|--help)
            echo "Usage: $0 [--purge] [-y|--yes]"
            exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

if [ "$EUID" -ne 0 ]; then
    exec sudo "$0" "${ORIG_ARGS[@]}"
fi

if [ $PURGE = 1 ]; then
    if [ $YES = 0 ]; then
        read -r -p "This will delete /etc/epiphany-webkit-debug, /var/lib/epiphany-webkit-debug and the epiphany-webkit-debug user. Continue? [y/N] " ans
        case "$ans" in [yY]*) ;; *) echo "aborted"; exit 1 ;; esac
    fi
    apt-get purge -y epiphany-webkit-debug
else
    apt-get remove -y epiphany-webkit-debug
fi

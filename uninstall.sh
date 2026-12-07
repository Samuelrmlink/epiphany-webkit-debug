#!/bin/bash
# Stop and disable the garmon service, unregister it and remove the installed files.
#
#   ./uninstall.sh            # remove program + service; keep config, data and the garmon user
#   ./uninstall.sh --purge    # also delete /etc/garmon, /var/lib/garmon (all recorded sessions!)
#                             # and the garmon user
#   ./uninstall.sh --dry-run  # show what would be done
set -euo pipefail

SRC_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SYSCONF=/etc
STATE_FILE=$SYSCONF/garmon/.install-state
MANIFEST_COPY=$SYSCONF/garmon/.install-manifest
CONF=$SYSCONF/garmon/garmon.conf
DATA_DIR=/var/lib/garmon

PURGE=0
YES=0
DRY_RUN=0
ORIG_ARGS=("$@")

usage() {
    cat <<EOF
Usage: $0 [options]

  --purge        also delete the config ($SYSCONF/garmon), all recorded data ($DATA_DIR)
                 and the garmon system user
  -y, --yes      don't ask for confirmation before --purge
  --dry-run      print the commands instead of running them
  -h, --help     this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --purge)   PURGE=1 ;;
        -y|--yes)  YES=1 ;;
        --dry-run) DRY_RUN=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

say()  { printf '\033[1m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[33mwarning:\033[0m %s\n' "$*" >&2; }
run()  { if [ $DRY_RUN = 1 ]; then printf '    + %s\n' "$*" >&2; else "$@"; fi; }

if [ "$EUID" -ne 0 ] && [ $DRY_RUN = 0 ]; then
    exec sudo "$0" "${ORIG_ARGS[@]}"
fi

if [ $PURGE = 1 ] && [ $YES = 0 ] && [ $DRY_RUN = 0 ]; then
    sessions=$(find $DATA_DIR/sessions -name '*.ndjson' 2>/dev/null | wc -l)
    echo "--purge will permanently delete $SYSCONF/garmon, $DATA_DIR ($sessions recorded sessions) and the garmon user."
    read -r -p "Continue? [y/N] " ans
    case "$ans" in [yY]*) ;; *) echo "aborted"; exit 1 ;; esac
fi

# What install.sh recorded (fall back to sensible defaults if it is missing).
PREFIX=/usr/local; INIT=""; FW_PORT=""
if [ -f "$STATE_FILE" ]; then
    PREFIX=$(sed -n 's/^PREFIX=//p' "$STATE_FILE"); PREFIX=${PREFIX:-/usr/local}
    INIT=$(sed -n 's/^INIT=//p' "$STATE_FILE")
    FW_PORT=$(sed -n 's/^FW_PORT=//p' "$STATE_FILE")
fi

# ---- stop, disable and unregister both kinds of service (whichever exist) --------
say "Stopping and disabling the service"
if command -v systemctl >/dev/null && [ -d /run/systemd/system ]; then
    if systemctl list-unit-files garmon.service >/dev/null 2>&1 &&
       systemctl cat garmon.service >/dev/null 2>&1; then
        run systemctl disable --now garmon || true
    fi
fi
if [ -x $SYSCONF/rc.d/init.d/garmon ]; then
    if [ "$INIT" = sysv ] || ! [ -d /run/systemd/system ]; then
        run $SYSCONF/rc.d/init.d/garmon stop || true
    fi
    if command -v chkconfig >/dev/null; then
        chkconfig --list garmon >/dev/null 2>&1 && run chkconfig --del garmon || true
    elif command -v update-rc.d >/dev/null; then
        run update-rc.d -f garmon remove || true
        [ -L /etc/init.d/garmon ] && run rm -f /etc/init.d/garmon
    fi
fi
# a daemon started by hand with --daemonize and the default pidfile
if [ -f /run/garmon/garmon.pid ] && kill -0 "$(cat /run/garmon/garmon.pid)" 2>/dev/null; then
    run kill "$(cat /run/garmon/garmon.pid)" || true
fi

# ---- remove installed files ------------------------------------------------------
say "Removing installed files"
MANIFEST=""
for m in "$MANIFEST_COPY" "$SRC_DIR/build/install_manifest.txt"; do
    [ -f "$m" ] && { MANIFEST=$m; break; }
done
if [ -n "$MANIFEST" ]; then
    mapfile -t FILES < "$MANIFEST"
else
    warn "no install manifest found; removing the default locations under $PREFIX"
    FILES=("$PREFIX/bin/garmon"
           "$SYSCONF/systemd/system/garmon.service"
           "$SYSCONF/rc.d/init.d/garmon"
           "$SYSCONF/sysusers.d/garmon.conf"
           "$PREFIX/share/doc/garmon/garmon.conf.example"
           "$PREFIX/share/doc/garmon/README.md")
fi
for f in "${FILES[@]}"; do
    [ -n "$f" ] || continue
    [ "$f" = "$CONF" ] && continue          # the config is only removed by --purge
    if [ -e "$f" ] || [ -L "$f" ]; then run rm -f "$f"; echo "    removed $f"; fi
done
for d in "$PREFIX/share/doc/garmon"; do
    [ -d "$d" ] && run rmdir --ignore-fail-on-non-empty "$d"
done

if command -v systemctl >/dev/null && [ -d /run/systemd/system ]; then
    run systemctl daemon-reload
    run systemctl reset-failed garmon 2>/dev/null || true
fi

# ---- firewall: close only the port install.sh opened ------------------------------
if [ -n "$FW_PORT" ] && command -v firewall-cmd >/dev/null && firewall-cmd --state >/dev/null 2>&1; then
    if firewall-cmd --permanent --query-port="$FW_PORT/tcp" >/dev/null 2>&1; then
        say "Closing $FW_PORT/tcp in firewalld"
        run firewall-cmd --permanent --remove-port="$FW_PORT/tcp" >/dev/null
        run firewall-cmd --reload >/dev/null
    fi
fi

run rm -f "$STATE_FILE" "$MANIFEST_COPY"
run rm -rf /run/garmon

# ---- purge ---------------------------------------------------------------------
if [ $PURGE = 1 ]; then
    say "Purging config, data and user"
    run rm -rf "$SYSCONF/garmon" "$DATA_DIR" "$SYSCONF/sysconfig/garmon"
    if id garmon >/dev/null 2>&1; then run userdel garmon; fi
    if getent group garmon >/dev/null 2>&1; then run groupdel garmon 2>/dev/null || true; fi
    echo
    echo "garmon has been removed completely."
else
    [ -d "$SYSCONF/garmon" ] && run rmdir --ignore-fail-on-non-empty "$SYSCONF/garmon"
    echo
    echo "garmon has been removed. Kept:"
    [ -e "$CONF" ]     && echo "  config  $CONF"
    [ -d "$DATA_DIR" ] && echo "  data    $DATA_DIR"
    id garmon >/dev/null 2>&1 && echo "  user    garmon"
    echo "Run '$0 --purge' to delete those too."
fi

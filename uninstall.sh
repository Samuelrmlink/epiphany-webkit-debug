#!/bin/bash
# Stop and disable the epiphany-webkit-debug service, unregister it and remove the installed files.
#
#   ./uninstall.sh            # remove program + service; keep config, data and the epiphany-webkit-debug user
#   ./uninstall.sh --purge    # also delete /etc/epiphany-webkit-debug, /var/lib/epiphany-webkit-debug (all recorded sessions!)
#                             # and the epiphany-webkit-debug user
#   ./uninstall.sh --dry-run  # show what would be done
set -euo pipefail

SRC_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
SYSCONF=/etc
STATE_FILE=$SYSCONF/epiphany-webkit-debug/.install-state
MANIFEST_COPY=$SYSCONF/epiphany-webkit-debug/.install-manifest
CONF=$SYSCONF/epiphany-webkit-debug/epiphany-webkit-debug.conf
DATA_DIR=/var/lib/epiphany-webkit-debug

PURGE=0
YES=0
DRY_RUN=0
ORIG_ARGS=("$@")

usage() {
    cat <<EOF
Usage: $0 [options]

  --purge        also delete the config ($SYSCONF/epiphany-webkit-debug), all recorded data ($DATA_DIR)
                 and the epiphany-webkit-debug system user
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
    echo "--purge will permanently delete $SYSCONF/epiphany-webkit-debug, $DATA_DIR ($sessions recorded sessions) and the epiphany-webkit-debug user."
    read -r -p "Continue? [y/N] " ans
    case "$ans" in [yY]*) ;; *) echo "aborted"; exit 1 ;; esac
fi

# What install.sh recorded (fall back to sensible defaults if it is missing).
PREFIX=/usr/local; INIT=""; FW_PORT=""; FW_BACKEND=""
if [ -f "$STATE_FILE" ]; then
    PREFIX=$(sed -n 's/^PREFIX=//p' "$STATE_FILE"); PREFIX=${PREFIX:-/usr/local}
    INIT=$(sed -n 's/^INIT=//p' "$STATE_FILE")
    FW_PORT=$(sed -n 's/^FW_PORT=//p' "$STATE_FILE")
    FW_BACKEND=$(sed -n 's/^FW_BACKEND=//p' "$STATE_FILE")
fi

# ---- stop, disable and unregister both kinds of service (whichever exist) --------
say "Stopping and disabling the service"
if command -v systemctl >/dev/null && [ -d /run/systemd/system ]; then
    if systemctl list-unit-files epiphany-webkit-debug.service >/dev/null 2>&1 &&
       systemctl cat epiphany-webkit-debug.service >/dev/null 2>&1; then
        run systemctl disable --now epiphany-webkit-debug || true
    fi
fi
INIT_SCRIPT=""
for cand in "$SYSCONF/rc.d/init.d/epiphany-webkit-debug" "$SYSCONF/init.d/epiphany-webkit-debug"; do
    if [ -x "$cand" ]; then
        INIT_SCRIPT="$cand"
        break
    fi
done
if [ -n "$INIT_SCRIPT" ]; then
    if [ "$INIT" = sysv ] || ! [ -d /run/systemd/system ]; then
        run "$INIT_SCRIPT" stop || true
    fi
    if command -v chkconfig >/dev/null; then
        chkconfig --list epiphany-webkit-debug >/dev/null 2>&1 && run chkconfig --del epiphany-webkit-debug || true
    elif command -v update-rc.d >/dev/null; then
        run update-rc.d -f epiphany-webkit-debug remove || true
        [ -L /etc/init.d/epiphany-webkit-debug ] && run rm -f /etc/init.d/epiphany-webkit-debug
    fi
fi
# a daemon started by hand with --daemonize and the default pidfile
if [ -f /run/epiphany-webkit-debug/epiphany-webkit-debug.pid ] && kill -0 "$(cat /run/epiphany-webkit-debug/epiphany-webkit-debug.pid)" 2>/dev/null; then
    run kill "$(cat /run/epiphany-webkit-debug/epiphany-webkit-debug.pid)" || true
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
    FILES=("$PREFIX/bin/epiphany-webkit-debug"
           "$SYSCONF/systemd/system/epiphany-webkit-debug.service"
           "/usr/lib/systemd/system/epiphany-webkit-debug.service"
           "$SYSCONF/rc.d/init.d/epiphany-webkit-debug"
           "$SYSCONF/init.d/epiphany-webkit-debug"
           "$SYSCONF/sysusers.d/epiphany-webkit-debug.conf"
           "/usr/lib/sysusers.d/epiphany-webkit-debug.conf"
           "$PREFIX/share/doc/epiphany-webkit-debug/epiphany-webkit-debug.conf.example"
           "$PREFIX/share/doc/epiphany-webkit-debug/README.md")
fi
for f in "${FILES[@]}"; do
    [ -n "$f" ] || continue
    [ "$f" = "$CONF" ] && continue          # the config is only removed by --purge
    if [ -e "$f" ] || [ -L "$f" ]; then run rm -f "$f"; echo "    removed $f"; fi
done
for d in "$PREFIX/share/doc/epiphany-webkit-debug"; do
    [ -d "$d" ] && run rmdir --ignore-fail-on-non-empty "$d"
done

if command -v systemctl >/dev/null && [ -d /run/systemd/system ]; then
    run systemctl daemon-reload
    run systemctl reset-failed epiphany-webkit-debug 2>/dev/null || true
fi

# ---- firewall: close only the port install.sh opened ------------------------------
if [ -n "$FW_PORT" ]; then
    if [ "$FW_BACKEND" = ufw ] && command -v ufw >/dev/null && ufw status 2>/dev/null | grep -q '^Status: active'; then
        if ufw status 2>/dev/null | grep -Eq "^${FW_PORT}/tcp([[:space:]]+\(v6\))?[[:space:]]+ALLOW"; then
            say "Closing $FW_PORT/tcp in ufw"
            run ufw delete allow "$FW_PORT/tcp" >/dev/null
        fi
    elif [ "${FW_BACKEND:-firewalld}" = firewalld ] && command -v firewall-cmd >/dev/null && firewall-cmd --state >/dev/null 2>&1; then
        if firewall-cmd --permanent --query-port="$FW_PORT/tcp" >/dev/null 2>&1; then
            say "Closing $FW_PORT/tcp in firewalld"
            run firewall-cmd --permanent --remove-port="$FW_PORT/tcp" >/dev/null
            run firewall-cmd --reload >/dev/null
        fi
    fi
fi

run rm -f "$STATE_FILE" "$MANIFEST_COPY"
run rm -rf /run/epiphany-webkit-debug

# ---- purge ---------------------------------------------------------------------
if [ $PURGE = 1 ]; then
    say "Purging config, data and user"
    run rm -rf "$SYSCONF/epiphany-webkit-debug" "$DATA_DIR" \
        "$SYSCONF/sysconfig/epiphany-webkit-debug" "$SYSCONF/default/epiphany-webkit-debug"
    if id epiphany-webkit-debug >/dev/null 2>&1; then run userdel epiphany-webkit-debug; fi
    if getent group epiphany-webkit-debug >/dev/null 2>&1; then run groupdel epiphany-webkit-debug 2>/dev/null || true; fi
    echo
    echo "epiphany-webkit-debug has been removed completely."
else
    [ -d "$SYSCONF/epiphany-webkit-debug" ] && run rmdir --ignore-fail-on-non-empty "$SYSCONF/epiphany-webkit-debug"
    echo
    echo "epiphany-webkit-debug has been removed. Kept:"
    [ -e "$CONF" ]     && echo "  config  $CONF"
    [ -d "$DATA_DIR" ] && echo "  data    $DATA_DIR"
    id epiphany-webkit-debug >/dev/null 2>&1 && echo "  user    epiphany-webkit-debug"
    echo "Run '$0 --purge' to delete those too."
fi

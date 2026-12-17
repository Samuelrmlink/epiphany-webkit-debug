#!/bin/bash
# Build epiphany-webkit-debug, install it, register it as a system service, enable it and start it.
#
#   ./install.sh                 # build, install to /usr/local, enable + start, open firewall port
#   ./install.sh --no-start      # install and enable, but don't start now
#   ./install.sh --dry-run       # show what would be done
#
# Run as your normal user: it builds unprivileged, then re-runs itself with sudo for the
# install. Re-running it upgrades in place (the service is stopped, replaced and restarted;
# /etc/epiphany-webkit-debug/epiphany-webkit-debug.conf and recorded data are kept).
set -euo pipefail

SRC_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BUILD_DIR="$SRC_DIR/build"
SYSCONF=/etc
STATE_FILE=$SYSCONF/epiphany-webkit-debug/.install-state       # read by uninstall.sh
MANIFEST_COPY=$SYSCONF/epiphany-webkit-debug/.install-manifest
CONF=$SYSCONF/epiphany-webkit-debug/epiphany-webkit-debug.conf
DATA_DIR=/var/lib/epiphany-webkit-debug
if [ -d "$SYSCONF/rc.d/init.d" ]; then
    INIT_DIR="$SYSCONF/rc.d/init.d"
else
    INIT_DIR="$SYSCONF/init.d"
fi
INIT_SCRIPT="$INIT_DIR/epiphany-webkit-debug"

PREFIX=/usr/local
INIT=auto          # auto | systemd | sysv
DO_BUILD=1
DO_ENABLE=1
DO_START=1
DO_FIREWALL=1
DRY_RUN=0
BUILD_ONLY=0
ORIG_ARGS=("$@")

usage() {
    cat <<EOF
Usage: $0 [options]

  --prefix DIR       install prefix (default: /usr/local -> /usr/local/bin/epiphany-webkit-debug)
  --init TYPE        service manager: auto (default), systemd or sysv
  --no-build         don't (re)build; install what is already in ./build
  --no-enable        register the service but don't enable it at boot
  --no-start         don't start (or restart) the service now
  --no-firewall      don't open the web UI port in firewalld/ufw
  --dry-run          print the privileged commands instead of running them
  -h, --help         this help

Config: $CONF (created from the sample on first install, never overwritten).
Data:   $DATA_DIR
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix)      PREFIX=${2:?--prefix needs a directory}; shift ;;
        --prefix=*)    PREFIX=${1#*=} ;;
        --init)        INIT=${2:?--init needs a value}; shift ;;
        --init=*)      INIT=${1#*=} ;;
        --no-build)    DO_BUILD=0 ;;
        --no-enable)   DO_ENABLE=0 ;;
        --no-start)    DO_START=0 ;;
        --no-firewall) DO_FIREWALL=0 ;;
        --dry-run)     DRY_RUN=1 ;;
        --build-only)  BUILD_ONLY=1 ;;   # internal: used to build as the sudo user
        -h|--help)     usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

say()  { printf '\033[1m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }
run()  { if [ $DRY_RUN = 1 ]; then printf '    + %s\n' "$*" >&2; else "$@"; fi; }

case "$INIT" in
    auto)
        if [ -d /run/systemd/system ]; then INIT=systemd
        elif [ -d /etc/rc.d/init.d ] || [ -d /etc/init.d ]; then INIT=sysv
        else die "no systemd or SysV init found; use --init"; fi ;;
    systemd|sysv) ;;
    *) die "--init must be auto, systemd or sysv" ;;
esac

# ---- build (as the invoking user, never as root if we can avoid it) ---------------
dep_install_hint() {
    if command -v apt-get >/dev/null; then
        local soup_pkg=libsoup-3.0-dev
        if command -v apt-cache >/dev/null && ! apt-cache show libsoup-3.0-dev >/dev/null 2>&1; then
            soup_pkg=libsoup2.4-dev
        fi
        echo "    sudo apt-get update && sudo apt-get install -y gcc cmake ninja-build pkg-config libglib2.0-dev $soup_pkg libjson-glib-dev"
    else
        echo "    sudo dnf install gcc cmake ninja-build pkgconf-pkg-config glib2-devel libsoup3-devel json-glib-devel"
    fi
}

build() {
    local hint
    hint=$(dep_install_hint)
    for t in cmake ninja pkg-config gcc glib-compile-resources; do
        command -v "$t" >/dev/null || die "$t not found. Install the build dependencies:
$hint"
    done
    pkg-config --exists 'glib-2.0 >= 2.64' 'gio-2.0 >= 2.64' gio-unix-2.0 'json-glib-1.0 >= 1.4' &&
    { pkg-config --exists 'libsoup-3.0 >= 3.0' || pkg-config --exists 'libsoup-2.4 >= 2.58'; } ||
        die "missing development packages (or versions too old):
$hint"
    say "Building in $BUILD_DIR"
    cmake -S "$SRC_DIR" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
          -DCMAKE_INSTALL_PREFIX="$PREFIX" >/dev/null
    ninja -C "$BUILD_DIR"
}

if [ $BUILD_ONLY = 1 ]; then build; exit 0; fi

if [ "$EUID" -ne 0 ] && [ $DRY_RUN = 0 ]; then
    [ $DO_BUILD = 1 ] && build
    say "Installing (sudo)"
    # Re-run privileged; the build is done, so skip it there.
    exec sudo "$0" "${ORIG_ARGS[@]}" --no-build
fi

if [ $DO_BUILD = 1 ]; then
    if [ "$EUID" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
        sudo -u "$SUDO_USER" "$0" --prefix "$PREFIX" --build-only
    else
        build
    fi
fi

[ -x "$BUILD_DIR/epiphany-webkit-debug" ] || die "$BUILD_DIR/epiphany-webkit-debug not found; build first (drop --no-build)"
# The prefix baked into the unit/init file must match where we install. Never run the build
# tools as root in the user's tree (root-owned build files break the next ordinary build).
as_build_user() {
    if [ "$EUID" -eq 0 ] && [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
        sudo -u "$SUDO_USER" "$@"
    else
        "$@"
    fi
}
if [ $DRY_RUN = 0 ]; then
    as_build_user cmake -S "$SRC_DIR" -B "$BUILD_DIR" -DCMAKE_INSTALL_PREFIX="$PREFIX" >/dev/null
fi

# ---- install --------------------------------------------------------------------
service_active() {
    case "$INIT" in
        systemd) systemctl is-active --quiet epiphany-webkit-debug 2>/dev/null ;;
        sysv)    [ -x "$INIT_SCRIPT" ] && "$INIT_SCRIPT" status >/dev/null 2>&1 ;;
    esac
}

WAS_RUNNING=0
if service_active; then
    WAS_RUNNING=1
    say "Stopping running epiphany-webkit-debug for the upgrade"
    case "$INIT" in
        systemd) run systemctl stop epiphany-webkit-debug ;;
        sysv)    run "$INIT_SCRIPT" stop ;;
    esac
fi

say "Installing files (prefix $PREFIX)"
run cmake --install "$BUILD_DIR"
if [ $DRY_RUN = 0 ]; then
    # keep the manifest where uninstall.sh can find it even if the build dir is deleted
    install -D -m 0644 "$BUILD_DIR/install_manifest.txt" "$MANIFEST_COPY"
    # cmake --install (as root) writes into the build tree; give it back to the user
    if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
        chown -R "$SUDO_USER": "$BUILD_DIR" 2>/dev/null || true
    fi
fi

if [ "$PREFIX" = "/usr" ]; then
    SYSUSERS_FILE=/usr/lib/sysusers.d/epiphany-webkit-debug.conf
else
    SYSUSERS_FILE=$SYSCONF/sysusers.d/epiphany-webkit-debug.conf
fi

say "Creating the epiphany-webkit-debug system user"
if id epiphany-webkit-debug >/dev/null 2>&1; then
    echo "    user epiphany-webkit-debug already exists"
elif command -v systemd-sysusers >/dev/null; then
    run systemd-sysusers "$SYSUSERS_FILE"
else
    nologin=$(command -v nologin 2>/dev/null || echo /usr/sbin/nologin)
    [ -x "$nologin" ] || nologin=/sbin/nologin
    run useradd --system --user-group --home-dir $DATA_DIR --no-create-home \
        --shell "$nologin" --comment "epiphany-webkit-debug WebKit inspector monitor" epiphany-webkit-debug
fi

# Data dir (systemd's StateDirectory= would create it too; SysV needs it).
run install -d -m 0750 -o epiphany-webkit-debug -g epiphany-webkit-debug $DATA_DIR
# Config may hold an auth-token: root-owned, readable by the service group only.
run chown root:epiphany-webkit-debug "$CONF"
run chmod 0640 "$CONF"

# ---- register the service ------------------------------------------------------
say "Registering the $INIT service"
case "$INIT" in
    systemd)
        run systemctl daemon-reload
        if [ $DO_ENABLE = 1 ]; then run systemctl enable epiphany-webkit-debug
        else run systemctl disable epiphany-webkit-debug 2>/dev/null || true; fi
        ;;
    sysv)
        if command -v chkconfig >/dev/null; then
            run chkconfig --add epiphany-webkit-debug
            if [ $DO_ENABLE = 1 ]; then run chkconfig epiphany-webkit-debug on; else run chkconfig epiphany-webkit-debug off; fi
        elif command -v update-rc.d >/dev/null; then
            if [ "$INIT_SCRIPT" != "/etc/init.d/epiphany-webkit-debug" ]; then
                run ln -sf "$INIT_SCRIPT" /etc/init.d/epiphany-webkit-debug
            fi
            if [ $DO_ENABLE = 1 ]; then
                run update-rc.d epiphany-webkit-debug defaults
            else
                run update-rc.d epiphany-webkit-debug defaults
                run update-rc.d epiphany-webkit-debug disable
            fi
        else
            warn "neither chkconfig nor update-rc.d found; enable $INIT_SCRIPT by hand"
        fi
        ;;
esac

# ---- firewall ------------------------------------------------------------------
PORT=""
[ -r "$CONF" ] && PORT=$(sed -n '/^\[epiphany-webkit-debug\]/,/^\[/{s/^[[:space:]]*http-port[[:space:]]*=[[:space:]]*\([0-9]\+\).*/\1/p}' "$CONF" | head -n1)
[ -z "$PORT" ] && [ -r "$SRC_DIR/dist/epiphany-webkit-debug.conf" ] && PORT=$(sed -n '/^\[epiphany-webkit-debug\]/,/^\[/{s/^[[:space:]]*http-port[[:space:]]*=[[:space:]]*\([0-9]\+\).*/\1/p}' "$SRC_DIR/dist/epiphany-webkit-debug.conf" | head -n1)
PORT=${PORT:-9480}
FW_PORT=""
FW_BACKEND=""
if [ $DO_FIREWALL = 1 ]; then
    if command -v firewall-cmd >/dev/null &&
       { [ $DRY_RUN = 1 ] || firewall-cmd --state >/dev/null 2>&1; }; then
        if [ $DRY_RUN = 0 ] && firewall-cmd --permanent --query-port=$PORT/tcp >/dev/null 2>&1; then
            echo "    firewall: $PORT/tcp already open"
        else
            say "Opening $PORT/tcp in firewalld"
            run firewall-cmd --permanent --add-port=$PORT/tcp >/dev/null
            run firewall-cmd --reload >/dev/null
            FW_PORT=$PORT     # only remember ports we opened, so uninstall doesn't close others
            FW_BACKEND=firewalld
        fi
    elif command -v ufw >/dev/null &&
         { [ $DRY_RUN = 1 ] || ufw status 2>/dev/null | grep -q '^Status: active'; }; then
        if [ $DRY_RUN = 0 ] && ufw status 2>/dev/null | grep -Eq "^${PORT}/tcp([[:space:]]+\(v6\))?[[:space:]]+ALLOW"; then
            echo "    firewall (ufw): $PORT/tcp already open"
        else
            say "Opening $PORT/tcp in ufw"
            run ufw allow "$PORT/tcp" comment "epiphany-webkit-debug" >/dev/null
            FW_PORT=$PORT
            FW_BACKEND=ufw
        fi
    fi
fi
# keep a previously recorded firewall port across upgrades
if [ -z "$FW_PORT" ] && [ -r "$STATE_FILE" ]; then
    FW_PORT=$(sed -n 's/^FW_PORT=//p' "$STATE_FILE")
    FW_BACKEND=$(sed -n 's/^FW_BACKEND=//p' "$STATE_FILE")
fi

if [ $DRY_RUN = 0 ]; then
    cat >"$STATE_FILE" <<EOF
# written by install.sh, used by uninstall.sh
PREFIX=$PREFIX
INIT=$INIT
FW_PORT=$FW_PORT
FW_BACKEND=$FW_BACKEND
EOF
fi

# ---- start ---------------------------------------------------------------------
if [ $DO_START = 1 ] || [ $WAS_RUNNING = 1 ]; then
    say "Starting epiphany-webkit-debug"
    case "$INIT" in
        systemd) run systemctl start epiphany-webkit-debug ;;
        sysv)    run "$INIT_SCRIPT" start ;;
    esac
    if [ $DRY_RUN = 0 ]; then
        sleep 1
        service_active || die "epiphany-webkit-debug failed to start; see: $( [ $INIT = systemd ] && echo 'journalctl -u epiphany-webkit-debug' || echo 'journalctl -t epiphany-webkit-debug')"
    fi
fi

host=$(hostname -I 2>/dev/null | awk '{print $1}')
cat <<EOF

epiphany-webkit-debug is installed.
  Web UI:   http://${host:-<this-host>}:$PORT/
  Config:   $CONF   (add [device:NAME] sections, then reload)
  Data:     $DATA_DIR
EOF
if [ $INIT = systemd ]; then cat <<EOF
  Control:  systemctl {status|stop|start|restart|reload} epiphany-webkit-debug
  Logs:     journalctl -u epiphany-webkit-debug -f
EOF
else
    syslog_file=/var/log/messages
    [ -f /etc/debian_version ] && syslog_file=/var/log/syslog
    cat <<EOF
  Control:  service epiphany-webkit-debug {status|stop|start|restart|reload|pause}
  Logs:     journalctl -t epiphany-webkit-debug -f   (or $syslog_file)
EOF
fi
echo "  Remove:   $SRC_DIR/uninstall.sh  [--purge]"

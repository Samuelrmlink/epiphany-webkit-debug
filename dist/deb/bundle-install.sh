#!/bin/bash
# Offline installer for epiphany-webkit-debug and its bundled .deb dependencies.
#
#   ./install.sh                # install epiphany-webkit-debug + missing deps offline, open ufw port if active
#   ./install.sh --no-firewall  # install without modifying ufw rules
#   ./install.sh --dry-run      # show what apt-get would install without changing the system
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CONF=/etc/epiphany-webkit-debug/epiphany-webkit-debug.conf
DO_FIREWALL=1
DRY_RUN=0
ORIG_ARGS=("$@")

usage() {
    cat <<EOF
Usage: $0 [options]

Installs epiphany-webkit-debug and any missing dependencies from the .deb files
in this directory without requiring internet access.

  --no-firewall   don't open the web UI port in ufw
  --dry-run       simulate installation (apt-get -s) without making changes
  -h, --help      this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --no-firewall) DO_FIREWALL=0 ;;
        --dry-run)     DRY_RUN=1 ;;
        -h|--help)     usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }
die() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

[ -f "$DIR/Packages" ] || die "Packages index not found in $DIR"
ls "$DIR"/epiphany-webkit-debug_*.deb >/dev/null 2>&1 || die "epiphany-webkit-debug_*.deb not found in $DIR"

if [ "$EUID" -ne 0 ] && [ $DRY_RUN = 0 ]; then
    exec sudo "$0" "${ORIG_ARGS[@]}"
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/lists/partial"
printf 'deb [trusted=yes] file:%s ./\n' "$DIR" >"$TMP/sources.list"

APT_OPTS=(
    -o "Dir::Etc::sourcelist=$TMP/sources.list"
    -o "Dir::Etc::sourceparts=-"
    -o "Dir::State::lists=$TMP/lists"
    -o "APT::Get::List-Cleanup=0"
    -o "APT::Sandbox::User=root"
)

say "Indexing local .deb bundle in $DIR"
apt-get "${APT_OPTS[@]}" update -qq

if [ $DRY_RUN = 1 ]; then
    say "Dry run: showing packages that would be installed"
    apt-get "${APT_OPTS[@]}" install -s --no-install-recommends --reinstall epiphany-webkit-debug
    exit 0
fi

say "Installing epiphany-webkit-debug and missing dependencies (offline)"
DEBIAN_FRONTEND=noninteractive apt-get "${APT_OPTS[@]}" install -y --no-install-recommends --reinstall epiphany-webkit-debug

# Open firewall port in ufw if active
PORT=""
[ -r "$CONF" ] && PORT=$(sed -n '/^\[epiphany-webkit-debug\]/,/^\[/{s/^[[:space:]]*http-port[[:space:]]*=[[:space:]]*\([0-9]\+\).*/\1/p}' "$CONF" | head -n1)
PORT=${PORT:-9480}
if [ $DO_FIREWALL = 1 ] && command -v ufw >/dev/null 2>&1 &&
   ufw status 2>/dev/null | grep -q '^Status: active'; then
    if ufw status 2>/dev/null | grep -Eq "^${PORT}/tcp([[:space:]]+\(v6\))?[[:space:]]+ALLOW"; then
        echo "    firewall (ufw): $PORT/tcp already open"
    else
        say "Opening $PORT/tcp in ufw"
        ufw allow "$PORT/tcp" comment "epiphany-webkit-debug" >/dev/null
    fi
fi

host=$(hostname -I 2>/dev/null | awk '{print $1}')
cat <<EOF

epiphany-webkit-debug is installed.
  Web UI:   http://${host:-<this-host>}:$PORT/
  Config:   $CONF   (add [device:NAME] sections, then reload)
  Data:     /var/lib/epiphany-webkit-debug
  Control:  systemctl {status|stop|start|restart|reload} epiphany-webkit-debug
  Logs:     journalctl -u epiphany-webkit-debug -f
  Remove:   sudo apt-get remove epiphany-webkit-debug   (or --purge to delete config, data and user)
EOF

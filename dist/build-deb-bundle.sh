#!/bin/bash
# Build a self-contained offline Ubuntu .deb bundle:
#   - epiphany-webkit-debug_<version>_<arch>.deb
#   - all transitive runtime dependency .deb packages (from a clean base Ubuntu image)
#   - local APT Packages index
#   - install.sh / uninstall.sh for 100% offline installation
#
# Usage:
#   ./dist/build-deb-bundle.sh                      # Ubuntu 20.04 -> ./build-ubuntu-20.04-deb
#   ./dist/build-deb-bundle.sh --ubuntu 24.04       # Ubuntu 24.04 -> ./build-ubuntu-24.04-deb
#   ./dist/build-deb-bundle.sh --out /path/to/dir   # custom output directory
set -euo pipefail

SRC_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
UBUNTU_VER=20.04
OUT_DIR=""
ENGINE=""

usage() {
    cat <<EOF
Usage: $0 [options]

  --ubuntu VER    Ubuntu release tag (default: 20.04; e.g. 20.04, 22.04, 24.04)
  --out DIR       output directory (default: ./build-ubuntu-<VER>-deb)
  --engine BIN    container engine: podman or docker (default: auto)
  -h, --help      this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --ubuntu)   UBUNTU_VER=${2:?--ubuntu needs a version}; shift ;;
        --ubuntu=*) UBUNTU_VER=${1#*=} ;;
        --out)      OUT_DIR=${2:?--out needs a directory}; shift ;;
        --out=*)    OUT_DIR=${1#*=} ;;
        --engine)   ENGINE=${2:?--engine needs podman or docker}; shift ;;
        --engine=*) ENGINE=${1#*=} ;;
        -h|--help)  usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

if [ -z "$ENGINE" ]; then
    if command -v podman >/dev/null 2>&1; then ENGINE=podman
    elif command -v docker >/dev/null 2>&1; then ENGINE=docker
    else echo "error: podman or docker is required" >&2; exit 1; fi
fi

OUT_DIR=${OUT_DIR:-"$SRC_DIR/build-ubuntu-${UBUNTU_VER}-deb"}
IMAGE="docker.io/library/ubuntu:${UBUNTU_VER}"

say() { printf '\033[1m==> %s\033[0m\n' "$*"; }

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

RUN_FLAGS=(--rm --ulimit nofile=1024:4096)
if [ "$ENGINE" = podman ]; then
    RUN_FLAGS+=(--security-opt label=disable)
fi

say "Stage 1/2: Building epiphany-webkit-debug .deb in $IMAGE ($ENGINE)"
"$ENGINE" run "${RUN_FLAGS[@]}" \
    -v "$SRC_DIR:/work:ro" \
    -v "$OUT_DIR:/out" \
    "$IMAGE" bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
SOUP_PKG=libsoup-3.0-dev
if ! apt-cache show libsoup-3.0-dev >/dev/null 2>&1; then
    SOUP_PKG=libsoup2.4-dev
fi
apt-get install -y -qq gcc cmake ninja-build pkg-config libglib2.0-dev "$SOUP_PKG" libjson-glib-dev dpkg-dev file >/dev/null

mkdir -p /tmp/src
cp -a /work/CMakeLists.txt /work/README.md /work/src /work/tests /work/web /work/dist /tmp/src/
cd /tmp/src
cmake -S . -B build-deb -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
ninja -C build-deb
(cd build-deb && ctest --output-on-failure)
(cd build-deb && cpack -G DEB)
cp -a build-deb/epiphany-webkit-debug_*.deb /out/
'

say "Stage 2/2: Downloading runtime dependency .debs on a clean $IMAGE base"
"$ENGINE" run "${RUN_FLAGS[@]}" \
    -v "$OUT_DIR:/out" \
    "$IMAGE" bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
DEB=$(ls /out/epiphany-webkit-debug_*.deb)
cp "$DEB" /tmp/pkg.deb
mkdir -p /out/partial
apt-get install --download-only --no-install-recommends -y \
    -o Dir::Cache::archives=/out \
    /tmp/pkg.deb
rm -rf /out/partial /out/lock

# Generate local APT Packages index (installed in ephemeral container only)
apt-get install -y -qq dpkg-dev >/dev/null
cd /out
dpkg-scanpackages -m . > Packages
'

install -m 0755 "$SRC_DIR/dist/deb/bundle-install.sh" "$OUT_DIR/install.sh"
install -m 0755 "$SRC_DIR/dist/deb/bundle-uninstall.sh" "$OUT_DIR/uninstall.sh"
cat >"$OUT_DIR/README.txt" <<EOF
epiphany-webkit-debug offline .deb bundle for Ubuntu ${UBUNTU_VER}

Copy this entire directory to the target Ubuntu ${UBUNTU_VER} machine and run:

  ./install.sh              # installs epiphany-webkit-debug and any missing dependencies offline
  ./install.sh --dry-run    # preview what would be installed
  ./uninstall.sh            # remove (keeps config and data)
  ./uninstall.sh --purge    # remove everything including config, data and user
EOF

# Fix ownership if docker ran as root
if [ "$ENGINE" = docker ] && [ "$(id -u)" -ne 0 ]; then
    sudo chown -R "$(id -u):$(id -g)" "$OUT_DIR" 2>/dev/null || true
fi

count=$(ls -1 "$OUT_DIR"/*.deb | wc -l)
size=$(du -sh "$OUT_DIR" | awk '{print $1}')
say "Bundle ready: $OUT_DIR ($count .deb packages, $size)"
ls -la "$OUT_DIR"

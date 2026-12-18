#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../.." && pwd)"

extract_changelog_version() {
    python3 - "${REPO_ROOT}/CHANGELOG.md" <<'PY'
import re, sys
try:
    text = open(sys.argv[1], "r", encoding="utf-8").read()
    m = re.search(r"^##\s+v?([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?)\b", text, re.M)
    print(m.group(1) if m else "2.2.0")
except Exception:
    print("2.2.0")
PY
}

PKG_NAME="tailremote"
PKG_VERSION="${TAILREMOTE_VERSION:-$(extract_changelog_version)}"
PKG_REL="${TAILREMOTE_PKGREL:-1}"
DEB_ARCH="${TAILREMOTE_DEB_ARCH:-$(dpkg --print-architecture)}"
SKIP_TESTS=0
OUT_DIR="${REPO_ROOT}/linux/dist"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --version)
            PKG_VERSION="$2"
            shift 2
            ;;
        --out-dir)
            OUT_DIR="$2"
            shift 2
            ;;
        --skip-tests)
            SKIP_TESTS=1
            shift
            ;;
        -h|--help)
            cat <<EOF
Usage: $(basename "$0") [--version X.Y.Z] [--out-dir DIR] [--skip-tests]

Builds an Ubuntu/Debian .deb package for TailRemote without requiring root.
EOF
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/tailremote-deb.XXXXXX")"
trap 'rm -rf "${WORK_DIR}"' EXIT

BUILD_DIR="${WORK_DIR}/build"
STAGE_DIR="${WORK_DIR}/pkg"

echo "==> Configuring TailRemote v${PKG_VERSION} (${DEB_ARCH})..."
cmake -S "${REPO_ROOT}/linux" -B "${BUILD_DIR}" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DTAILREMOTE_VERSION="${PKG_VERSION}"

echo "==> Building Release binary..."
cmake --build "${BUILD_DIR}"

if [[ "${SKIP_TESTS}" -eq 0 ]]; then
    echo "==> Running unit & contract tests..."
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
fi

echo "==> Staging package layout..."
install -Dm755 "${BUILD_DIR}/tailremote" "${STAGE_DIR}/usr/bin/tailremote"
strip --strip-unneeded -R .comment -R .note.gnu.gold-version -R .note.ABI-tag \
    "${STAGE_DIR}/usr/bin/tailremote"

install -Dm644 "${REPO_ROOT}/linux/packaging/tailremote-host.service" \
    "${STAGE_DIR}/usr/lib/systemd/user/tailremote-host.service"
install -Dm755 "${REPO_ROOT}/linux/packaging/waybar-tailremote.sh" \
    "${STAGE_DIR}/usr/share/tailremote/waybar-tailremote.sh"
install -Dm644 "${REPO_ROOT}/linux/packaging/tailremote.desktop" \
    "${STAGE_DIR}/usr/share/applications/tailremote.desktop"

install -dm755 "${STAGE_DIR}/usr/share/tailremote/web"
cp -a "${REPO_ROOT}/web/." "${STAGE_DIR}/usr/share/tailremote/web/"
python3 "${REPO_ROOT}/scripts/minify-web.py" "${STAGE_DIR}/usr/share/tailremote/web"

if [[ -f "${STAGE_DIR}/usr/share/tailremote/web/icon.svg" ]]; then
    install -dm755 "${STAGE_DIR}/usr/share/icons/hicolor/scalable/apps"
    ln -s /usr/share/tailremote/web/icon.svg \
        "${STAGE_DIR}/usr/share/icons/hicolor/scalable/apps/tailremote.svg"
fi
if [[ -f "${STAGE_DIR}/usr/share/tailremote/web/icon-180.png" ]]; then
    install -dm755 "${STAGE_DIR}/usr/share/icons/hicolor/180x180/apps"
    ln -s /usr/share/tailremote/web/icon-180.png \
        "${STAGE_DIR}/usr/share/icons/hicolor/180x180/apps/tailremote.png"
fi

install -Dm644 "${REPO_ROOT}/LICENSE" \
    "${STAGE_DIR}/usr/share/doc/${PKG_NAME}/copyright"
if [[ -f "${REPO_ROOT}/THIRD_PARTY_LICENSES.md" ]]; then
    install -Dm644 "${REPO_ROOT}/THIRD_PARTY_LICENSES.md" \
        "${STAGE_DIR}/usr/share/doc/${PKG_NAME}/THIRD_PARTY_LICENSES.md"
fi

INSTALLED_KB="$(du -sk "${STAGE_DIR}" | awk '{print $1}')"
install -dm755 "${STAGE_DIR}/DEBIAN"

cat > "${STAGE_DIR}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${PKG_VERSION}-${PKG_REL}
Section: net
Priority: optional
Architecture: ${DEB_ARCH}
Installed-Size: ${INSTALLED_KB}
Maintainer: TailRemote <https://github.com/LewisOrton/tailremote>
Homepage: https://github.com/LewisOrton/tailremote
Depends: libc6, libssl3t64 | libssl3, libwayland-client0, libpipewire-0.3-0t64 | libpipewire-0.3-0, libglib2.0-0t64 | libglib2.0-0, libei1, libx264-165 | libx264-164, curl
Recommends: xdg-desktop-portal-gnome | xdg-desktop-portal, libcairo2, libpango-1.0-0, libpangocairo-1.0-0, libwayland-cursor0, libva2, libva-drm2, libgbm1, libnotify-bin
Suggests: tailscale
Description: Pure-C11 remote desktop host for Ubuntu, GNOME & Wayland
 Zero-client WebRTC remote desktop host over Tailscale or Direct Network
 (LAN / VPN). Supports Ubuntu GNOME Wayland via XDG Desktop Portal,
 PipeWire screen capture, libei input injection, bidirectional clipboard,
 virtual headless displays, and hardware/libx264 H.264 video encoding.
EOF

cat > "${STAGE_DIR}/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e

if [ "$1" = "configure" ]; then
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database -q /usr/share/applications || true
    fi
    if command -v gtk-update-icon-cache >/dev/null 2>&1; then
        gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
    fi
    printf '==> TailRemote installed.\n'
    printf '==> 1. Grant desktop screen & input permission once: tailremote authorize\n'
    printf '==> 2. Start & enable background host service:       systemctl --user enable --now tailremote-host.service\n'
    printf '==> 3. Open the native Wayland control panel:        tailremote panel\n'
fi
exit 0
EOF
chmod 0755 "${STAGE_DIR}/DEBIAN/postinst"

(
    cd "${STAGE_DIR}"
    find usr -type f -print0 | LC_ALL=C sort -z | xargs -0 md5sum > DEBIAN/md5sums
)
chmod 0644 "${STAGE_DIR}/DEBIAN/md5sums"

mkdir -p "${OUT_DIR}"
OUT_DEB="${OUT_DIR}/${PKG_NAME}_${PKG_VERSION}-${PKG_REL}_${DEB_ARCH}.deb"

echo "==> Building ${OUT_DEB}..."
dpkg-deb --root-owner-group -Zxz --build "${STAGE_DIR}" "${OUT_DEB}"

DEB_BYTES="$(stat -c '%s' "${OUT_DEB}")"
DEB_KB="$(( (DEB_BYTES + 1023) / 1024 ))"
echo "==> Done: ${OUT_DEB} (${DEB_KB} KB)"

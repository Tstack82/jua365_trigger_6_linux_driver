#!/usr/bin/env bash
# Install the driver as a DKMS module (rebuilds automatically on kernel updates
# when matching kernel headers are installed). Works on Arch, Debian/Ubuntu,
# Fedora and other dkms-based distributions.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD

PKG=jua365-trigger6
VER=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' dkms.conf)
if [[ -z "$VER" ]]; then
    echo "could not read PACKAGE_VERSION from dkms.conf" >&2
    exit 1
fi
if ! command -v dkms >/dev/null 2>&1; then
    echo "dkms is not installed. Install dkms and the kernel headers for $(uname -r) first:" >&2
    echo "  Arch:          sudo pacman -S --needed dkms base-devel linux-lts-headers" >&2
    echo "  Debian/Ubuntu: sudo apt install build-essential dkms linux-headers-\$(uname -r)" >&2
    echo "  Fedora:        sudo dnf install make gcc dkms kernel-devel kernel-headers" >&2
    exit 1
fi

if [[ ${EUID:-$(id -u)} -eq 0 ]]; then
    SUDO=()
else
    SUDO=(sudo)
fi

SRC="/usr/src/$PKG-$VER"
echo "== Installing DKMS source tree to $SRC =="
"${SUDO[@]}" rm -rf "$SRC"
"${SUDO[@]}" mkdir -p "$SRC"
tar --exclude='*.ko' --exclude='*.o' --exclude='*.mod' --exclude='*.mod.c' \
    --exclude='__pycache__' -cf - \
    kdriver dkms.conf packaging README.md CHANGELOG.md LICENSE BENCHMARK.md STATUS.md |
    "${SUDO[@]}" tar -xf - -C "$SRC"

echo "== Registering and building with DKMS =="
"${SUDO[@]}" dkms remove -m "$PKG" -v "$VER" --all 2>/dev/null || true
"${SUDO[@]}" dkms add -m "$PKG" -v "$VER"
"${SUDO[@]}" dkms build -m "$PKG" -v "$VER"
"${SUDO[@]}" dkms install -m "$PKG" -v "$VER"

echo "== Installing modprobe options and udev rule =="
"${SUDO[@]}" install -D -m 0644 packaging/t6.conf /etc/modprobe.d/t6.conf
"${SUDO[@]}" install -D -m 0644 packaging/99-mct-trigger6.rules \
    /etc/udev/rules.d/99-mct-trigger6.rules
"${SUDO[@]}" depmod -a
"${SUDO[@]}" udevadm control --reload-rules || true
"${SUDO[@]}" udevadm trigger --subsystem-match=usb || true
"${SUDO[@]}" modprobe t6 || true

cat <<EOF

DKMS install complete ($PKG $VER).
Check with:  dkms status; lsmod | grep '^t6'; journalctl -k | grep -i t6
Remove with: sudo dkms remove -m $PKG -v $VER --all
             and remove /etc/modprobe.d/t6.conf and
             /etc/udev/rules.d/99-mct-trigger6.rules
EOF

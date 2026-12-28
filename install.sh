#!/usr/bin/env bash
# Build and install the t6 kernel module plus its modprobe and udev config.
# Run from anywhere: ./install.sh
set -euo pipefail
cd "$(dirname "$0")"

if [[ ${EUID:-$(id -u)} -eq 0 ]]; then
    SUDO=()
else
    SUDO=(sudo)
fi

echo "== Building t6.ko =="
make

echo "== Installing t6.ko and running depmod =="
"${SUDO[@]}" make -C kdriver install

echo "== Installing modprobe options and udev rule =="
"${SUDO[@]}" install -D -m 0644 packaging/t6.conf /etc/modprobe.d/t6.conf
"${SUDO[@]}" install -D -m 0644 packaging/99-mct-trigger6.rules \
    /etc/udev/rules.d/99-mct-trigger6.rules

echo "== Reloading udev rules =="
"${SUDO[@]}" udevadm control --reload-rules || true
"${SUDO[@]}" udevadm trigger --subsystem-match=usb || true

echo "== Loading t6 =="
"${SUDO[@]}" depmod -a
"${SUDO[@]}" modprobe t6 || true

cat <<'EOF'

Installed. If the adapter was already plugged in before the rules were loaded,
unplug and replug it (or reboot). Check with:

  lsmod | grep '^t6'
  journalctl -k | grep -i t6

Uninstall with: sudo make uninstall
(and remove /etc/modprobe.d/t6.conf, /etc/udev/rules.d/99-mct-trigger6.rules)
EOF

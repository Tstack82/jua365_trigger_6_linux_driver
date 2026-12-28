# Packaging and installation

Three ways to install the driver, from quick test to permanent setup.

## 1. One-command install

```bash
git clone https://github.com/Tstack82/jua365_trigger_6_linux_driver.git
cd jua365_trigger_6_linux_driver
./install.sh
```

Builds `kdriver/t6.ko`, copies it to `/lib/modules/$(uname -r)/extra/`, runs
`depmod`, installs `packaging/t6.conf` and
`packaging/99-mct-trigger6.rules`, reloads udev and loads `t6`.

## 2. DKMS (any distro)

DKMS rebuilds the module automatically after kernel upgrades, as long as the
matching kernel headers are installed. Install prerequisites first:

| Distro | Command |
|---|---|
| Arch / EndeavourOS | `sudo pacman -S --needed dkms base-devel linux-lts-headers` (or `linux-headers`) |
| Debian / Ubuntu | `sudo apt install build-essential dkms linux-headers-$(uname -r)` |
| Fedora | `sudo dnf install make gcc dkms kernel-devel kernel-headers` |
| openSUSE | `sudo zypper install dkms make gcc kernel-devel` |

Then:

```bash
sudo ./packaging/dkms-install.sh
```

This installs the source to `/usr/src/jua365-trigger6-1.2.0`, registers and
builds it with DKMS, installs the modprobe/udev files and loads the module.
Select the right headers when you have several kernels (Arch's `dkms` builds
for every kernel that has headers installed).

Remove it with:

```bash
sudo dkms remove -m jua365-trigger6 -v 1.2.0 --all
sudo rm -f /etc/modprobe.d/t6.conf /etc/udev/rules.d/99-mct-trigger6.rules
sudo depmod -a
```

## 3. Arch package (PKGBUILD / AUR)

`packaging/arch/PKGBUILD` builds `jua365-trigger6-dkms` from the GitHub release
tarball `v1.2.0`:

```bash
cd packaging/arch
makepkg -si
```

To publish on the AUR, create the `jua365-trigger6-dkms` AUR repo, copy
`PKGBUILD` and `jua365-trigger6-dkms.install` into it, generate `.SRCINFO` with
`makepkg --printsrcinfo > .SRCINFO`, and push. The `v1.2.0` tag must be pushed
to GitHub first so the source URL resolves.

## Manual build / unload

```bash
make                    # build kdriver/t6.ko
sudo make install       # copy to /lib/modules/$(uname -r)/extra/ + depmod
sudo make uninstall
```

If the adapter is already plugged in before the udev rule is installed,
unplug and replug it (or reboot). Unloading while a desktop session owns the
DRM card is safe now (unbind/rebind or reboot is simplest).

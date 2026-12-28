# Contributing

Thanks for helping improve the JUA365 / MCT Trigger 6 Linux driver. All kinds of
help are useful, even without writing kernel code.

## Good ways to help

- **Build reports** on other distros/kernels (the GitHub Actions matrix covers
  a few; real reports are better). Please include `uname -r`, distro, headers
  package and whether `make` succeeds.
- **Hardware reports** for other Trigger 6 adapters (`lsusb | grep -i 0711`).
  The driver currently binds the j5create JUA365 (`0711:5601`); other adapters
  may need quirks or protocol differences.
- **Testing** desktop use, hotplug, suspend/resume, modes, benchmark runs.
- **Kernel work** — the main open optimisation is URB pipelining to push
  full-screen 1080p from ~50 towards 60 fps; `slot_flips=1` (hidden-slot
  rotation) also needs profiling.
- **Packaging** — AUR, Debian/Fedora packages, DKMS improvements.
- **Docs** — setup notes, troubleshooting, screenshots/demo media.

## Reporting a bug

Open an issue using the **Bug report** template and include:

```bash
uname -r
lsusb -d 0711:5601
cat /sys/bus/usb/drivers/t6_usb/*/layout 2>/dev/null
lsmod | grep '^t6'
journalctl -k | grep -iE 't6|usb 2-1' | tail -80
```

Also say how you installed it (`./install.sh`, DKMS, `make install`, AUR),
whether `chunk_kb`/`slot_flips` are changed from defaults, and what you saw
(black screen, tearing, stutter, error messages).

## Building and testing locally

```bash
make                               # build kdriver/t6.ko
sudo make load-fast2               # load with the recommended options
# or: ./install.sh / sudo ./packaging/dkms-install.sh
make -C t6poc dry-run              # userspace PoC dry run (needs Python)
python3 scripts/make_benchmark_chart.py
```

Please test at least `make` and (if you have the hardware) desktop operation +
unbind/rebind before submitting a PR.

## Pull requests

- Keep changes focused; one topic per PR.
- Do not commit build artifacts (`*.ko`, `*.o`, `.venv/`), vendor Windows
  binaries/captures, or personal status/tracker files.
- Update `CHANGELOG.md` and the relevant docs when behaviour changes.
- If you change benchmark numbers, update `BENCHMARK.md` and regenerate
  `docs/benchmark-chart.svg` with `python3 scripts/make_benchmark_chart.py`.
- When using facts or code from other projects, add the credit to
  `README.md` / comments; everything here is GPL-2.0.

## Licensing

By contributing you agree that your contributions are licensed under
GPL-2.0, the same licence as the repository.

## Conduct

Be respectful and constructive. This is a small hobby project maintained in
spare time; clear reproduction details and patience are appreciated.

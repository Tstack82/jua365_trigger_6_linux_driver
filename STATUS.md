# JUA365 / MCT Trigger 6 Linux Driver — Project Status

| # | Milestone | Status |
|---|---|---|
| 1 | Project venv, Makefile and README | Done |
| 2 | Upstream capture re-run and verification harness | Done — all checks passed |
| 3 | Static review of userspace proof-of-concept | Done |
| 4 | Framebuffer allocation rule | Answered — vendor VRAM layout implemented; hardware re-check pending |
| 5 | Upstream issue with protocol findings | Done — cyrozap/mct-usb-display-adapter-re issue #12 |
| 6 | Hardware re-verification | Done |
| 7 | Raw-pixel writes to both outputs | Done |
| 8 | Two monitors at once under DRM | Done |
| 9 | Hotplug via interrupt endpoint | Done |
| 10 | Gamma channel-order mapping | Done |
| 11 | Out-of-tree kernel DRM/KMS driver | Done |
| 12 | Damage tracking / dirty-row updates | Done |
| 13 | Mainline protocol unknowns | Answered — layout and scanout tracking implemented; hardware re-check pending |
| 14 | Public repo with README and licence | Done |
| 15 | Latency pass: async presentation, SSE2 NV12 conversion, 512 KiB chunks | Done — ~50 fps at 1920×1080 on the test machine |
| 16 | Safe unbind/unplug teardown | Done |
| 17 | Vendor VRAM layout, hidden-slot writes, flip commands and mode tables | Done — layout, mode tables and flip fence verified on hardware; hidden-slot rotation is opt-in (`slot_flips=1`) pending performance work |
| 18 | URB pipelining for full-screen 1080p60 video | Todo |
| 19 | Benchmark report vs DisplayLink 6000 | Done — 49.4 fps average vs 36.2; see `BENCHMARK.md` |
| 20 | Repo polish, one-command/DKMS/AUR packaging, release notes and chart | Done — v1.2.0 |
| 21 | CONTRIBUTING, issue templates, GitHub Actions multi-distro build matrix | Done — Arch/Debian/Ubuntu/Fedora builds verified |

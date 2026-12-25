# Benchmark results — J5Create JUA365 vs DisplayLink 6000

Software-path measurements on the same laptop (Intel Core i7-7500U, Linux
`6.18.70-1-lts`, KDE Plasma 6.8.4 Wayland) with the same two HP VH240a
monitors at 1920×1080 and the same automated workload. These are compositor/
DRM/USB measurements, not camera-based photon-latency tests.

## Improvements from the initial release

Before = initial public release `50be22e` with synchronous 100 KiB raw writes.
After = current driver `7a9468e` with asynchronous coalescing updates, SSE2
XRGB8888→NV12 conversion, 512 KiB bulk chunks, per-slot row dirty maps and
in-place updates (`slot_flips=0`).

| Metric (two-output average) | Before (`50be22e`) | After (`7a9468e`) | DisplayLink 6000 |
|---|---:|---:|---:|
| Presented FPS | 16.60 | **49.39** | 36.20 |
| Sustained commit → present | 159.26 ms | **30.98 ms** | 44.97 ms |
| Isolated compositor → present | 66.49 ms | **36.33 ms** | 32.50 ms |
| Mean presentation interval | 59.48 ms | **20.26 ms** | 27.64 ms |
| p95 presentation interval | 77.67 ms | **23.60 ms** | 46.86 ms |
| Estimated dropped frames / 60 s | 2547 | **118** | 1209 |
| Stutter intervals (normalized) | 100% | **~14.5%** | ~72% |

Key changes behind the improvement:

- **Asynchronous, coalescing presentation** — the DRM commit converts damaged
  pixels and returns; a worker sends the newest frame, so frames never queue
  up stale.
- **SSE2 XRGB8888→NV12 conversion** — ~8.4 ms → ~2.2 ms per 1080p frame
  (scalar fallback kept).
- **512 KiB bulk chunks** — fewer USB transactions; chunk size is tunable via
  `chunk_kb` and the `chunk_kb` sysfs attribute.
- **Dirty-row updates** — only changed rows are copied and sent; an unchanged
  frame costs no USB traffic.

## Test alignment and setup

| Condition | DisplayLink 6000 | J5Create JUA365 |
|---|---|---|
| Host | Same test laptop, Intel Core i7-7500U | Same host |
| OS/session | EndeavourOS, Linux 6.18.70-1-lts, KDE Plasma 6.8.4 Wayland | Same |
| Adapter | DisplayLink DL-6000 series, USB `17e9:6000` | j5create JUA365, MCT T6-688SL, USB `0711:5601` |
| Driver | DisplayLink 6.4-1 + EVDI 1.15.1 | Custom out-of-tree `t6` 1.0.0, Git `7a9468e` (`chunk_kb=512`, `slot_flips=0`) |
| USB link | SuperSpeed 5 Gbps | SuperSpeed 5 Gbps |
| Driver update model | DisplayLink userspace manager + EVDI | XRGB8888→NV12 conversion (SSE2), dirty-row detection, asynchronous coalescing worker, 512 KiB raw bulk chunks, in-place writes |
| Target mode | 1920×1080 @ 60 Hz on both outputs | Same |
| Latency samples | 15 per output | 15 per output |
| Pacing duration | 60 seconds per output | 60 seconds per output |
| Physical monitor settings | User checked before test | User checked before test |
| Camera/optical measurement | Not performed | Not performed |

### Physical-monitor pairing

Comparisons are aligned by the actual monitor, not by connector number:

| Physical monitor | DisplayLink output | JUA365 output |
|---|---|---|
| Center HP VH240a | `DVI-I-2` | `HDMI-A-3` |
| Right HP VH240a | `DVI-I-1` | `HDMI-A-2` |

## 1. Mode support

| Monitor | DisplayLink KScreen checks | JUA365 KScreen checks | 1920×1080 @ 60 Hz |
|---|---:|---:|---:|
| Center HP VH240a | 25/25 passed | 25/25 passed | PASS on both (software path) |
| Right HP VH240a | 25/25 passed | 25/25 passed | PASS on both (software path) |

**Result: tied for the automated mode-path test.** Each adapter passed all 25 KScreen mode IDs on each output. These are KScreen/software-path checks, not camera/optical confirmation of physical pixels, and non-1080p modes were not individually validated on the monitors. The DRM-only `720x400 @ 70.08 Hz` mode was recorded but not tested on either adapter.

## 2. Latency comparison

Each value below is the mean of 15 full-screen, high-entropy frame-change runs. **Δ = JUA365 − DisplayLink**; a positive latency delta means the JUA365 took longer to reach that software milestone.

| Monitor | Metric | DisplayLink | JUA365 | Δ | JUA365 / DisplayLink |
|---|---|---:|---:|---:|---:|
| Center HP VH240a | Compositor → present | 33.762 ms | 34.144 ms | +0.382 ms | 1.01× |
| Center HP VH240a | Commit → first USB burst | 35.855 ms | 38.961 ms | +3.106 ms | 1.09× |
| Center HP VH240a | Commit → last USB activity | 80.403 ms | 53.741 ms | -26.662 ms | 0.67× |
| Center HP VH240a | Commit → present during sustained pacing | 42.998 ms | 31.588 ms | -11.410 ms | 0.73× |
| Right HP VH240a | Compositor → present | 31.246 ms | 38.505 ms | +7.259 ms | 1.23× |
| Right HP VH240a | Commit → first USB burst | 36.373 ms | 43.795 ms | +7.422 ms | 1.20× |
| Right HP VH240a | Commit → last USB activity | 65.657 ms | 58.382 ms | -7.275 ms | 0.89× |
| Right HP VH240a | Commit → present during sustained pacing | 46.938 ms | 30.379 ms | -16.559 ms | 0.65× |

### Latency distributions

Values are **mean ± standard deviation [minimum–maximum]**.

| Monitor / adapter | Compositor → present | First USB burst | Last USB activity |
|---|---|---|---|
| Center HP VH240a — DisplayLink | 33.762 ± 7.530 ms [23.988–46.447] | 35.855 ± 6.707 ms [26.581–46.449] | 80.403 ± 26.647 ms [47.563–117.261] |
| Center HP VH240a — JUA365 | 34.144 ± 5.294 ms [23.926–43.634] | 38.961 ± 5.363 ms [27.777–47.586] | 53.741 ± 5.250 ms [42.232–62.391] |
| Right HP VH240a — DisplayLink | 31.246 ± 6.529 ms [20.266–42.585] | 36.373 ± 11.470 ms [22.241–73.516] | 65.657 ± 14.620 ms [45.774–92.442] |
| Right HP VH240a — JUA365 | 38.505 ± 6.358 ms [27.091–47.439] | 43.795 ± 6.379 ms [30.849–51.712] | 58.382 ± 6.298 ms [45.373–66.679] |

## 3. Frame pacing over 60 seconds

Both tests displayed the same 1920×1080 scrolling-bar pattern with full-surface damage on every frame. This is a demanding sustained-update workload, not a partial-damage typical-desktop test.

| Metric | DisplayLink center | JUA365 center | DisplayLink right | JUA365 right |
|---|---:|---:|---:|---:|
| Measured duration (s) | 60.0080 | 60.0018 | 60.0002 | 60.0019 |
| Frames committed | 2128 | 2911 | 2232 | 3018 |
| Frames presented | 2128 | 2911 | 2216 | 3016 |
| Frames discarded | 0 | 0 | 16 | 2 |
| Frames pending at drain cutoff | 0 | 0 | 0 | 0 |
| Effective presented FPS | 35.462 | 48.515 | 36.933 | 50.265 |
| Mean commit → present (ms) | 42.998 | 31.588 | 46.938 | 30.379 |
| Mean presentation interval (ms) | 28.209 | 20.614 | 27.079 | 19.898 |
| p95 presentation interval (ms) | 47.893 | 25.835 | 45.819 | 21.365 |
| Maximum presentation interval (ms) | 68.282 | 50.693 | 65.755 | 62.259 |
| Estimated dropped frames | 1177 | 163 | 1241 | 74 |
| Stutter intervals | 1527 | 515 | 1605 | 339 |
| Stutter as % of measured intervals | 71.79% | 17.70% | 72.46% | 11.24% |
| USB URBs/second (protocol-specific) | 96.34 | 458.62 | 120.43 | 441.99 |

### FPS comparison by physical monitor

| Monitor | DisplayLink FPS | JUA365 FPS | Faster adapter | Ratio |
|---|---:|---:|---|---:|
| Center HP VH240a | 35.462 | 48.515 | JUA365 | 1.37× |
| Right HP VH240a | 36.933 | 50.265 | JUA365 | 1.36× |

## 4. Two-output averages

These are simple, unweighted arithmetic means of the two physical-monitor results. Latency ratios are JUA365 divided by DisplayLink; for FPS, a lower ratio is worse.

| Metric | DisplayLink average | JUA365 average | Δ (JUA365 − DisplayLink) | JUA365 / DisplayLink |
|---|---:|---:|---:|---:|
| Compositor → present (ms) | 32.504 | 36.325 | +3.821 | 1.12× |
| First USB activity (ms) | 36.114 | 41.378 | +5.264 | 1.15× |
| Last USB activity (ms) | 73.030 | 56.061 | -16.969 | 0.77× |
| Effective presented FPS | 36.198 | 49.390 | +13.192 | 1.36× |
| Mean presentation interval (ms) | 27.644 | 20.256 | -7.388 | 0.73× |
| Pacing commit → present (ms) | 44.968 | 30.984 | -13.985 | 0.69× |
| Estimated dropped frames per 60 s | 1209.000 | 118.500 | -1090.500 | 0.10× |
| p95 presentation interval (ms) | 46.856 | 23.600 | -23.256 | 0.50× |

## Interpretation

1. **Sustained motion favours the J5Create JUA365.** It delivered **1.36×** the other adapter's average presented FPS (49.390 vs. 36.198); mean presentation interval was **20.256 ms for the JUA365 vs. 27.644 ms for DisplayLink**, and p95 interval was **23.600 ms vs. 46.856 ms**.
2. **Isolated compositor-to-present latency favours DisplayLink 6000.** The JUA365 averaged **36.325 ms vs. 32.504 ms** for DisplayLink (1.12×, slightly higher than DisplayLink).
3. **Sustained commit-to-present favours J5Create JUA365.** Mean time was **30.984 ms for the JUA365 vs. 44.968 ms for DisplayLink** (0.69×).
4. **Stutter normalized by measured intervals:** the JUA365 averaged **14.5%** stutter intervals (mean of the two monitors; 17.7% / 11.2%), versus **72.1%** for DisplayLink (71.8% / 72.5%). Absolute stutter counts should not be compared without this normalization, since an adapter that presents fewer frames has fewer intervals to mark.
5. **The commit-to-last-USB-activity figure is a protocol-dependent proxy**, not a cross-protocol verdict: the adapters use different transfer formats, URB patterns, compression/conversion paths, and presentation behavior. The compositor and sustained pacing results above are the more meaningful indicators for this workload.
6. **URB counts and CPU percentages are not apples-to-apples.** The drivers use different transfer formats, URB sizes, and process architectures. DisplayLinkManager CPU and whole-process KWin CPU cannot be ranked as equivalent driver-efficiency measurements.
7. **This does not establish typical-desktop or video-playback performance.** Full-surface damage limits the JUA365 driver's opportunity to benefit from dirty-row updates. Partial-damage application workloads could produce different results.

## Conclusion

For this host, these two HP VH240a monitors, and the tested 1080p full-screen motion workload, **the J5Create JUA365 is the better-performing adapter**: 1.36× the average presented FPS (49.390 vs. 36.198), lower sustained commit-to-present time (30.984 ms vs. 44.968 ms), lower p95 presentation interval (23.600 ms vs. 46.856 ms), and far fewer estimated dropped frames (118 vs. 1209 per 60 s). Its isolated compositor-to-present latency was 36.325 ms vs. 32.504 ms for DisplayLink (1.12×, slightly higher than DisplayLink).

The JUA365 driver exposed both outputs and passed the same automated mode-path checks. Further JUA365 work (URB pipelining, partial-damage benchmarks, and camera-based latency measurement) would broaden the comparison.

## Scope and limitations

- Software compositor/DRM/USB measurements only; no phone/high-speed-camera photon latency or optical frame analysis.
- Same host, monitors, target resolution, test application, and workload; runs occurred sequentially, so background system conditions were not laboratory-controlled.
- Only 1920×1080-class HP monitors were used. No 4K capability or performance conclusion is made.
- Non-1080p mode results are automated KScreen/software-path checks; neither run used camera/optical confirmation of physical pixels.
- Frames still pending presentation feedback at the final drain cutoff are reported separately and are not counted as presented or dropped.
- No formal HDMI compliance testing was performed.

# Head-to-Head Benchmark: `chromium-rtci` vs Stock Chromium

- **Generated**: 2026-12-18T16:56:36.573Z
- **Host**: darwin / aarch64
- **Browser Mode**: headed
- **Stock**: Stock Chromium 162 (libwebrtc) (`/Volumes/Workbench/chromium/builds/ContentShell-Stock.app/Contents/MacOS/Content Shell`)
- **RTCI**: chromium-rtci 162 (native rtci) (`/Volumes/Workbench/chromium/builds/ContentShell-Rtci.app/Contents/MacOS/Content Shell`)

> **Architecture Note (Native Zero-IPC Phase 1 Seam):**
> Both binaries are built from the exact same Chromium 162 source tree (`is_debug = false`, `dcheck_always_on = false`),
> differing only by the GN flag `use_rtci_webrtc = false` (stock `libwebrtc`) vs `use_rtci_webrtc = true` (native in-process
> Rust `librtci_chromium_bridge.a` wired directly into Blink's `PeerConnectionDependencyFactory::CreatePeerConnection`).
> In this Phase 1 build, `libwebrtc` is still linked alongside `librtci_chromium_bridge.a` (so binary size temporarily
> includes both stacks until Phase 2 strips `libwebrtc`), and Blink media track encode/decode frames (Suite 5)
> are not yet wired to `rtci_cr_pc_write_rtp` (Phase 2). Suites 1–4 exercise the real zero-IPC Rust `rtci` engine
> over full ICE + DTLS 1.3 (`FEFC`) + Post-Quantum `X25519MLKEM768` (`4588`) + SCTP.

## 1. Engine Fingerprint & Binary Size

| Metric | Stock Chromium | chromium-rtci |
| --- | --- | --- |
| Framework Binary Size | 299.76 MiB | 321.29 MiB (+7.2% (slower/higher)) |
| Extension / Native Marker | `stock libwebrtc` | `native chromium-rtci (use_rtci_webrtc=true)` |
| DTLS Version | `FEFC` | `FEFC` |
| DTLS Cipher | `TLS_AES_128_GCM_SHA256` | `TLS_AES_128_GCM_SHA256` |
| TLS Key Exchange Group | `4588` | `4588` |
| SRTP Cipher | `SRTP_AES128_CM_HMAC_SHA1_80` | `SRTP_AES128_CM_HMAC_SHA1_80` |
| Candidate Types | host | host |

## 2. Call Setup Latency (20 consecutive calls)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Min (ms) | 7.6 | 4.7 | -38.2% (faster/better) |
| p50 (ms) | 10.7 | 5.2 | -51.4% (faster/better) |
| p95 (ms) | 33.5 | 5.6 | -83.3% (faster/better) |
| p99 (ms) | 55.8 | 6.4 | -88.5% (faster/better) |
| Mean (ms) | 16.765 | 5.24 | -68.7% (faster/better) |
| Failures | 0 | 0 | - |

## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)

| Concurrent PCs | Stock Chromium OS RSS (MiB) | chromium-rtci OS RSS (MiB) | RSS Delta | Stock Create (ms) | RTCI Create (ms) | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 863.64 | 878.41 | +1.7% (slower/higher) | - | - | 0.97 | 1.09 |
| 1 | 859.52 | 878.56 | +2.2% (slower/higher) | 2 | 1 | 0.97 | 1.09 |
| 10 | 860.91 | 875.72 | +1.7% (slower/higher) | 12.4 | 10 | 0.99 | 1.11 |
| 25 | 863.19 | 877.88 | +1.7% (slower/higher) | 15.2 | 12.6 | 1.01 | 1.13 |
| 50 | 867.06 | 881.55 | +1.7% (slower/higher) | 29.6 | 17.8 | 1.03 | 1.15 |

- **Net OS RSS Growth (0 → 50 PCs)**: Stock = **+3.42 MiB** (0.068 MiB/PC); chromium-rtci = **+3.14 MiB** (0.063 MiB/PC).

## 4. DataChannel Throughput (10 MiB) & Tail Latency (500 pings)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Bulk Throughput (Mbps) | 253.59 | 1018.03 | +301.4% (faster/better) |
| Bulk Elapsed (ms) | 330.8 | 82.4 | -75.1% (faster/better) |
| Ping-Pong Mean (ms) | 0.141 | 0.087 | -38.3% (faster/better) |
| Ping-Pong p50 (ms) | 0.1 | 0.1 | 0.0% (parity) |
| Ping-Pong p95 (ms) | 0.2 | 0.2 | 0.0% (parity) |
| Ping-Pong p99 (ms) | 0.2 | 0.2 | 0.0% (parity) |
| Ping-Pong Max (ms) | 1.4 | 0.2 | -85.7% (faster/better) |

## 5. Multi-Stream Video Pipeline

| Streams | Stock Chromium Encode FPS | chromium-rtci Encode FPS | Stock Chromium Decode FPS | chromium-rtci Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 26 | 0 | 26 | 0 | 0 | 0 | 0 | 0 |
| 4 | 30 | 0 | 30 | 0 | 0.5 | 0 | 0 | 0 |
| 8 | 29.75 | 0 | 29.38 | 0 | 0.375 | 0 | 0 | 0 |

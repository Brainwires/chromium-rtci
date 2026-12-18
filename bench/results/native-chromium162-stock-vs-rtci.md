# Head-to-Head Benchmark: `chromium-rtci` vs Stock Chromium

- **Generated**: 2026-12-18T17:38:32.374Z
- **Host**: darwin / aarch64
- **Browser Mode**: headed
- **Stock**: Stock Chromium 162 (libwebrtc) (`/Volumes/Workbench/chromium/builds/ContentShell-Stock.app/Contents/MacOS/Content Shell`)
- **RTCI**: chromium-rtci 162 (native rtci + P2PSocketManager + VP8) (`/Volumes/Workbench/chromium/builds/ContentShell-Rtci.app/Contents/MacOS/Content Shell`)

> **Architecture Note (Native Zero-IPC Phase 2 — Sandboxed `P2PSocketManager` + Blink VP8 Video):**
> Both binaries are built from the exact same Chromium 162 source tree (`is_debug = false`, `dcheck_always_on = false`),
> differing only by the GN flag `use_rtci_webrtc = false` (stock `libwebrtc`) vs `use_rtci_webrtc = true` (native in-process
> Rust `librtci_chromium_bridge.a` wired directly into Blink's `PeerConnectionDependencyFactory::CreatePeerConnection`).
> All 5 suites exercise the real zero-IPC Rust `rtci` engine end-to-end: ICE + DTLS 1.3 (`FEFC`) + Post-Quantum
> `X25519MLKEM768` (`4588`) + SCTP DataChannels + real Blink VP8 video encode/decode pipelines over SRTP, with all UDP/DNS
> traffic brokered through Chromium's `network::mojom::P2PSocketManager` Mojo IPC (works with Chromium's renderer sandbox enabled).
> In this build, `libwebrtc` is still linked alongside `librtci_chromium_bridge.a` (so framework binary size temporarily
> includes both stacks until `libwebrtc` is stripped from the GN graph).

## 1. Engine Fingerprint & Binary Size

| Metric | Stock Chromium | chromium-rtci |
| --- | --- | --- |
| Framework Binary Size | 299.76 MiB | 324.64 MiB (+8.3% (slower/higher)) |
| Extension / Native Marker | `stock libwebrtc` | `native chromium-rtci (use_rtci_webrtc=true)` |
| DTLS Version | `FEFC` | `FEFC` |
| DTLS Cipher | `TLS_AES_128_GCM_SHA256` | `TLS_AES_128_GCM_SHA256` |
| TLS Key Exchange Group | `4588` | `4588` |
| SRTP Cipher | `SRTP_AES128_CM_HMAC_SHA1_80` | `SRTP_AES128_CM_HMAC_SHA1_80` |
| Candidate Types | host | host |

## 2. Call Setup Latency (20 consecutive calls)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Min (ms) | 5.8 | 4.9 | -15.5% (faster/better) |
| p50 (ms) | 7.6 | 5.4 | -28.9% (faster/better) |
| p95 (ms) | 14.8 | 6.2 | -58.1% (faster/better) |
| p99 (ms) | 121.3 | 6.4 | -94.7% (faster/better) |
| Mean (ms) | 14.045 | 5.39 | -61.6% (faster/better) |
| Failures | 0 | 0 | - |

## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)

| Concurrent PCs | Stock Chromium OS RSS (MiB) | chromium-rtci OS RSS (MiB) | RSS Delta | Stock Create (ms) | RTCI Create (ms) | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 877.8 | 926.42 | +5.5% (slower/higher) | - | - | 0.97 | 1.33 |
| 1 | 873.67 | 926.92 | +6.1% (slower/higher) | 2.7 | 1 | 0.97 | 1.33 |
| 10 | 875.06 | 929.27 | +6.2% (slower/higher) | 12.7 | 12.2 | 0.99 | 1.35 |
| 25 | 876.98 | 939.7 | +7.2% (slower/higher) | 18.6 | 16.7 | 1.01 | 1.37 |
| 50 | 881.23 | 957.53 | +8.7% (slower/higher) | 28.5 | 26.5 | 1.03 | 1.39 |

- **Net OS RSS Growth (0 → 50 PCs)**: Stock = **+3.43 MiB** (0.069 MiB/PC); chromium-rtci = **+31.11 MiB** (0.622 MiB/PC).

## 4. DataChannel Throughput (10 MiB) & Tail Latency (500 pings)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Bulk Throughput (Mbps) | 269.56 | 468.38 | +73.8% (faster/better) |
| Bulk Elapsed (ms) | 311.2 | 179.1 | -42.4% (faster/better) |
| Ping-Pong Mean (ms) | 0.139 | 0.177 | +27.3% (slower/higher) |
| Ping-Pong p50 (ms) | 0.1 | 0.2 | +100.0% (slower/higher) |
| Ping-Pong p95 (ms) | 0.2 | 0.3 | +50.0% (slower/higher) |
| Ping-Pong p99 (ms) | 0.2 | 0.3 | +50.0% (slower/higher) |
| Ping-Pong Max (ms) | 1.6 | 0.5 | -68.8% (faster/better) |

## 5. Multi-Stream Video Pipeline

| Streams | Stock Chromium Encode FPS | chromium-rtci Encode FPS | Stock Chromium Decode FPS | chromium-rtci Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 20 | 27 | 21 | 27 | 1 | 0.389 | 0 | 0 |
| 4 | 29.75 | 28.75 | 29.5 | 28.75 | 0.25 | 0.414 | 0 | 0 |
| 8 | 29.88 | 29.38 | 29.5 | 29.38 | 0.375 | 0.217 | 0 | 0 |

# Live Preview Benchmark: Stock Chrome (`libwebrtc`) vs Chrome + `rtci-chrome-ext` (Rust `rtci`)

- **Generated**: 2026-12-18T13:52:49.738Z
- **Host**: darwin / aarch64
- **Browser Mode**: `--headless=new`
- **Stock**: Stock Chrome (libwebrtc) (`/Applications/Google Chrome.app/Contents/MacOS/Google Chrome`)
- **RTCI**: Chrome + rtci-chrome-ext (Rust rtci over localhost WS bridge) (`/Applications/Google Chrome.app/Contents/MacOS/Google Chrome`, `rtci-chrome-bridge` release binary = 21.01 MiB)

> **Architecture Note (Preview IPC vs Native `chromium-rtci`):**
> This preview benchmark runs unmodified Google Chrome with the `rtci-chrome-ext` MV3 extension routing
> WebRTC calls to the native Rust `rtci-chrome-bridge` process over **localhost WebSocket IPC** (`ws://127.0.0.1`),
> including JSON/base64 RPC serialization for DataChannel messages, `MessageChannel` hopping between MAIN and
> ISOLATED worlds, and WebCodecs VP8 encode/decode framing over binary WebSocket frames.
> Consequently, DataChannel throughput/RTT and per-call setup include measurable **localhost WS + JSON/base64 IPC overhead**
> that will be eliminated in the upcoming **zero-IPC native `chromium-rtci` C++ FFI build** (where `librtci_chromium_bridge.a`
> links directly inside Blink's `RTCPeerConnectionHandler`).

## 1. Engine Fingerprint & Binary Size

| Metric | Stock Chrome | Chrome + rtci-chrome-ext |
| --- | --- | --- |
| Browser Binary | 0.33 MiB (launcher) | Same Chrome binary + 21.01 MiB `rtci-chrome-bridge` |
| Extension / Native Marker | `stock libwebrtc` | `rtci-chrome-ext (active)` |
| DTLS Version | `FEFC` | `FEFC` |
| DTLS Cipher | `TLS_AES_128_GCM_SHA256` | `TLS_AES_128_GCM_SHA256` |
| TLS Key Exchange Group | `n/a` | `n/a` |
| SRTP Cipher | `SRTP_AES128_CM_HMAC_SHA1_80` | `SRTP_AES128_CM_HMAC_SHA1_80` |
| Candidate Types | host | host |

## 2. Call Setup Latency (20 consecutive calls)

| Metric | Stock Chrome | Chrome + rtci-chrome-ext | Delta |
| --- | --- | --- | --- |
| Min (ms) | 11 | 58.6 | +432.7% (slower/higher) |
| p50 (ms) | 12 | 61.4 | +411.7% (slower/higher) |
| p95 (ms) | 12.9 | 62.6 | +385.3% (slower/higher) |
| p99 (ms) | 12.9 | 62.9 | +387.6% (slower/higher) |
| Mean (ms) | 11.965 | 61.18 | +411.3% (slower/higher) |
| Failures | 0 | 0 | - |

## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)

| Concurrent PCs | Stock Chrome OS RSS (MiB) | Chrome + rtci-chrome-ext Chrome RSS (MiB) | `rtci-chrome-bridge` RSS (MiB) | Combined RTCI RSS (MiB) | Total RSS Delta | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 934.69 | 1182.53 | 18.91 | 1201.44 | +28.5% (slower/higher) | 1.3 | 3.87 |
| 1 | 930.55 | 1178.31 | 18.91 | 1197.22 | +28.7% (slower/higher) | 1.3 | 3.92 |
| 10 | 936.44 | 1179.28 | 19.58 | 1198.86 | +28.0% (slower/higher) | 1.32 | 4.28 |
| 25 | 946.84 | 1181.67 | 21.77 | 1203.44 | +27.1% (slower/higher) | 1.34 | 4.26 |
| 50 | 1206.86 | 1183.13 | 25.44 | 1208.56 | +0.1% (parity) | 1.36 | 5.24 |

- **Net RSS Growth (0 → 50 PCs)**: Stock = **+272.17 MiB** (5.44 MiB/PC); Chrome+ext Combined = **+7.12 MiB** (0.14 MiB/PC), of which native `rtci-chrome-bridge` itself grew **+6.53 MiB** (0.13 MiB/PC).

## 4. DataChannel Throughput (10 MiB) & Tail Latency (500 pings)

| Metric | Stock Chrome | Chrome + rtci-chrome-ext | Delta |
| --- | --- | --- | --- |
| Bulk Throughput (Mbps) | 399.84 | 484.33 | +21.1% (faster/better) |
| Bulk Elapsed (ms) | 209.8 | 173.2 | -17.4% (faster/better) |
| Ping-Pong p50 (ms) | 0.1 | 0.3 | +200.0% (slower/higher) |
| Ping-Pong p95 (ms) | 0.2 | 0.5 | +150.0% (slower/higher) |
| Ping-Pong p99 (ms) | 0.3 | 0.6 | +100.0% (slower/higher) |

## 5. Multi-Stream Video Pipeline

| Streams | Stock Chrome Encode FPS | Chrome + rtci-chrome-ext Encode FPS | Stock Chrome Decode FPS | Chrome + rtci-chrome-ext Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 15 | 22 | 15 | 24.85 | 0 | 0.167 | 0 | 0 |
| 4 | 29.5 | 28.75 | 29.5 | 29.02 | 0 | 0.128 | 0 | 0 |
| 8 | 29.63 | 28.25 | 29.5 | 28.9 | 0 | 0.204 | 0 | 0 |

# Head-to-Head Benchmark: `chromium-rtci` vs Stock Chromium

- **Generated**: 2026-12-18T17:58:59.029Z
- **Host**: darwin / aarch64
- **Browser Mode**: headed
- **Stock**: Stock Chromium 162 (libwebrtc) (`/Volumes/Workbench/chromium/builds/ContentShell-Stock.app/Contents/MacOS/Content Shell`)
- **RTCI**: chromium-rtci 162 (Phase 3: rtci + P2PSocketManager + Opus/VP8, libwebrtc stripped) (`/Volumes/Workbench/chromium/builds/ContentShell-Rtci.app/Contents/MacOS/Content Shell`)

> **Architecture Note (Native Zero-IPC Phase 3 — Sandboxed `P2PSocketManager`, Opus/VP8, `libwebrtc` Engine Stripped):**
> Both binaries are built from the exact same Chromium 162 source tree (`is_debug = false`, `dcheck_always_on = false`),
> differing only by the GN flag `use_rtci_webrtc = false` (stock `libwebrtc`) vs `use_rtci_webrtc = true` (native in-process
> ThinLTO Rust `librtci_chromium_bridge.a` wired directly into Blink's `PeerConnectionDependencyFactory`).
> All 5 suites exercise the real zero-IPC Rust `rtci` engine end-to-end under Chromium's real macOS Seatbelt sandbox:
> ICE (`with_one_per_family(true)`) + DTLS 1.3 (`FEFC`) + Post-Quantum `X25519MLKEM768` (`4588`) + SCTP DataChannels +
> real Blink Opus audio & VP8 video encode/decode pipelines over SRTP, with all UDP/DNS traffic brokered through
> `network::mojom::P2PSocketManager` Mojo IPC. `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates
> `CreateRtciPeerConnectionFactory()` instead of `webrtc::EnableMedia` + `webrtc::CreateModularPeerConnectionFactory`, so
> `ld64.lld -Wl,-dead_strip` removes C++ `libwebrtc`'s PeerConnectionFactory, `DcSctpTransport`, `WebRtcVoiceEngine`,
> `WebRtcVideoEngine`, and `RtcEventLogFactory` from `Content Shell Framework` (-8.26 MiB vs Phase 2; remaining delta vs
> Stock is `aws-lc-rs`/Rust stdlib bundled alongside Chromium's BoringSSL).

## 1. Engine Fingerprint & Binary Size

| Metric | Stock Chromium | chromium-rtci |
| --- | --- | --- |
| Framework Binary Size | 299.76 MiB | 316.38 MiB (+5.5% (slower/higher)) |
| Extension / Native Marker | `stock libwebrtc` | `native chromium-rtci (use_rtci_webrtc=true)` |
| DTLS Version | `FEFC` | `FEFC` |
| DTLS Cipher | `TLS_AES_128_GCM_SHA256` | `TLS_AES_128_GCM_SHA256` |
| TLS Key Exchange Group | `4588` | `4588` |
| SRTP Cipher | `SRTP_AES128_CM_HMAC_SHA1_80` | `SRTP_AES128_CM_HMAC_SHA1_80` |
| Candidate Types | host | host |

## 2. Call Setup Latency (20 consecutive calls)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Min (ms) | 8.3 | 4.6 | -44.6% (faster/better) |
| p50 (ms) | 13.9 | 5.1 | -63.3% (faster/better) |
| p95 (ms) | 31.5 | 6.7 | -78.7% (faster/better) |
| p99 (ms) | 47.8 | 7.4 | -84.5% (faster/better) |
| Mean (ms) | 16.765 | 5.415 | -67.7% (faster/better) |
| Failures | 0 | 0 | - |

## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)

| Concurrent PCs | Stock Chromium OS RSS (MiB) | chromium-rtci OS RSS (MiB) | RSS Delta | Stock Create (ms) | RTCI Create (ms) | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 873.31 | 898.05 | +2.8% (slower/higher) | - | - | 0.97 | 1 |
| 1 | 869.23 | 898.11 | +3.3% (slower/higher) | 2.3 | 0.8 | 0.97 | 1 |
| 10 | 870.55 | 895.89 | +2.9% (slower/higher) | 12.1 | 5.3 | 0.99 | 1.02 |
| 25 | 872.81 | 898.8 | +3.0% (slower/higher) | 16.4 | 8.6 | 1.01 | 1.04 |
| 50 | 876.59 | 903.34 | +3.1% (slower/higher) | 29.6 | 16.7 | 1.03 | 1.06 |

- **Net OS RSS Growth (0 → 50 PCs)**: Stock = **+3.28 MiB** (0.066 MiB/PC); chromium-rtci = **+5.29 MiB** (0.106 MiB/PC).

## 4. DataChannel Throughput (10 MiB) & Tail Latency (500 pings)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Bulk Throughput (Mbps) | 254.28 | 496.07 | +95.1% (faster/better) |
| Bulk Elapsed (ms) | 329.9 | 169.1 | -48.7% (faster/better) |
| Ping-Pong Mean (ms) | 0.143 | 0.155 | +8.4% (slower/higher) |
| Ping-Pong p50 (ms) | 0.1 | 0.2 | +100.0% (slower/higher) |
| Ping-Pong p95 (ms) | 0.2 | 0.2 | 0.0% (parity) |
| Ping-Pong p99 (ms) | 0.3 | 0.3 | 0.0% (parity) |
| Ping-Pong Max (ms) | 2 | 1.5 | -25.0% (faster/better) |

## 5. Multi-Stream Video Pipeline

| Streams | Stock Chromium Encode FPS | chromium-rtci Encode FPS | Stock Chromium Decode FPS | chromium-rtci Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 22 | 23 | 23 | 23 | 0 | 0.311 | 0 | 0 |
| 4 | 30.5 | 30 | 30 | 30 | 0.5 | 0.264 | 0 | 0 |
| 8 | 29.75 | 29.5 | 29.88 | 29.38 | 0.125 | 0.207 | 0 | 0 |

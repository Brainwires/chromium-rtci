# Head-to-Head Benchmark: `chromium-rtci` vs Stock Chromium

- **Generated**: 2026-12-18T18:24:02.070Z
- **Host**: darwin / aarch64
- **Browser Mode**: headed
- **Stock**: Stock Chromium 162 (libwebrtc) (`/Volumes/Workbench/chromium/builds/ContentShell-Stock.app/Contents/MacOS/Content Shell`)
- **RTCI**: chromium-rtci 162 (Phase 4: rtci + P2PSocketManager + Opus/VP8/VP9/AV1, libwebrtc stripped) (`/Volumes/Workbench/chromium/builds/ContentShell-Rtci.app/Contents/MacOS/Content Shell`)

> **Architecture Note (Native Zero-IPC Phase 4 — Sandboxed `P2PSocketManager`, Opus + VP8/VP9/AV1/H.264, `libwebrtc` Stripped, Fat-LTO `N_PEXT`):**
> Both binaries are built from the exact same Chromium 162 source tree (`is_debug = false`, `dcheck_always_on = false`),
> differing only by the GN flag `use_rtci_webrtc = false` (stock `libwebrtc`) vs `use_rtci_webrtc = true` (native in-process
> Fat-LTO `opt-level=3` / `panic="abort"` / `N_PEXT`-hidden Rust `librtci_chromium_bridge.a` wired directly into Blink's
> `PeerConnectionDependencyFactory`, with zero `ring`/`rtci-ring` duplication).
> All 5 suites exercise the real zero-IPC Rust `rtci` engine end-to-end under Chromium's real macOS Seatbelt sandbox:
> ICE (single default-route Mojo `P2PSocket` + 4 KiB double-buffered `RecvSlab`) + DTLS 1.3 (`FEFC`) + Post-Quantum `X25519MLKEM768` (`4588`) +
> cached factory ECDSA P-256 cert + SCTP DataChannels + real Blink Opus audio & VP8/VP9/AV1/H.264 video encode/decode pipelines.
> `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates `CreateRtciPeerConnectionFactory()` instead of
> `webrtc::EnableMedia` + `webrtc::CreateModularPeerConnectionFactory`, so `ld64.lld -Wl,-dead_strip` removes C++ `libwebrtc`'s
> PeerConnectionFactory, `DcSctpTransport`, `WebRtcVoiceEngine`, `WebRtcVideoEngine`, and `RtcEventLogFactory`
> (`-17.6 MiB` vs Phase 2; `LC_DYLD_EXPORTS_TRIE` smaller than Stock).

## 1. Engine Fingerprint & Binary Size

| Metric | Stock Chromium | chromium-rtci |
| --- | --- | --- |
| Framework Binary Size | 299.76 MiB | 306.87 MiB (+2.4% (slower/higher)) |
| Extension / Native Marker | `stock libwebrtc` | `native chromium-rtci (use_rtci_webrtc=true)` |
| DTLS Version | `FEFC` | `FEFC` |
| DTLS Cipher | `TLS_AES_128_GCM_SHA256` | `TLS_AES_128_GCM_SHA256` |
| TLS Key Exchange Group | `4588` | `4588` |
| SRTP Cipher | `SRTP_AES128_CM_HMAC_SHA1_80` | `SRTP_AES128_CM_HMAC_SHA1_80` |
| Candidate Types | host | host |

## 2. Call Setup Latency (20 consecutive calls)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Min (ms) | 7 | 3.2 | -54.3% (faster/better) |
| p50 (ms) | 7.9 | 3.5 | -55.7% (faster/better) |
| p95 (ms) | 8.5 | 4.8 | -43.5% (faster/better) |
| p99 (ms) | 11.8 | 5.9 | -50.0% (faster/better) |
| Mean (ms) | 8.025 | 3.79 | -52.8% (faster/better) |
| Failures | 0 | 0 | - |

## 3. Per-PeerConnection Memory Scaling (Real OS RSS + JS Heap)

| Concurrent PCs | Stock Chromium OS RSS (MiB) | chromium-rtci OS RSS (MiB) | RSS Delta | Stock Create (ms) | RTCI Create (ms) | Stock JS Heap (MiB) | RTCI JS Heap (MiB) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 873.61 | 886.33 | +1.5% (slower/higher) | - | - | 0.97 | 0.95 |
| 1 | 873.66 | 886.48 | +1.5% (slower/higher) | 1.8 | 1.1 | 0.97 | 0.96 |
| 10 | 870.81 | 883.53 | +1.5% (slower/higher) | 12.3 | 6 | 0.99 | 0.98 |
| 25 | 873.11 | 885.7 | +1.4% (slower/higher) | 18 | 8.3 | 1.01 | 0.99 |
| 50 | 876.95 | 888.89 | +1.4% (slower/higher) | 27 | 9.9 | 1.03 | 1.02 |

- **Net OS RSS Growth (0 → 50 PCs)**: Stock = **+3.34 MiB** (0.067 MiB/PC); chromium-rtci = **+2.56 MiB** (0.051 MiB/PC).

## 4. DataChannel Throughput (10 MiB) & Tail Latency (500 pings)

| Metric | Stock Chromium | chromium-rtci | Delta |
| --- | --- | --- | --- |
| Bulk Throughput (Mbps) | 265.21 | 513.69 | +93.7% (faster/better) |
| Bulk Elapsed (ms) | 316.3 | 163.3 | -48.4% (faster/better) |
| Ping-Pong Mean (ms) | 0.139 | 0.147 | +5.8% (slower/higher) |
| Ping-Pong p50 (ms) | 0.1 | 0.1 | 0.0% (parity) |
| Ping-Pong p95 (ms) | 0.2 | 0.2 | 0.0% (parity) |
| Ping-Pong p99 (ms) | 0.3 | 0.3 | 0.0% (parity) |
| Ping-Pong Max (ms) | 2.1 | 0.8 | -61.9% (faster/better) |

## 5. Multi-Stream Video Pipeline

| Streams | Stock Chromium Encode FPS | chromium-rtci Encode FPS | Stock Chromium Decode FPS | chromium-rtci Decode FPS | Stock Jitter (ms) | RTCI Jitter (ms) | Stock Lost | RTCI Lost |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 28 | 21 | 28 | 21 | 0 | 0.378 | 0 | 0 |
| 4 | 30.5 | 30 | 30.25 | 30 | 0 | 0.339 | 0 | 0 |
| 8 | 30.25 | 29.38 | 30 | 29.38 | 0 | 0.249 | 0 | 0 |

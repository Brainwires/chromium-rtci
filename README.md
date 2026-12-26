# `chromium-rtci`

A **Brave-style Chromium patch-overlay**, Rust `staticlib` C11/C++20 bridge (`rtci-chromium-bridge`), and runnable apples-to-apples **`chromium-rtci` vs stock Chromium** WebRTC benchmark suite.

`chromium-rtci` replaces Chromium's bundled C++ `libwebrtc` transport & signaling stack behind `#if BUILDFLAG(USE_RTCI_WEBRTC)` with [**`rtci`**](https://github.com/rtci-dev/rtci) (`v1.5.1`) — a pure Rust, memory-safe, sans-I/O WebRTC engine featuring **DTLS 1.3 (RFC 9147)**, **post-quantum hybrid key exchange (`X25519MLKEM768` / `SecP384r1MLKEM1024`, RFC 10024)**, 193 formally verified Lean 4 theorems, 184 fuzz targets, core typestate hardening, `aws-lc-rs` cryptography, and `BehaviourProfile::Chrome`.

---

## Repository Layout

```text
chromium-rtci/
├── rtci-chromium-bridge/             # Rust staticlib + C11 header + C++20 Chromium adapter
│   ├── Cargo.toml                    # crate-type = ["staticlib", "rlib"] (rtci + aws-lc-rs + rtci-stream-driver)
│   ├── src/lib.rs                    # Zero-panic (catch_unwind) extern "C" ABI on a shared Tokio runtime
│   ├── include/rtci_chromium_bridge.h# Exact C11/C++20 FFI header
│   ├── cpp/rtci_peer_connection.{h,cc} # Chromium-style C++20 adapter (#if BUILDFLAG(USE_RTCI_WEBRTC))
│   └── tests/c_abi_loopback.rs       # End-to-end C ABI loopback test (DTLS 1.3 + PQ + DataChannel + stats)
├── gn/third_party/rtci/              # Drop-in Chromium GN targets (`use_rtci_webrtc = true`)
│   ├── BUILD.gn                      # buildflag_header + staticlib linkage + rtci_peer_connection source_set
│   └── build_cargo_bridge.py         # Optional GN action to build the Rust staticlib automatically
├── patches/                          # Brave-style minimal Chromium patch overlay
│   └── README.md                     # Patch series map & overlay instructions
├── docs/
│   └── chromium-seam.md              # Blink seam + Chromium renderer P2PSocketManager sandbox broker design
├── scripts/
│   └── bootstrap-chromium.sh         # Fetch Chromium, overlay //third_party/rtci, build out/Stock & out/Rtci
└── bench/                            # Runnable apples-to-apples browser benchmark suite
    ├── suite.html                    # 5 live WebRTC benchmarks (runnable interactively or via CDP)
    ├── run-bench.ts                  # Deno CDP harness (real OS RSS, binary sizes, Markdown + JSON reports)
    └── results/                      # Generated head-to-head benchmark reports
```

---

## 1. Building & Testing `rtci-chromium-bridge`

```bash
cd rtci-chromium-bridge

# Run end-to-end C ABI loopback test (DTLS 1.3 + X25519MLKEM768 + DataChannel + W3C stats)
CARGO_BUILD_JOBS=1 cargo test

# Lint with clippy
CARGO_BUILD_JOBS=1 cargo clippy --all-targets -- -D warnings

# Build release staticlib (`target/release/librtci_chromium_bridge.a`)
CARGO_BUILD_JOBS=1 cargo build --release --lib

# Verify C11 & C++20 header + adapter syntax cleanly
cc  -std=c11   -Wall -Wextra -Werror -fsyntax-only -x c   include/rtci_chromium_bridge.h
c++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only -x c++ include/rtci_chromium_bridge.h
c++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only -Iinclude -Icpp -DRTCI_STANDALONE_BUILD cpp/rtci_peer_connection.cc
```

---

## 2. Building Branded `Chromium RTCI` or Stock vs `chromium-rtci` Side-by-Side

Because every Chromium patch is gated behind `#if BUILDFLAG(USE_RTCI_WEBRTC)`, a single shallow Chromium checkout can either cut a full branded **`Chromium RTCI.app`** installer or build Stock (`out/Stock`) and `chromium-rtci` (`out/Rtci`) side-by-side:

```bash
# Reproduce the exact branded Chromium RTCI.app (H.264/AAC codecs, macOS icon kit,
# built-in interactive chrome://whats-new, plus signed .dmg & /Applications install):
./scripts/bootstrap-chromium.sh \
  --rtci-only --chrome-only --proprietary-codecs --dmg --install --jobs 6

# Optionally add Developer ID signing on macOS:
#   --sign-id "Developer ID Application: Your Name (TEAMID)"

# Or build lightweight `content_shell` binaries side-by-side (Stock vs Rtci) for benchmarking:
./scripts/bootstrap-chromium.sh --content-shell-only --no-branding --jobs 6
```

See [`docs/chromium-seam.md`](docs/chromium-seam.md) for the exact Blink integration seam (`PeerConnectionDependencyFactory`, `RTCPeerConnectionHandler`) and how Chromium's renderer sandbox brokers UDP/TCP sockets through `network::mojom::P2PSocketManager` into `rtci_stream_driver::runtime::Runtime`.

---

## 3. Running the Head-to-Head Benchmark Suite

[`bench/run-bench.ts`](bench/run-bench.ts) drives two Chromium binaries side-by-side over Chrome DevTools Protocol (CDP), serves [`bench/suite.html`](bench/suite.html) locally, measures **real OS RSS (`ps -axo pid=,ppid=,rss=,comm=`)** across the entire browser + renderer + network/utility process tree at `0 → 1 → 10 → 25 → 50` concurrent `RTCPeerConnection` instances, compares binary sizes, and writes Markdown + JSON reports to `bench/results/`.

### Included Benchmarks
1. **Call Setup Latency**: 20 consecutive offer/answer → ICE → DTLS → first DataChannel ping roundtrip (min / mean / p50 / p95 / p99 / max ms)
2. **Per-PeerConnection Memory Scaling**: `0 → 1 → 10 → 25 → 50` concurrent PCs with real OS RSS + V8 JS heap sampling
3. **DataChannel Throughput & Tail Latency**: 10 MiB ordered 16 KiB chunks (Mbps) + 500× 64 B ping-pong RTTs (p50 / p95 / p99 ms)
4. **Multi-Stream Video Pipeline**: 1 / 4 / 8 concurrent animated canvas `captureStream(30)` streams measuring encode/decode FPS, jitter, packet loss, and DTLS stats
5. **Engine Fingerprint**: `getStats()` DTLS version/cipher, `tlsGroup` (e.g. `X25519MLKEM768`), SRTP cipher, candidate types, and extension/engine markers

### Run via Deno

```bash
# Compare side-by-side Chromium builds (`out/Stock` vs `out/Rtci`):
deno run -A bench/run-bench.ts \
  --stock chromium/src/out/Stock/content_shell \
  --rtci  chromium/src/out/Rtci/content_shell

# Or compare Stock Chrome vs Chrome + `rtci-chrome-ext` (auto-launching `rtci-chrome-bridge`):
deno run -A bench/run-bench.ts \
  --stock "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
  --rtci-extension ../rtci-chrome-ext/extension \
  --rtci-bridge-bin ../rtci-chrome-ext/native-host/target/release/rtci-chrome-bridge \
  --rtci-bridge-ws ws://127.0.0.1:9477/ws \
  --rtci-bridge-token bench-token \
  --out-name preview-chrome-vs-rtci-ext

# Type-check the runner:
deno check bench/run-bench.ts
```

Reports are written to `bench/results/latest.md`, `bench/results/latest.json`, and timestamped snapshots.

---

## 4. Measured Head-to-Head Results (Chromium 162, macOS aarch64, Sandboxed `--sandbox`)

Both binaries are compiled from the exact same Chromium `162.0.8225.0` release source tree (`is_debug = false`, `dcheck_always_on = false`), differing only by the GN flag `use_rtci_webrtc = false` (`ContentShell-Stock.app`) vs `use_rtci_webrtc = true` (`ContentShell-Rtci.app`, linking Fat-LTO `opt-level=3` / `panic="abort"` / `N_PEXT`-hidden `librtci_chromium_bridge.a` directly in-process inside Blink's `PeerConnectionDependencyFactory`, with zero `ring`/`rtci-ring` duplication).

Both runs execute with **Chromium's real macOS Seatbelt renderer sandbox enabled (`--sandbox`)**:
- All UDP sockets (single primary default-route Mojo `P2PSocket` + 4 KiB double-buffered `RecvSlab`), interface enumeration, and DNS resolution route through Chromium's **`network::mojom::P2PSocketManager` Mojo IPC** (`IpcPacketSocketFactory` + `IpcNetworkManager` → `ChromiumP2pRuntime`), with a cached factory-level ECDSA P-256 `RTCCertificate`.
- Live **Opus audio** (`CreateWebrtcAudioEncoderFactory` / `CreateWebrtcAudioDecoderFactory`) and multi-codec **VP8 (RFC 7741)**, **VP9 (RFC 9628)**, **AV1 (RTP OBU Aggregation Header, `libaom` → `dav1d`)**, and **H.264 (RFC 6184 Single NAL / STAP-A / FU-A)** video pipelines run end-to-end over `rtci` SRTP (verified simultaneously with `pc2.ontrack` firing for `["audio", "video"]`: VP8 `45/45`, VP9 `39/39`, AV1 `44/44` frames, plus Opus audio at 0% loss).
- `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates `CreateRtciPeerConnectionFactory()` instead of `webrtc::EnableMedia` + `webrtc::CreateModularPeerConnectionFactory`, so `ld64.lld -Wl,-dead_strip` removes C++ `libwebrtc`'s PeerConnectionFactory (`2 → 0`), `DcSctpTransport` (`71 → 0`), `WebRtcVoiceEngine` (`30 → 0`), `WebRtcVideoEngine` (`19 → 0`), and `RtcEventLogFactory` (`4 → 0`) from `Content Shell Framework` (**-17.77 MiB** vs Phase 2; `LC_DYLD_EXPORTS_TRIE` `90,752 B` — smaller than Stock's `91,128 B`!).

Full report: [`bench/results/native-chromium162-stock-vs-rtci.md`](bench/results/native-chromium162-stock-vs-rtci.md) ([JSON](bench/results/native-chromium162-stock-vs-rtci.json)).

| Benchmark (DTLS 1.3 `FEFC` + PQ `X25519MLKEM768` `4588`, Sandboxed `P2PSocketManager`) | Stock Chromium 162 (`libwebrtc`) | `chromium-rtci 162` (Phase 4) | Delta |
| --- | ---: | ---: | --- |
| **Call Setup Latency — Min** (20 calls) | 7.0 ms | **3.2 ms** | **-54.3% (2.19× faster)** |
| **Call Setup Latency — p50** (20 calls) | 7.9 ms | **3.5 ms** | **-55.7% (2.26× faster)** |
| **Call Setup Latency — p95** (20 calls) | 8.5 ms | **4.8 ms** | **-43.5% (1.77× faster)** |
| **Call Setup Latency — p99** (20 calls) | 11.8 ms | **5.9 ms** | **-50.0% (2.00× faster tail)** |
| **Call Setup Latency — Mean** (20 calls) | 8.03 ms | **3.79 ms** | **-52.8% (2.12× faster)** |
| **DataChannel Bulk Throughput** (10 MiB, 16 KiB chunks) | 265.21 Mbps | **513.69 Mbps** | **+93.7% (1.94× faster)** |
| **DataChannel Bulk Elapsed** (10 MiB) | 316.3 ms | **163.3 ms** | **-48.4%** |
| **DataChannel Ping-Pong p50 / p95 / p99** (500× 64 B) | 0.1 / 0.2 / 0.3 ms | **0.1 / 0.2 / 0.3 ms** | **Exact parity** |
| **DataChannel Ping-Pong Max RTT** (500× 64 B) | 2.1 ms | **0.8 ms** | **-61.9% (2.63× tighter tail)** |
| **Live VP8 Video — 4 streams × 4s** (Encode / Decode / Lost) | 30.5 / 30.25 fps (0 lost) | **30.0 / 30.0 fps (0 lost)** | **Full 30fps parity (0 lost)** |
| **Live VP8 Video — 8 streams × 4s** (Encode / Decode / Lost) | 30.25 / 30.0 fps (0 lost) | **29.38 / 29.38 fps (0 lost)** | **Full 8-stream 30fps parity (0 lost)** |
| **50-PC Creation Batch** (25 → 50 tier) | 27.0 ms | **9.9 ms** | **-63.3% (2.73× faster)** |
| **Net OS RSS Growth** (0 → 50 PCs, sandboxed) | +3.34 MiB (0.067 MiB/PC) | **+2.56 MiB (0.051 MiB/PC)** | **-23.4% LESS RAM than Stock (-91.8% vs Phase 2)** |
| **Framework Binary Size** *(`libwebrtc` stripped + Fat-LTO `N_PEXT`)* | 299.76 MiB | **306.87 MiB** | **-17.77 MiB vs Phase 2** *(+2.4% vs Stock)* |

> **Phase 5 + `rtci v1.5.1` Shipped:** Live RTCP PLI/FIR keyframe recovery, GCC/TWCC/REMB target-bitrate adaptation (`encoder->SetRates`), `RTCRtpSender::setParameters()` async `maxBitrate` enforcement, `RTCRtpTransceiver::setDirection()` propagation, pinned to **`rtci v1.5.1`** (193 Lean 4 theorems, 184 fuzz targets, core typestate hardening, zero duplicate `rtci-ring`), native **WebRTC IP handling policy** setting in `chrome://settings/privacy` (with `disable_non_proxied_udp` relay-only & `default_public_interface_only` LAN filtering), clean standalone `chrome://settings/help` status, and a draft Brave integration RFC in [`docs/brave-rfc.md`](docs/brave-rfc.md).
>
> **Next Steps:** Wire Chromium's existing BoringSSL into `rtci-crypto` (eliminating `aws-lc-sys` so `Content Shell Framework` drops *below* Stock's `299.76 MiB`), expand SFU simulcast/RTX matrix (e.g. Brave Talk / Jitsi), and track upstream Chromium Gerrit CLs (e.g., [`patches/upstream-blink-remote-audio-source-null-check.patch`](patches/upstream-blink-remote-audio-source-null-check.patch)).

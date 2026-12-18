# `chromium-rtci`

A **Brave-style Chromium patch-overlay**, Rust `staticlib` C11/C++20 bridge (`rtci-chromium-bridge`), and runnable apples-to-apples **`chromium-rtci` vs stock Chromium** WebRTC benchmark suite.

`chromium-rtci` replaces Chromium's bundled C++ `libwebrtc` transport & signaling stack behind `#if BUILDFLAG(USE_RTCI_WEBRTC)` with [**`rtci`**](https://github.com/Brainwires/rtci) — a pure Rust, memory-safe, sans-I/O WebRTC engine featuring **DTLS 1.3 (RFC 9147)**, **post-quantum hybrid key exchange (`X25519MLKEM768` / `SecP384r1MLKEM1024`, RFC 10024)**, `aws-lc-rs` cryptography, and `BehaviourProfile::Chrome`.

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

## 2. Building Stock Chromium vs `chromium-rtci` Side-by-Side

Because every Chromium patch is gated behind `#if BUILDFLAG(USE_RTCI_WEBRTC)`, a single shallow Chromium checkout builds both stock Chromium (`out/Stock`) and `chromium-rtci` (`out/Rtci`):

```bash
# Requires depot_tools (`fetch`, `gclient`, `gn`, `autoninja`) and Rust >= 1.89
./scripts/bootstrap-chromium.sh --jobs 8

# Or build lightweight `content_shell` binaries only for rapid benchmarking:
./scripts/bootstrap-chromium.sh --content-shell-only --jobs 8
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

Both binaries are compiled from the exact same Chromium `162.0.8225.0` release source tree (`is_debug = false`, `dcheck_always_on = false`), differing only by the GN flag `use_rtci_webrtc = false` (`ContentShell-Stock.app`) vs `use_rtci_webrtc = true` (`ContentShell-Rtci.app`, linking ThinLTO `librtci_chromium_bridge.a` directly in-process inside Blink's `PeerConnectionDependencyFactory`).

Both runs execute with **Chromium's real macOS Seatbelt renderer sandbox enabled (`--sandbox`)**:
- All UDP sockets, interface enumeration (`with_one_per_family(true)`), and DNS resolution route through Chromium's **`network::mojom::P2PSocketManager` Mojo IPC** (`IpcPacketSocketFactory` + `IpcNetworkManager` → `ChromiumP2pRuntime`).
- Live **Opus audio** (`CreateWebrtcAudioEncoderFactory` / `CreateWebrtcAudioDecoderFactory`) and **VP8 video** (`CreateWebrtcVideoEncoderFactory` / `CreateWebrtcVideoDecoderFactory`) encode/decode pipelines run end-to-end over `rtci` SRTP (verified simultaneously on one sandboxed `RTCPeerConnection` with `pc2.ontrack` firing for both `["audio", "video"]`, 98/98 Opus packets, 387/387 VP8 packets / 58/58 frames, and DataChannel delivery at 0% loss).
- `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates `CreateRtciPeerConnectionFactory()` instead of `webrtc::EnableMedia` + `webrtc::CreateModularPeerConnectionFactory`, so `ld64.lld -Wl,-dead_strip` removes C++ `libwebrtc`'s PeerConnectionFactory (`2 → 0`), `DcSctpTransport` (`71 → 0`), `WebRtcVoiceEngine` (`30 → 0`), `WebRtcVideoEngine` (`19 → 0`), and `RtcEventLogFactory` (`4 → 0`) from `Content Shell Framework` (**-8.26 MiB** vs Phase 2).

Full report: [`bench/results/native-chromium162-stock-vs-rtci.md`](bench/results/native-chromium162-stock-vs-rtci.md) ([JSON](bench/results/native-chromium162-stock-vs-rtci.json)).

| Benchmark (DTLS 1.3 `FEFC` + PQ `X25519MLKEM768` `4588`, Sandboxed `P2PSocketManager`) | Stock Chromium 162 (`libwebrtc`) | `chromium-rtci 162` (Phase 3) | Delta |
| --- | ---: | ---: | --- |
| **Call Setup Latency — Min** (20 calls) | 8.3 ms | **4.6 ms** | **-44.6% (1.80× faster)** |
| **Call Setup Latency — p50** (20 calls) | 13.9 ms | **5.1 ms** | **-63.3% (2.73× faster)** |
| **Call Setup Latency — p95** (20 calls) | 31.5 ms | **6.7 ms** | **-78.7% (4.70× faster)** |
| **Call Setup Latency — p99** (20 calls) | 47.8 ms | **7.4 ms** | **-84.5% (6.46× faster tail)** |
| **Call Setup Latency — Mean** (20 calls) | 16.77 ms | **5.42 ms** | **-67.7% (3.10× faster)** |
| **DataChannel Bulk Throughput** (10 MiB, 16 KiB chunks) | 254.28 Mbps | **496.07 Mbps** | **+95.1% (1.95× faster)** |
| **DataChannel Bulk Elapsed** (10 MiB) | 329.9 ms | **169.1 ms** | **-48.7%** |
| **DataChannel Ping-Pong Max RTT** (500× 64 B) | 2.0 ms | **1.5 ms** | **-25.0% (p95/p99 0.2/0.3 ms parity)** |
| **Live VP8 Video — 1 stream × 4s** (Encode / Decode / Lost) | 22 / 23 fps (0 lost) | **23 / 23 fps (0 lost)** | **+4.5% encode FPS** |
| **Live VP8 Video — 4 streams × 4s** (Encode / Decode / Lost) | 30.5 / 30.0 fps (0 lost) | **30.0 / 30.0 fps (0 lost)** | **-47.2% jitter (0.264 vs 0.500 ms)** |
| **Live VP8 Video — 8 streams × 4s** (Encode / Decode / Lost) | 29.75 / 29.88 fps (0 lost) | **29.5 / 29.38 fps (0 lost)** | **Full 8-stream 30fps parity (0 lost)** |
| **50-PC Creation Batch** (25 → 50 tier) | 29.6 ms | **16.7 ms** | **-43.6% (1.77× faster)** |
| **Net OS RSS Growth** (0 → 50 PCs, `with_one_per_family(true)`) | +3.28 MiB (0.066 MiB/PC) | **+5.29 MiB (0.106 MiB/PC)** | **-83.0% vs Phase 2 (+31.11 MiB)** |
| **Framework Binary Size** *(`libwebrtc` engine stripped + ThinLTO)* | 299.76 MiB | **316.38 MiB** | **-8.26 MiB vs Phase 2** *(+5.5% vs Stock)* |

> **Phase 4 Roadmap:** Defer per-PC socket/ICE initialization lazily until `setLocalDescription()` to beat Stock's idle `0.066 MiB/PC` RSS growth, wire Chromium's existing BoringSSL into `rtci`'s crypto backend (eliminating duplicate `aws-lc-rs`/`ring` staticlib weight to push `Content Shell Framework` *below* Stock's `299.76 MiB`), and add H.264/VP9/AV1 RTP packetizers alongside VP8 + Opus.

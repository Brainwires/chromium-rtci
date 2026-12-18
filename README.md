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

## 4. Measured Head-to-Head Results (Chromium 162, macOS aarch64)

Both binaries are compiled from the exact same Chromium `162.0.8225.0` source tree (`is_debug = false`, `dcheck_always_on = false`), differing only by the GN flag `use_rtci_webrtc = false` (`ContentShell-Stock.app`) vs `use_rtci_webrtc = true` (`ContentShell-Rtci.app`, linking `librtci_chromium_bridge.a` directly in-process inside Blink's `PeerConnectionDependencyFactory::CreatePeerConnection`).

Full report: [`bench/results/native-chromium162-stock-vs-rtci.md`](bench/results/native-chromium162-stock-vs-rtci.md) ([JSON](bench/results/native-chromium162-stock-vs-rtci.json)).

| Benchmark (DTLS 1.3 `FEFC` + PQ `X25519MLKEM768` `4588`) | Stock Chromium 162 (`libwebrtc`) | `chromium-rtci 162` (native `rtci`) | Delta |
| --- | ---: | ---: | --- |
| **Call Setup Latency — p50** (20 calls) | 10.7 ms | **5.2 ms** | **-51.4% (2.06× faster)** |
| **Call Setup Latency — p99** (20 calls) | 55.8 ms | **6.4 ms** | **-88.5% (8.7× faster)** |
| **Call Setup Latency — Mean** (20 calls) | 16.77 ms | **5.24 ms** | **-68.7% (3.20× faster)** |
| **DataChannel Bulk Throughput** (10 MiB, 16 KiB chunks) | 253.59 Mbps | **1,018.03 Mbps** | **+301.4% (4.01× faster)** |
| **DataChannel Bulk Elapsed** (10 MiB) | 330.8 ms | **82.4 ms** | **-75.1%** |
| **DataChannel Ping-Pong Mean RTT** (500× 64 B) | 0.141 ms | **0.087 ms** | **-38.3%** |
| **DataChannel Ping-Pong Max RTT** (500× 64 B) | 1.4 ms | **0.2 ms** | **-85.7% (7× lower tail)** |
| **Net OS RSS Growth** (0 → 50 PCs) | +3.42 MiB (0.068 MiB/PC) | **+3.14 MiB** (0.063 MiB/PC) | **-8.2%** |
| **50-PC Creation Batch** (25 → 50 tier) | 29.6 ms | **17.8 ms** | **-39.9% faster** |
| **Framework Binary Size** *(Phase 1 — both stacks linked)* | 299.76 MiB | 321.29 MiB | +7.2% *(until `libwebrtc` stripped in Phase 2)* |

> **Phase 1 Scope Note:** Suites 1–4 exercise the full zero-IPC native Rust `rtci` stack end-to-end inside Blink (ICE, DTLS 1.3, `X25519MLKEM768`, SCTP DataChannels, W3C `getStats()`). Phase 2 will wire Blink video/audio track encode/decode frames into `rtci_cr_pc_write_rtp` (Suite 5) and route sockets through `network::mojom::P2PSocketManager` before stripping `libwebrtc` from the GN graph.

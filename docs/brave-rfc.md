# RFC: Experimental Pure-Rust WebRTC Engine (`rtci`) Behind an Opt-In GN Flag in `brave-core`

> **Status:** Draft for review — intended for `brave/brave-browser` GitHub Discussions / RFC review
> **Reference Implementation:** [`rtci-dev/chromium-rtci`](https://github.com/rtci-dev/chromium-rtci) (Chromium `162.0.8225.0`, signed macOS arm64 `.dmg` available in Releases)
> **WebRTC Engine:** [`rtci-dev/rtci`](https://github.com/rtci-dev/rtci) (`v1.5.1`, MIT / Apache-2.0, pure Rust, sans-I/O)

---

## Summary

We have built and benchmarked a working, sandboxed Chromium 162 patch overlay ([`chromium-rtci`](https://github.com/rtci-dev/chromium-rtci)) that replaces Chromium's bundled C++ `libwebrtc` transport and signaling stack with [**`rtci`**](https://github.com/rtci-dev/rtci) — a pure-Rust, sans-I/O WebRTC implementation with **DTLS 1.3 (RFC 9147)**, **post-quantum hybrid key exchange (`X25519MLKEM768`, RFC 10024)**, and 193 Lean 4 formally verified theorems covering core protocol state machines.

Because Brave already embraces Rust inside `brave-core` (e.g. `adblock-rust`, `speedreader`), prioritizes network/WebRTC privacy, and runs a high-volume WebRTC product (**Brave Talk**), we would like to gauge interest in introducing `rtci` as an **opt-in experimental GN buildflag** (`enable_rtci_webrtc = false` by default) in `brave-core` for Nightly evaluation and Brave Talk interop testing.

---

## Motivation

### 1. Memory Safety on Untrusted Network Input
WebRTC is one of the highest-risk C++ attack surfaces left in Chromium: ICE/STUN/TURN, DTLS, SRTP/SRTCP, SCTP (`dcsctp`), RTCP, and SDP all parse attacker-controlled UDP/TCP packets directly from remote peers before application-level authentication. Replacing the transport and session layer with memory-safe Rust eliminates an entire class of spatial/temporal memory corruption bugs while keeping Chromium's battle-tested hardware/software media codecs (VP8, VP9, AV1, H.264, Opus) and Blink's existing `MediaStream` pipeline intact.

### 2. Post-Quantum & Modern Transport Security by Default
`rtci` negotiates **DTLS 1.3 (`0xFEFC`)** with **post-quantum hybrid `X25519MLKEM768` (`tlsGroup: 4588`)** out of the box (falling back seamlessly to DTLS 1.2 for legacy peers/SFUs), alongside formal Lean 4 machine-checked specifications covering ICE connectivity, DTLS 1.3 handshake/retransmission, SRTP replay/ROC, SCTP flow control, JSEP glare resolution, and TWCC/GCC congestion control.

### 3. First-Class WebRTC IP Privacy Enforcement
All sockets and interface enumeration stay strictly inside Chromium's renderer sandbox via **`network::mojom::P2PSocketManager`** (`IpcPacketSocketFactory` + `IpcNetworkManager`). `rtci`'s Mojo socket broker natively honors Chromium's `webrtc.ip_handling_policy` (`default_public_interface_only` strips RFC 1918 / RFC 4193 private host candidates; `disable_non_proxied_udp` enforces relay-only transport), aligning directly with Brave's WebRTC IP leak protections.

### 4. Minimal Patch Maintenance Surface
Brave rebases `brave-core` onto upstream Chromium every 4 weeks, so patch surface matters. Our Blink seam touches **only 4 files in `third_party/blink/renderer/modules/peerconnection/` (~200 lines of diff)**, gated 100% behind `#if BUILDFLAG(USE_RTCI_WEBRTC)`, with **zero patches to `third_party/webrtc/`** and a self-contained `//third_party/rtci` GN target.

---

## Architecture Overview

```text
Blink RTCPeerConnection / RTCPeerConnectionHandler
  └─ PeerConnectionDependencyFactory  (#if BUILDFLAG(USE_RTCI_WEBRTC))
       ├─ CreateRtciPeerConnectionFactory()   [replaces webrtc::EnableMedia + ModularPCFactory]
       ├─ RtciWebRtcPeerConnection (C++20 adapter implementing webrtc::PeerConnectionInterface)
       │    ├─ Audio: Blink CreateWebrtcAudio{Encoder,Decoder}Factory() (Opus)
       │    ├─ Video: Blink CreateWebrtcVideo{Encoder,Decoder}Factory() (VP8/VP9/AV1/H.264)
       │    ├─ RTCP feedback: PLI/FIR keyframe recovery + GCC/TWCC/REMB target bitrate -> encoder->SetRates()
       │    └─ Sandbox I/O: IpcPacketSocketFactory + IpcNetworkManager -> Mojo P2PSocketManager
       └─ librtci_chromium_bridge.a (C11 ABI, catch_unwind, Fat-LTO, N_PEXT symbol hiding)
            └─ rtci (pure Rust sans-I/O: ICE, STUN/TURN, DTLS 1.3 + X25519MLKEM768, SRTP, SCTP, RTCP, SDP)
```

Because `PeerConnectionDependencyFactory::InitializeSignalingThread` instantiates `CreateRtciPeerConnectionFactory()` instead of `webrtc::EnableMedia()` + `webrtc::CreateModularPeerConnectionFactory()`, `lld -Wl,-dead_strip` removes C++ `libwebrtc`'s `PeerConnectionFactory`, `DcSctpTransport`, `WebRtcVoiceEngine`, `WebRtcVideoEngine`, and `RtcEventLogFactory` from the linked browser framework.

---

## Measured Benchmarks (Chromium `162.0.8225.0`, macOS arm64, Sandboxed `--sandbox`)

Both builds come from the exact same Chromium `162.0.8225.0` release checkout (`is_debug = false`, `dcheck_always_on = false`), differing only by `use_rtci_webrtc = false` (Stock) vs `use_rtci_webrtc = true` (`chromium-rtci`). Both run with Chromium's real macOS Seatbelt renderer sandbox enabled and route all UDP/DNS through `P2PSocketManager` Mojo IPC.

Full methodology & raw JSON/Markdown reports: [`bench/results/native-chromium162-stock-vs-rtci.md`](../bench/results/native-chromium162-stock-vs-rtci.md).

| Benchmark (Sandboxed `P2PSocketManager`, DTLS 1.3 + `X25519MLKEM768`) | Stock Chromium 162 (`libwebrtc`) | `chromium-rtci 162` | Delta |
| --- | ---: | ---: | --- |
| **Call Setup Latency — p50** (20 calls) | 7.9 ms | **3.5 ms** | **-55.7% (2.26× faster)** |
| **Call Setup Latency — p95 / p99** (20 calls) | 8.5 / 11.8 ms | **4.8 / 5.9 ms** | **-43.5% / -50.0%** |
| **DataChannel Bulk Throughput** (10 MiB, 16 KiB chunks) | 265.21 Mbps | **513.69 Mbps** | **+93.7% (1.94× faster)** |
| **DataChannel Ping-Pong p50 / p95 / p99** (500× 64 B) | 0.1 / 0.2 / 0.3 ms | **0.1 / 0.2 / 0.3 ms** | **Exact parity** |
| **DataChannel Ping-Pong Max RTT** (500× 64 B) | 2.1 ms | **0.8 ms** | **-61.9% tighter tail** |
| **Live VP8 Video — 4 streams × 4s** (Encode / Decode / Lost) | 30.5 / 30.25 fps (0 lost) | **30.0 / 30.0 fps (0 lost)** | **30 fps parity (0 lost)** |
| **Live VP8 Video — 8 streams × 4s** (Encode / Decode / Lost) | 30.25 / 30.0 fps (0 lost) | **29.38 / 29.38 fps (0 lost)** | **8-stream 30 fps parity** |
| **50-PC Creation Batch** (25 → 50 tier) | 27.0 ms | **9.9 ms** | **-63.3% (2.73× faster)** |
| **Net OS RSS Growth** (0 → 50 PCs, full process tree) | +3.34 MiB (0.067 MiB/PC) | **+2.56 MiB (0.051 MiB/PC)** | **-23.4% less RAM** |

Audio + multi-codec video verified end-to-end over `rtci` SRTP: **Opus**, **VP8 (RFC 7741)**, **VP9 (RFC 9628)**, **AV1 (RTP OBU Aggregation)**, and **H.264 (RFC 6184)**, with live RTCP PLI/FIR keyframe recovery, GCC/TWCC/REMB bitrate adaptation, `setParameters()` max-bitrate enforcement, and transceiver direction updates.

---

## Honest Current Gaps & Proposed Roadmap

We are **not** proposing replacing `libwebrtc` by default today. Specifically, before any Nightly default-on experiment could be considered, we want to close the following items (and would welcome Brave's input on priorities):

1. **Crypto backend deduplication (BoringSSL FFI):** `rtci-chromium-bridge` currently links `aws-lc-rs`, adding ~7 MiB net framework delta even after `libwebrtc` dead-stripping. Implementing a BoringSSL backend for `rtci-crypto` (reusing Chromium's existing `//third_party/boringssl`) will drop binary size *below* stock Chromium.
2. **Brave Talk / Jitsi Videobridge (JVB) SFU matrix:** Validate multi-participant simulcast (`rid`/`mid` RTP header extensions), RTX retransmission, screen-sharing mid-call renegotiation, and ICE restart against Brave Talk's production Jitsi SFU.
3. **WPT WebRTC conformance pass:** Run Chromium's `external/wpt/webrtc/` suite under `use_rtci_webrtc = true` to surface edge-case JS API / stats / rollback divergences.
4. **Cross-platform builds & Cargo integration:** Wire `rtci-chromium-bridge` into `brave-core`'s existing Cargo/GN Rust build infrastructure across macOS, Linux, Windows, and Android.

---

## Proposed Next Step

If the Brave team is open to exploring this:
1. We can open a small, cleanly isolated **opt-in PR** to `brave-core` behind `enable_rtci_webrtc = false` (zero impact on default builds).
2. Run a focused interop & WPT benchmark pass against **Brave Talk** and share the results publicly.
3. Anyone who wants to test the standalone Chromium 162 build immediately on Apple Silicon macOS can try the signed `.dmg` in [`rtci-dev/chromium-rtci` Releases](https://github.com/rtci-dev/chromium-rtci/releases) (installs side-by-side with its own isolated profile and includes an interactive `chrome://whats-new/` live WebRTC test).

Feedback, pushback, and pointers to Brave's preferred Rust/GN integration patterns are very welcome!

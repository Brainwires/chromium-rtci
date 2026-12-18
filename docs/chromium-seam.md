# Chromium Integration Seam Map (`chromium-rtci`)

This document maps the exact files, classes, thread boundaries, and sandbox constraints for swapping Chromium's bundled C++ `third_party/webrtc` (`libwebrtc`) transport/signaling engine with the Rust [`rtci`](https://github.com/Brainwires/rtci) engine behind `BUILDFLAG(USE_RTCI_WEBRTC)`.

---

## 1. High-Level Architecture

```text
┌─────────────────────────────────────────────────────────────────────────┐
│ Blink Renderer Process (sandboxed)                                      │
│                                                                         │
│  Web IDL: RTCPeerConnection / RTCDataChannel / RTCRtpTransceiver        │
│       │                                                                 │
│       ▼                                                                 │
│  third_party/blink/renderer/modules/peerconnection/                     │
│    ├── peer_connection_dependency_factory.cc   ◄── owns RtciFactory     │
│    ├── rtc_peer_connection_handler.cc          ◄── wraps RtciPC         │
│    └── BUILD.gn                                ◄── //third_party/rtci   │
│       │                                                                 │
│       ▼  #if BUILDFLAG(USE_RTCI_WEBRTC)                                 │
│  //third_party/rtci/cpp/rtci_peer_connection.{h,cc}  (C++20 adapter)    │
│       │  extern "C" (rtci_chromium_bridge.h, panic-safe FFI)            │
│       ▼                                                                 │
│  librtci_chromium_bridge.a (Rust staticlib)                             │
│    ├── rtci (sans-I/O: JSEP, ICE, DTLS 1.3 + X25519MLKEM768,            │
│    │         SRTP, SCTP, DCEP, TWCC/CCFB, W3C getStats)                 │
│    ├── rtci-stream-driver (PeerDriver + PeerTask + TokioRuntime)        │
│    └── aws-lc-rs (BoringSSL-lineage crypto, FIPS-capable)               │
│       │                                                                 │
│       ▼  Sandbox-brokered UDP / TCP via Mojo IPC                        │
│  third_party/blink/renderer/platform/p2p/ipc_socket_factory.cc          │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ network::mojom::P2PSocketManager (Mojo)
                                ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Network Service / Browser Process (unsandboxed socket owner)            │
│  services/network/p2p/socket_manager.cc                                 │
│  content/browser/renderer_host/p2p/socket_dispatcher_host.cc            │
└─────────────────────────────────────────────────────────────────────────┘
```

---

## 2. Exact Chromium Files & Integration Points

### A. `third_party/blink/renderer/modules/peerconnection/BUILD.gn`
- Add `"//third_party/rtci:rtci_peer_connection"` to `deps` of `source_set("peerconnection")`.
- Because `//third_party/rtci:rtci_peer_connection` collapses to an empty group exporting only `:rtci_buildflags` when `use_rtci_webrtc = false`, stock builds incur **zero** link or compile overhead.

### B. `third_party/blink/renderer/modules/peerconnection/peer_connection_dependency_factory.cc`
- **Stock Chromium**: lazily constructs `webrtc::CreatePeerConnectionFactory(...)` owning 3 dedicated threads (`signaling_thread`, `worker_thread`, `network_thread`) plus an internal `rtc::SocketServer`.
- **With `BUILDFLAG(USE_RTCI_WEBRTC)`**:
  - Holds a single process-wide `std::unique_ptr<rtci_chromium::RtciPeerConnectionFactory>` (which owns one shared multi-thread Tokio runtime, replacing libwebrtc's 3-thread-per-factory + thread-pool machinery).
  - Keeps Chromium's hardware/software media encoder/decoder factories (`RTCVideoEncoderFactory`, `RTCVideoDecoderFactory`, `AudioEncoderFactory`) intact so WebCodecs / VideoToolbox / VA-API / MediaFoundation / Opus continue to produce and consume encoded frames, feeding packetized RTP directly into `rtci_cr_pc_write_rtp()` and receiving decrypted RTP via `on_rtp_packet`.

### C. `third_party/blink/renderer/modules/peerconnection/rtc_peer_connection_handler.cc`
- **Seam**: `RTCPeerConnectionHandler` already isolates Blink's Oilpan GC heap from the native `webrtc::PeerConnectionInterface` implementation.
- **Mapping**:
  | Blink Method | `rtci_chromium::RtciPeerConnection` / C ABI |
  | --- | --- |
  | `Initialize(...)` | `RtciPeerConnection::Create(*factory, config_json, this)` |
  | `CreateOffer(...)` | `CreateOffer(ice_restart)` → `rtci_cr_pc_create_offer` |
  | `CreateAnswer(...)` | `CreateAnswer()` → `rtci_cr_pc_create_answer` |
  | `SetLocalDescription(...)` | `SetLocalDescription(type, sdp)` → `rtci_cr_pc_set_local_description` |
  | `SetRemoteDescription(...)` | `SetRemoteDescription(type, sdp)` → `rtci_cr_pc_set_remote_description` |
  | `AddIceCandidate(...)` | `AddIceCandidate(cand, mid, mline)` → `rtci_cr_pc_add_ice_candidate` |
  | `CreateDataChannel(...)` | `CreateDataChannel(...)` → `rtci_cr_pc_create_data_channel` |
  | `AddTransceiver(...)` | `AddTransceiver(kind, dir)` → `rtci_cr_pc_add_transceiver` |
  | `GetStats(...)` | `GetStatsJson()` → `rtci_cr_pc_get_stats_json` (mapped into `RTCStatsReportPlatform`) |
  | `Stop()` / destructor | `Close()` + RAII `rtci_cr_pc_destroy` (drains callbacks before Oilpan teardown) |

- **Threading rule**: `rtci_chromium_bridge` invokes `RtciPeerConnectionObserver` callbacks on Tokio worker threads. `RTCPeerConnectionHandler` **must** hop back onto `task_runner_` (`main_thread_->GetTaskRunner(TaskType::kNetworking)`) via `PostCrossThreadTask` before touching any Blink/V8/Oilpan state.
- **Shutdown safety**: `rtci_cr_pc_destroy()` sets `callbacks_active = false`, shuts down the `PeerTask`, and blocks until the event pump exits, guaranteeing zero use-after-free callbacks after `RTCPeerConnectionHandler::~RTCPeerConnectionHandler()`.

---

## 3. Chromium Renderer Sandbox & Socket Broker Seam

Chromium's renderer process runs inside a strict OS sandbox (`seccomp-bpf` on Linux, Seatbelt on macOS, AppContainer on Windows) that **blocks `socket(2)` / `bind(2)` / `connect(2)` syscalls**.

### How stock Chromium solves this
- `third_party/blink/renderer/platform/p2p/ipc_socket_factory.cc` (`IpcPacketSocketFactory`) forwards socket creation and packet sends over Mojo (`network::mojom::P2PSocketManager` / `P2PSocket`) to the unsandboxed Network Service (`services/network/p2p/socket_manager.cc`, brokered via `content/browser/renderer_host/p2p/`).

### How `chromium-rtci` plugs into the exact same broker
Because `rtci` is **100% sans-I/O** and `rtci-stream-driver` abstracts all sockets, timers, and DNS lookups behind its `rtci_stream_driver::runtime::Runtime` trait (`bind_udp`, `listen_tcp`, `connect_tcp`, `resolve_host`, `interfaces`):

1. **Unsandboxed bring-up / `content_shell --no-sandbox` / benchmarking**:
   - Uses `rtci-stream-driver`'s built-in `TokioRuntime` directly — zero extra Mojo glue required to run full apples-to-apples performance & memory benchmarks.
2. **Production sandboxed Chrome**:
   - Implement a custom `ChromiumP2pRuntime` conforming to `rtci_stream_driver::runtime::Runtime` (~250 LOC) backed by C++ callbacks into `blink::P2PSocketDispatcher` (`network::mojom::P2PSocketManager`):
     - `Runtime::bind_udp` → `P2PSocketManager::CreateSocket(P2P_SOCKET_UDP, ...)`
     - `Runtime::connect_tcp` → `P2PSocketManager::CreateSocket(P2P_SOCKET_TCP_CLIENT, ...)`
     - `Runtime::resolve_host` → `P2PSocketManager::GetHostAddress(...)`
     - `Runtime::interfaces` → `P2PSocketManager::StartNetworkNotifications(...)`
   - Zero changes to `rtci`'s core ICE/DTLS/SRTP/SCTP state machine are needed — the sans-I/O core never touches OS sockets directly.

---

## 4. Why Replacing `libwebrtc` Transport Matters

| Dimension | Stock Chromium (`libwebrtc`) | `chromium-rtci` (`rtci` + `aws-lc-rs`) |
| --- | --- | --- |
| **Memory safety** | ~500k LOC C++ handling untrusted network packets (ICE/STUN/DTLS/SRTP/SCTP/SDP) | Pure memory-safe Rust protocol stack (sans-I/O) |
| **DTLS & Post-Quantum** | DTLS 1.2 default (DTLS 1.3 / PQ rolling out incrementally) | DTLS 1.3 (RFC 9147) + `X25519MLKEM768` / `SecP384r1MLKEM1024` (RFC 10024) by default |
| **Concurrency model** | Dedicated signaling/worker/network OS threads + locking across C++ objects | Single shared Tokio runtime, actor-style `PeerTask`, lock-free sans-I/O step loop |
| **RFC Conformance** | Chrome quirks baked into C++ | Explicit `BehaviourProfile::Chrome` layered over strict RFC 9429 / 8445 / 9143 / 8888 / 9260 engine |
| **Binary & RSS footprint** | Large monolithic `libwebrtc` + `usrsctp` + C++ abstractions | Compact Rust `staticlib` (`librtci_chromium_bridge.a`) |

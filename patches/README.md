# Chromium Patch Overlay (`patches/`)

`chromium-rtci` follows **Brave Browser's patch-overlay model**: instead of maintaining a multi-gigabyte Chromium git fork, we keep our Rust engine bridge (`rtci-chromium-bridge/`), GN integration (`gn/third_party/rtci/`), and surgical Chromium patches in this lightweight repository, and apply them cleanly on top of a pinned upstream Chromium checkout via [`scripts/bootstrap-chromium.sh`](../scripts/bootstrap-chromium.sh).

## Overlay Layout

When `scripts/bootstrap-chromium.sh` runs against a Chromium `src/` checkout, it performs two steps:

1. **Overlay `//third_party/rtci/`** (zero upstream diff):
   - Copies `gn/third_party/rtci/BUILD.gn` and `gn/third_party/rtci/build_cargo_bridge.py` into `src/third_party/rtci/`.
   - Symlinks or copies `rtci-chromium-bridge/{Cargo.toml,src,include,cpp}` into `src/third_party/rtci/`.
   - Copies the Cargo-built `librtci_chromium_bridge.a` into `src/third_party/rtci/prebuilt/`.
2. **Apply minimal surgical patches (`patches/*.patch`)**:
   - Every patch is gated behind `#if BUILDFLAG(USE_RTCI_WEBRTC)` so toggling `use_rtci_webrtc = false` in `args.gn` builds **100% bit-for-bit stock Chromium** from the exact same checkout (`out/Stock` vs `out/Rtci`).

## Planned Patch Series

| Patch File | Target Chromium File | Purpose |
| --- | --- | --- |
| `0001-blink-peerconnection-build-gn.patch` | `third_party/blink/renderer/modules/peerconnection/BUILD.gn` | Adds `//third_party/rtci:rtci_peer_connection` dependency. |
| `0002-blink-dependency-factory-rtci.patch` | `third_party/blink/renderer/modules/peerconnection/peer_connection_dependency_factory.cc` | Instantiates `rtci_chromium::RtciPeerConnectionFactory` when `BUILDFLAG(USE_RTCI_WEBRTC)` is enabled. |
| `0003-blink-pc-handler-rtci-seam.patch` | `third_party/blink/renderer/modules/peerconnection/rtc_peer_connection_handler.cc` | Routes offer/answer, ICE trickling, DataChannels, RTP packet I/O, and `getStats()` through `rtci_chromium::RtciPeerConnection`. |
| `0004-p2p-socket-broker-runtime.patch` | `third_party/blink/renderer/platform/p2p/` & `content/browser/renderer_host/p2p/` | Exposes Mojo `P2PSocketManager` datagram/stream callbacks to `rtci_stream_driver::runtime::Runtime` so sandboxed renderer processes never open raw OS sockets. |

See [`docs/chromium-seam.md`](../docs/chromium-seam.md) for the exact C++ integration points, threading model, and renderer sandbox architecture.

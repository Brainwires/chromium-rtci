# Chromium Patch Overlay (`patches/`)

`chromium-rtci` follows **Brave Browser's patch-overlay model**: instead of maintaining a 40+ GiB Chromium git fork, we keep our Rust engine bridge (`rtci-chromium-bridge/`), GN integration (`gn/third_party/rtci/`), macOS icon kit (`assets/`), and surgical Chromium patches in this lightweight repository, and apply them cleanly on top of upstream Chromium via [`scripts/bootstrap-chromium.sh`](../scripts/bootstrap-chromium.sh).

## Overlay Layout

When `scripts/bootstrap-chromium.sh` runs against a Chromium `src/` checkout, it performs three steps:

1. **Overlay `//third_party/rtci/`** (zero upstream diff):
   - Copies `gn/third_party/rtci/{BUILD.gn,build_cargo_bridge.py,rtci_peer_connection_impl.h,rtci_peer_connection_impl.cc,rtci_whats_new_icon.h}` and `rtci-chromium-bridge/{include,cpp}` into `src/third_party/rtci/`.
   - Builds `librtci_chromium_bridge.a` (Fat-LTO `-O3`, `panic = "abort"`), localizes `_rust_eh_personality`, marks Mach-O symbols `N_PEXT` (hidden) via `libtool -static` on macOS, and places it in `src/third_party/rtci/prebuilt/`.
2. **Apply numbered surgical patches (`patches/0*.patch`)**:
   - Every code path is gated behind `#if BUILDFLAG(USE_RTCI_WEBRTC)` so toggling `use_rtci_webrtc = false` in `args.gn` builds stock Chromium from the exact same checkout (`out/Stock` vs `out/Rtci`).
3. **Install macOS icon kit (`assets/`)** (skipped if `--no-branding` is passed):
   - Copies `assets/{app.icns,Assets.car}` and generates `product_logo_*.png` into `src/chrome/app/theme/chromium/`.

## Shipped Patch Series

| Patch File | Target Chromium Files | Purpose |
| --- | --- | --- |
| `0001-blink-use-rtci-webrtc.patch` | `third_party/blink/renderer/modules/peerconnection/{BUILD.gn,peer_connection_dependency_factory.{h,cc}}` | Adds `//third_party/rtci:rtci_peer_connection`, instantiates lightweight `CreateRtciPeerConnectionFactory()` (dead-stripping `libwebrtc`'s PeerConnection/dcSCTP/VoiceEngine/VideoEngine), and routes `CreatePeerConnection` + shared Blink audio/video codec factories + `P2PSocketManager` Mojo broker into `rtci`. |
| `0002-chrome-rtci-whats-new-and-branding.patch` | `chrome/app/theme/chromium/BRANDING`, `chrome/browser/ui/webui/whats_new/{BUILD.gn,whats_new_util.cc,whats_new_fetcher.cc,whats_new_ui.cc}` | Brands the browser as **Chromium RTCI** (`dev.rtci.ChromiumRTCI`) and enables the built-in offline interactive `chrome://whats-new` page with a live RTCI DTLS 1.3 + `X25519MLKEM768` loopback verifier. |
| `upstream-blink-remote-audio-source-null-check.patch` *(standalone upstream CL)* | `third_party/blink/renderer/modules/peerconnection/webrtc_media_stream_track_adapter.cc` | Standalone upstream Chromium bugfix guarding nullable `webrtc_audio_track->GetSource()->SetVolume(0)` in `InitializeRemoteAudioTrack()` (not auto-applied by `bootstrap-chromium.sh`). |

See [`docs/chromium-seam.md`](../docs/chromium-seam.md) for the exact C++ integration points, threading model, and renderer sandbox architecture.

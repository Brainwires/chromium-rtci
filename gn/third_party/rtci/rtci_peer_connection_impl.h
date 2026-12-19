// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.
//
// Chromium C++20 `webrtc::PeerConnectionInterface` +
// `webrtc::PeerConnectionFactoryInterface` implementation backed by the Rust
// `rtci` WebRTC engine (`librtci_chromium_bridge.a`).

#ifndef THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_
#define THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_

#include <memory>
#include <optional>

#include "third_party/rtci/rtci_buildflags.h"
#include "third_party/webrtc/api/audio_codecs/audio_decoder_factory.h"
#include "third_party/webrtc/api/audio_codecs/audio_encoder_factory.h"
#include "third_party/webrtc/api/environment/environment.h"
#include "third_party/webrtc/api/packet_socket_factory.h"
#include "third_party/webrtc/api/peer_connection_interface.h"
#include "third_party/webrtc/api/peer_connection_tracer_interface.h"
#include "third_party/webrtc/api/rtc_error.h"
#include "third_party/webrtc/api/scoped_refptr.h"
#include "third_party/webrtc/api/video_codecs/video_decoder_factory.h"
#include "third_party/webrtc/api/video_codecs/video_encoder_factory.h"
#include "third_party/webrtc/rtc_base/network.h"
#include "third_party/webrtc/rtc_base/thread.h"

#if BUILDFLAG(USE_RTCI_WEBRTC)

namespace rtci_chromium {

struct RtciPeerConnectionDeps {
  RtciPeerConnectionDeps();
  RtciPeerConnectionDeps(RtciPeerConnectionDeps&&);
  RtciPeerConnectionDeps& operator=(RtciPeerConnectionDeps&&);
  ~RtciPeerConnectionDeps();

  webrtc::Thread* signaling_thread = nullptr;
  webrtc::Thread* network_thread = nullptr;
  // Chromium's sandbox-brokered `IpcPacketSocketFactory` (P2PSocketManager).
  webrtc::PacketSocketFactory* socket_factory = nullptr;
  // Chromium's sandbox-brokered `IpcNetworkManager` (P2PSocketManager).
  webrtc::NetworkManager* network_manager = nullptr;
  std::optional<webrtc::Environment> env;
  // Chromium's real HW+SW video & audio codec factories (shared across PCs).
  std::shared_ptr<webrtc::VideoEncoderFactory> video_encoder_factory;
  std::shared_ptr<webrtc::VideoDecoderFactory> video_decoder_factory;
  webrtc::scoped_refptr<webrtc::AudioEncoderFactory> audio_encoder_factory;
  webrtc::scoped_refptr<webrtc::AudioDecoderFactory> audio_decoder_factory;
  std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer;
  // WebRTC IP handling privacy policy propagated from Chrome prefs / Settings.
  bool disable_non_proxied_udp = false;
  bool default_public_interface_only = false;
};

// Creates a lightweight `webrtc::PeerConnectionFactoryInterface` that replaces
// `webrtc::CreateModularPeerConnectionFactory` + `webrtc::EnableMedia`, allowing
// the linker to dead-strip C++ `libwebrtc`'s PeerConnection/ICE/DTLS/SRTP/SCTP
// engine from Chromium binaries when `use_rtci_webrtc = true`.
webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>
CreateRtciPeerConnectionFactory();

// Creates a `webrtc::PeerConnectionInterface` backed by the native Rust `rtci`
// engine (DTLS 1.3 + X25519MLKEM768 PQ, aws-lc-rs, sans-I/O core).
webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    RtciPeerConnectionDeps deps);

webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    webrtc::Thread* signaling_thread,
    std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer = nullptr);

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

#endif  // THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_

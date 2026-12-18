// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.
//
// Chromium C++20 `webrtc::PeerConnectionInterface` implementation backed by
// the Rust `rtci` WebRTC engine (`librtci_chromium_bridge.a`).

#ifndef THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_
#define THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_

#include <memory>

#include "third_party/rtci/rtci_buildflags.h"
#include "third_party/webrtc/api/peer_connection_interface.h"
#include "third_party/webrtc/api/peer_connection_tracer_interface.h"
#include "third_party/webrtc/api/rtc_error.h"
#include "third_party/webrtc/api/scoped_refptr.h"
#include "third_party/webrtc/rtc_base/thread.h"

#if BUILDFLAG(USE_RTCI_WEBRTC)

namespace rtci_chromium {

// Creates a `webrtc::PeerConnectionInterface` backed by the native Rust `rtci`
// engine (DTLS 1.3 + X25519MLKEM768 PQ, aws-lc-rs, sans-I/O core).
//
// All `PeerConnectionObserver` and `DataChannelObserver` callbacks are
// marshaled onto `signaling_thread` via `signaling_thread->PostTask(...)`.
webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    webrtc::Thread* signaling_thread,
    std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer = nullptr);

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

#endif  // THIRD_PARTY_RTCI_RTCI_PEER_CONNECTION_IMPL_H_

// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.
//
// Chromium C++20 adapter wrapping `rtci_chromium_bridge.h` for Blink's
// `PeerConnectionDependencyFactory` / `RTCPeerConnectionHandler` seam.

#ifndef THIRD_PARTY_RTCI_CPP_RTCI_PEER_CONNECTION_H_
#define THIRD_PARTY_RTCI_CPP_RTCI_PEER_CONNECTION_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rtci_chromium_bridge.h"

#if !defined(RTCI_STANDALONE_BUILD)
#include "third_party/rtci/rtci_buildflags.h"
#else
#ifndef BUILDFLAG
#define BUILDFLAG(flag) 1
#endif
#endif

#if BUILDFLAG(USE_RTCI_WEBRTC)

namespace rtci_chromium {

// Observer interface mirroring Blink's `webrtc::PeerConnectionObserver` events.
// Implementations in Blink's `RTCPeerConnectionHandler` post tasks to the
// main/signaling task runner before mutating Oilpan-managed Blink objects.
class RtciPeerConnectionObserver {
 public:
  virtual ~RtciPeerConnectionObserver() = default;

  virtual void OnIceCandidate(std::string /*candidate*/,
                              std::optional<std::string> /*sdp_mid*/,
                              std::optional<int32_t> /*sdp_mline_index*/) {}
  virtual void OnConnectionStateChange(RtciCrConnectionState /*state*/) {}
  virtual void OnIceConnectionStateChange(RtciCrIceConnectionState /*state*/) {}
  virtual void OnIceGatheringStateChange(RtciCrIceGatheringState /*state*/) {}
  virtual void OnSignalingStateChange(RtciCrSignalingState /*state*/) {}
  virtual void OnNegotiationNeeded() {}
  virtual void OnDataChannel(uint32_t /*dc_id*/, std::string /*label*/) {}
  virtual void OnDataChannelOpen(uint32_t /*dc_id*/) {}
  virtual void OnDataChannelClose(uint32_t /*dc_id*/) {}
  virtual void OnDataChannelMessage(uint32_t /*dc_id*/,
                                    std::vector<uint8_t> /*payload*/,
                                    bool /*is_binary*/) {}
  virtual void OnRtpPacket(uint32_t /*ssrc*/,
                           std::vector<uint8_t> /*rtp_bytes*/) {}
};

// Process-wide factory wrapper installed inside Blink's
// `PeerConnectionDependencyFactory` when `use_rtci_webrtc = true`.
class RtciPeerConnectionFactory final {
 public:
  static std::unique_ptr<RtciPeerConnectionFactory> Create();
  ~RtciPeerConnectionFactory();

  RtciPeerConnectionFactory(const RtciPeerConnectionFactory&) = delete;
  RtciPeerConnectionFactory& operator=(const RtciPeerConnectionFactory&) =
      delete;

  RtciCrFactory* raw() const { return factory_; }

  static std::string Version();
  static std::string EngineMetricsJson();

 private:
  explicit RtciPeerConnectionFactory(RtciCrFactory* factory);
  RtciCrFactory* factory_ = nullptr;
};

// RAII C++20 wrapper over `RtciCrPeerConnection*`, backing Blink's
// `RTCPeerConnectionHandler` / `webrtc::PeerConnectionInterface` seam.
class RtciPeerConnection final {
 public:
  static std::unique_ptr<RtciPeerConnection> Create(
      RtciPeerConnectionFactory& factory,
      std::string_view config_json,
      RtciPeerConnectionObserver* observer);

  ~RtciPeerConnection();

  RtciPeerConnection(const RtciPeerConnection&) = delete;
  RtciPeerConnection& operator=(const RtciPeerConnection&) = delete;

  // JSEP Offer / Answer
  std::optional<std::string> CreateOffer(bool ice_restart = false);
  std::optional<std::string> CreateAnswer();
  RtciCrStatus SetLocalDescription(RtciCrSdpType type, std::string_view sdp);
  RtciCrStatus SetRemoteDescription(RtciCrSdpType type, std::string_view sdp);
  RtciCrStatus AddIceCandidate(std::string_view candidate,
                               std::optional<std::string_view> sdp_mid,
                               std::optional<int32_t> sdp_mline_index);

  // DataChannels
  int64_t CreateDataChannel(std::string_view label,
                            bool ordered = true,
                            std::optional<int32_t> max_retransmits = std::nullopt,
                            std::optional<int32_t> max_packet_life_time = std::nullopt);
  RtciCrStatus SendDataChannelText(uint32_t dc_id, std::string_view text);
  RtciCrStatus SendDataChannelBinary(uint32_t dc_id,
                                     std::span<const uint8_t> bytes);
  RtciCrStatus CloseDataChannel(uint32_t dc_id);

  // RTP Transceivers
  int64_t AddTransceiver(RtciCrMediaKind kind,
                         RtciCrTransceiverDirection direction);
  RtciCrStatus WriteRtp(uint32_t transceiver_id,
                        std::span<const uint8_t> rtp_bytes);

  // Statistics & Lifecycle
  std::optional<std::string> GetStatsJson();
  RtciCrStatus Close();

  static std::string LastError();

 private:
  RtciPeerConnection(RtciCrPeerConnection* pc,
                     RtciPeerConnectionObserver* observer);

  static RtciCrCallbacks BuildCallbackTable();
  static void HandleIceCandidate(void* user_data,
                                 const char* candidate,
                                 const char* sdp_mid,
                                 int32_t sdp_mline_index);
  static void HandleConnectionState(void* user_data,
                                    RtciCrConnectionState state);
  static void HandleIceConnectionState(void* user_data,
                                       RtciCrIceConnectionState state);
  static void HandleIceGatheringState(void* user_data,
                                      RtciCrIceGatheringState state);
  static void HandleSignalingState(void* user_data,
                                   RtciCrSignalingState state);
  static void HandleNegotiationNeeded(void* user_data);
  static void HandleDataChannel(void* user_data,
                                uint32_t dc_id,
                                const char* label);
  static void HandleDataChannelOpen(void* user_data, uint32_t dc_id);
  static void HandleDataChannelClose(void* user_data, uint32_t dc_id);
  static void HandleDataChannelMessage(void* user_data,
                                       uint32_t dc_id,
                                       const uint8_t* data,
                                       size_t len,
                                       bool is_binary);
  static void HandleRtpPacket(void* user_data,
                              uint32_t ssrc,
                              const uint8_t* rtp_bytes,
                              size_t len);

  RtciCrPeerConnection* pc_ = nullptr;
  RtciPeerConnectionObserver* observer_ = nullptr;
};

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

#endif  // THIRD_PARTY_RTCI_CPP_RTCI_PEER_CONNECTION_H_

// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.

#include "rtci_peer_connection.h"

#include <utility>

#if BUILDFLAG(USE_RTCI_WEBRTC)

namespace rtci_chromium {

namespace {

std::string TakeOwnedString(char* ptr, size_t len) {
  if (!ptr) {
    return {};
  }
  std::string result(ptr, len);
  rtci_cr_string_free(ptr, len);
  return result;
}

}  // namespace

// ============================================================================
// RtciPeerConnectionFactory
// ============================================================================

std::unique_ptr<RtciPeerConnectionFactory> RtciPeerConnectionFactory::Create() {
  RtciCrFactory* raw = rtci_cr_factory_create();
  if (!raw) {
    return nullptr;
  }
  return std::unique_ptr<RtciPeerConnectionFactory>(
      new RtciPeerConnectionFactory(raw));
}

RtciPeerConnectionFactory::RtciPeerConnectionFactory(RtciCrFactory* factory)
    : factory_(factory) {}

RtciPeerConnectionFactory::~RtciPeerConnectionFactory() {
  if (factory_) {
    rtci_cr_factory_destroy(factory_);
    factory_ = nullptr;
  }
}

std::string RtciPeerConnectionFactory::Version() {
  const char* v = rtci_cr_version();
  return v ? std::string(v) : std::string();
}

std::string RtciPeerConnectionFactory::EngineMetricsJson() {
  char* raw = rtci_cr_engine_metrics_json();
  if (!raw) {
    return {};
  }
  std::string out(raw);
  rtci_cr_string_free(raw, out.size());
  return out;
}

// ============================================================================
// RtciPeerConnection
// ============================================================================

std::unique_ptr<RtciPeerConnection> RtciPeerConnection::Create(
    RtciPeerConnectionFactory& factory,
    std::string_view config_json,
    RtciPeerConnectionObserver* observer) {
  auto wrapper = std::unique_ptr<RtciPeerConnection>(
      new RtciPeerConnection(nullptr, observer));
  const RtciCrCallbacks callbacks = BuildCallbackTable();
  std::string config_owned(config_json);
  RtciCrPeerConnection* raw = rtci_cr_pc_create(
      factory.raw(), config_owned.empty() ? nullptr : config_owned.c_str(),
      &callbacks, wrapper.get());
  if (!raw) {
    return nullptr;
  }
  wrapper->pc_ = raw;
  return wrapper;
}

RtciPeerConnection::RtciPeerConnection(RtciCrPeerConnection* pc,
                                       RtciPeerConnectionObserver* observer)
    : pc_(pc), observer_(observer) {}

RtciPeerConnection::~RtciPeerConnection() {
  if (pc_) {
    // Guarantees event pump shutdown before `this` is destroyed.
    rtci_cr_pc_destroy(pc_);
    pc_ = nullptr;
  }
}

std::optional<std::string> RtciPeerConnection::CreateOffer(bool ice_restart) {
  char* sdp_ptr = nullptr;
  size_t sdp_len = 0;
  if (rtci_cr_pc_create_offer(pc_, ice_restart, &sdp_ptr, &sdp_len) !=
      RTCI_CR_OK) {
    return std::nullopt;
  }
  return TakeOwnedString(sdp_ptr, sdp_len);
}

std::optional<std::string> RtciPeerConnection::CreateAnswer() {
  char* sdp_ptr = nullptr;
  size_t sdp_len = 0;
  if (rtci_cr_pc_create_answer(pc_, &sdp_ptr, &sdp_len) != RTCI_CR_OK) {
    return std::nullopt;
  }
  return TakeOwnedString(sdp_ptr, sdp_len);
}

RtciCrStatus RtciPeerConnection::SetLocalDescription(RtciCrSdpType type,
                                                     std::string_view sdp) {
  std::string owned(sdp);
  return rtci_cr_pc_set_local_description(
      pc_, type, owned.empty() ? nullptr : owned.c_str());
}

RtciCrStatus RtciPeerConnection::SetRemoteDescription(RtciCrSdpType type,
                                                      std::string_view sdp) {
  std::string owned(sdp);
  return rtci_cr_pc_set_remote_description(
      pc_, type, owned.empty() ? nullptr : owned.c_str());
}

RtciCrStatus RtciPeerConnection::AddIceCandidate(
    std::string_view candidate,
    std::optional<std::string_view> sdp_mid,
    std::optional<int32_t> sdp_mline_index) {
  std::string cand_owned(candidate);
  std::string mid_owned = sdp_mid ? std::string(*sdp_mid) : std::string();
  return rtci_cr_pc_add_ice_candidate(
      pc_, cand_owned.c_str(), sdp_mid ? mid_owned.c_str() : nullptr,
      sdp_mline_index.value_or(-1));
}

int64_t RtciPeerConnection::CreateDataChannel(
    std::string_view label,
    bool ordered,
    std::optional<int32_t> max_retransmits,
    std::optional<int32_t> max_packet_life_time) {
  std::string label_owned(label);
  return rtci_cr_pc_create_data_channel(
      pc_, label_owned.c_str(), ordered, max_retransmits.value_or(-1),
      max_packet_life_time.value_or(-1));
}

RtciCrStatus RtciPeerConnection::SendDataChannelText(uint32_t dc_id,
                                                     std::string_view text) {
  return rtci_cr_dc_send(
      pc_, dc_id, reinterpret_cast<const uint8_t*>(text.data()), text.size(),
      /*is_binary=*/false);
}

RtciCrStatus RtciPeerConnection::SendDataChannelBinary(
    uint32_t dc_id,
    std::span<const uint8_t> bytes) {
  return rtci_cr_dc_send(pc_, dc_id, bytes.data(), bytes.size(),
                         /*is_binary=*/true);
}

RtciCrStatus RtciPeerConnection::CloseDataChannel(uint32_t dc_id) {
  return rtci_cr_dc_close(pc_, dc_id);
}

int64_t RtciPeerConnection::AddTransceiver(
    RtciCrMediaKind kind,
    RtciCrTransceiverDirection direction) {
  return rtci_cr_pc_add_transceiver(pc_, kind, direction);
}

RtciCrStatus RtciPeerConnection::WriteRtp(uint32_t transceiver_id,
                                          std::span<const uint8_t> rtp_bytes) {
  return rtci_cr_pc_write_rtp(pc_, transceiver_id, rtp_bytes.data(),
                              rtp_bytes.size());
}

std::optional<std::string> RtciPeerConnection::GetStatsJson() {
  char* json_ptr = nullptr;
  size_t json_len = 0;
  if (rtci_cr_pc_get_stats_json(pc_, &json_ptr, &json_len) != RTCI_CR_OK) {
    return std::nullopt;
  }
  return TakeOwnedString(json_ptr, json_len);
}

RtciCrStatus RtciPeerConnection::Close() {
  return rtci_cr_pc_close(pc_);
}

std::string RtciPeerConnection::LastError() {
  const char* err = rtci_cr_last_error();
  return err ? std::string(err) : std::string();
}

// ============================================================================
// Static C callback trampolines
// ============================================================================

RtciCrCallbacks RtciPeerConnection::BuildCallbackTable() {
  RtciCrCallbacks cbs{};
  cbs.on_ice_candidate = &RtciPeerConnection::HandleIceCandidate;
  cbs.on_connection_state = &RtciPeerConnection::HandleConnectionState;
  cbs.on_ice_connection_state = &RtciPeerConnection::HandleIceConnectionState;
  cbs.on_ice_gathering_state = &RtciPeerConnection::HandleIceGatheringState;
  cbs.on_signaling_state = &RtciPeerConnection::HandleSignalingState;
  cbs.on_negotiation_needed = &RtciPeerConnection::HandleNegotiationNeeded;
  cbs.on_data_channel = &RtciPeerConnection::HandleDataChannel;
  cbs.on_data_channel_open = &RtciPeerConnection::HandleDataChannelOpen;
  cbs.on_data_channel_close = &RtciPeerConnection::HandleDataChannelClose;
  cbs.on_data_channel_message = &RtciPeerConnection::HandleDataChannelMessage;
  cbs.on_rtp_packet = &RtciPeerConnection::HandleRtpPacket;
  return cbs;
}

void RtciPeerConnection::HandleIceCandidate(void* user_data,
                                            const char* candidate,
                                            const char* sdp_mid,
                                            int32_t sdp_mline_index) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (!self || !self->observer_) {
    return;
  }
  self->observer_->OnIceCandidate(
      candidate ? std::string(candidate) : std::string(),
      sdp_mid ? std::optional<std::string>(sdp_mid) : std::nullopt,
      sdp_mline_index >= 0 ? std::optional<int32_t>(sdp_mline_index)
                           : std::nullopt);
}

void RtciPeerConnection::HandleConnectionState(void* user_data,
                                               RtciCrConnectionState state) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnConnectionStateChange(state);
  }
}

void RtciPeerConnection::HandleIceConnectionState(
    void* user_data,
    RtciCrIceConnectionState state) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnIceConnectionStateChange(state);
  }
}

void RtciPeerConnection::HandleIceGatheringState(
    void* user_data,
    RtciCrIceGatheringState state) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnIceGatheringStateChange(state);
  }
}

void RtciPeerConnection::HandleSignalingState(void* user_data,
                                              RtciCrSignalingState state) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnSignalingStateChange(state);
  }
}

void RtciPeerConnection::HandleNegotiationNeeded(void* user_data) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnNegotiationNeeded();
  }
}

void RtciPeerConnection::HandleDataChannel(void* user_data,
                                           uint32_t dc_id,
                                           const char* label) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnDataChannel(
        dc_id, label ? std::string(label) : std::string());
  }
}

void RtciPeerConnection::HandleDataChannelOpen(void* user_data,
                                               uint32_t dc_id) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnDataChannelOpen(dc_id);
  }
}

void RtciPeerConnection::HandleDataChannelClose(void* user_data,
                                                uint32_t dc_id) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (self && self->observer_) {
    self->observer_->OnDataChannelClose(dc_id);
  }
}

void RtciPeerConnection::HandleDataChannelMessage(void* user_data,
                                                  uint32_t dc_id,
                                                  const uint8_t* data,
                                                  size_t len,
                                                  bool is_binary) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (!self || !self->observer_) {
    return;
  }
  std::vector<uint8_t> copy;
  if (data && len > 0) {
    copy.assign(data, data + len);
  }
  self->observer_->OnDataChannelMessage(dc_id, std::move(copy), is_binary);
}

void RtciPeerConnection::HandleRtpPacket(void* user_data,
                                         uint32_t ssrc,
                                         const uint8_t* rtp_bytes,
                                         size_t len) {
  auto* self = static_cast<RtciPeerConnection*>(user_data);
  if (!self || !self->observer_) {
    return;
  }
  std::vector<uint8_t> copy;
  if (rtp_bytes && len > 0) {
    copy.assign(rtp_bytes, rtp_bytes + len);
  }
  self->observer_->OnRtpPacket(ssrc, std::move(copy));
}

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

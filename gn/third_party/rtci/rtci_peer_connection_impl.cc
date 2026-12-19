// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.

#include "third_party/rtci/rtci_peer_connection_impl.h"

#if BUILDFLAG(USE_RTCI_WEBRTC)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/threading/platform_thread.h"
#include "base/time/time.h"
#include "base/values.h"
#include "third_party/abseil-cpp/absl/functional/any_invocable.h"
#include "third_party/rtci/include/rtci_chromium_bridge.h"
#include "third_party/webrtc/api/adaptation/resource.h"
#include "third_party/webrtc/api/async_dns_resolver.h"
#include "third_party/webrtc/api/audio_codecs/audio_decoder.h"
#include "third_party/webrtc/api/audio_codecs/audio_encoder.h"
#include "third_party/webrtc/api/audio_codecs/audio_format.h"
#include "third_party/webrtc/api/data_channel_event_observer_interface.h"
#include "third_party/webrtc/api/data_channel_interface.h"
#include "third_party/webrtc/api/dtls_transport_interface.h"
#include "third_party/webrtc/api/dtmf_sender_interface.h"
#include "third_party/webrtc/api/environment/environment_factory.h"
#include "third_party/webrtc/api/jsep.h"
#include "third_party/webrtc/api/make_ref_counted.h"
#include "third_party/webrtc/api/media_stream_interface.h"
#include "third_party/webrtc/api/media_types.h"
#include "third_party/webrtc/api/priority.h"
#include "third_party/webrtc/api/rtc_error.h"
#include "third_party/webrtc/api/rtc_event_log_output.h"
#include "third_party/webrtc/api/rtp_parameters.h"
#include "third_party/webrtc/api/rtp_receiver_interface.h"
#include "third_party/webrtc/api/rtp_sender_interface.h"
#include "third_party/webrtc/api/rtp_transceiver_direction.h"
#include "third_party/webrtc/api/rtp_transceiver_interface.h"
#include "third_party/webrtc/api/sctp_transport_interface.h"
#include "third_party/webrtc/api/set_local_description_observer_interface.h"
#include "third_party/webrtc/api/set_remote_description_observer_interface.h"
#include "third_party/webrtc/api/stats/rtc_stats_collector_callback.h"
#include "third_party/webrtc/api/stats/rtc_stats_report.h"
#include "third_party/webrtc/api/stats/rtcstats_objects.h"
#include "third_party/webrtc/api/units/timestamp.h"
#include "third_party/webrtc/api/video/encoded_image.h"
#include "third_party/webrtc/api/video/i420_buffer.h"
#include "third_party/webrtc/api/video/video_bitrate_allocation.h"
#include "third_party/webrtc/api/video/video_frame.h"
#include "third_party/webrtc/api/video/video_sink_interface.h"
#include "third_party/webrtc/api/video_codecs/sdp_video_format.h"
#include "third_party/webrtc/api/video_codecs/video_codec.h"
#include "third_party/webrtc/api/video_codecs/video_decoder.h"
#include "third_party/webrtc/api/video_codecs/video_encoder.h"
#include "third_party/webrtc/pc/session_description.h"
#include "third_party/webrtc/rtc_base/async_packet_socket.h"
#include "third_party/webrtc/rtc_base/buffer.h"
#include "third_party/webrtc/rtc_base/copy_on_write_buffer.h"
#include "third_party/webrtc/rtc_base/socket_address.h"
#include "third_party/webrtc/rtc_base/time_utils.h"

namespace rtci_chromium {

namespace {

using PeerConnectionInterface = webrtc::PeerConnectionInterface;
using DataChannelInterface = webrtc::DataChannelInterface;

// ============================================================================
// Global shared rtci Tokio runtime factory
// ============================================================================

RtciCrFactory* GetGlobalRtciFactory() {
  static RtciCrFactory* factory = rtci_cr_factory_create();
  return factory;
}

std::string LastBridgeError(std::string_view fallback) {
  const char* err = rtci_cr_last_error();
  if (err && *err != '\0') {
    return std::string(err);
  }
  return std::string(fallback);
}

std::string TakeBridgeString(char* ptr, size_t len) {
  if (!ptr) {
    return {};
  }
  std::string out(ptr, len);
  rtci_cr_string_free(ptr, len);
  return out;
}

// ============================================================================
// Enum & Configuration Conversions
// ============================================================================

std::string SerializeConfigToJson(
    const PeerConnectionInterface::RTCConfiguration& config,
    bool disable_non_proxied_udp = false) {
  base::DictValue root;
  root.Set("profile", "chrome");

  base::ListValue servers_list;
  for (const auto& server : config.servers) {
    base::DictValue server_dict;
    base::ListValue urls;
    for (const auto& u : server.urls) {
      if (!u.empty()) {
        urls.Append(u);
      }
    }
    if (urls.empty() && !server.uri.empty()) {
      urls.Append(server.uri);
    }
    if (urls.empty()) {
      continue;
    }
    server_dict.Set("urls", std::move(urls));
    if (!server.username.empty()) {
      server_dict.Set("username", server.username);
    }
    if (!server.password.empty()) {
      server_dict.Set("credential", server.password);
    }
    servers_list.Append(std::move(server_dict));
  }
  if (!servers_list.empty()) {
    root.Set("iceServers", std::move(servers_list));
  }

  if (disable_non_proxied_udp) {
    root.Set("iceTransportPolicy", "relay");
  } else {
    switch (config.type) {
      case PeerConnectionInterface::kRelay:
        root.Set("iceTransportPolicy", "relay");
        break;
      case PeerConnectionInterface::kAll:
      case PeerConnectionInterface::kNoHost:
      case PeerConnectionInterface::kNone:
        root.Set("iceTransportPolicy", "all");
        break;
    }
  }

  switch (config.bundle_policy) {
    case PeerConnectionInterface::kBundlePolicyBalanced:
      root.Set("bundlePolicy", "balanced");
      break;
    case PeerConnectionInterface::kBundlePolicyMaxBundle:
      root.Set("bundlePolicy", "max-bundle");
      break;
    case PeerConnectionInterface::kBundlePolicyMaxCompat:
      root.Set("bundlePolicy", "max-compat");
      break;
  }

  return base::WriteJson(root).value_or("{}");
}

RtciCrSdpType ToRtciSdpType(webrtc::SdpType type) {
  switch (type) {
    case webrtc::SdpType::kOffer:
      return RTCI_CR_SDP_OFFER;
    case webrtc::SdpType::kAnswer:
      return RTCI_CR_SDP_ANSWER;
    case webrtc::SdpType::kPrAnswer:
      return RTCI_CR_SDP_PRANSWER;
    case webrtc::SdpType::kRollback:
      return RTCI_CR_SDP_ROLLBACK;
  }
}

PeerConnectionInterface::SignalingState FromRtciSignalingState(
    RtciCrSignalingState state) {
  switch (state) {
    case RTCI_CR_SIGNALING_STABLE:
      return PeerConnectionInterface::kStable;
    case RTCI_CR_SIGNALING_HAVE_LOCAL_OFFER:
      return PeerConnectionInterface::kHaveLocalOffer;
    case RTCI_CR_SIGNALING_HAVE_REMOTE_OFFER:
      return PeerConnectionInterface::kHaveRemoteOffer;
    case RTCI_CR_SIGNALING_HAVE_LOCAL_PRANSWER:
      return PeerConnectionInterface::kHaveLocalPrAnswer;
    case RTCI_CR_SIGNALING_HAVE_REMOTE_PRANSWER:
      return PeerConnectionInterface::kHaveRemotePrAnswer;
    case RTCI_CR_SIGNALING_CLOSED:
      return PeerConnectionInterface::kClosed;
  }
  return PeerConnectionInterface::kStable;
}

PeerConnectionInterface::PeerConnectionState FromRtciConnectionState(
    RtciCrConnectionState state) {
  switch (state) {
    case RTCI_CR_CONN_NEW:
      return PeerConnectionInterface::PeerConnectionState::kNew;
    case RTCI_CR_CONN_CONNECTING:
      return PeerConnectionInterface::PeerConnectionState::kConnecting;
    case RTCI_CR_CONN_CONNECTED:
      return PeerConnectionInterface::PeerConnectionState::kConnected;
    case RTCI_CR_CONN_DISCONNECTED:
      return PeerConnectionInterface::PeerConnectionState::kDisconnected;
    case RTCI_CR_CONN_FAILED:
      return PeerConnectionInterface::PeerConnectionState::kFailed;
    case RTCI_CR_CONN_CLOSED:
      return PeerConnectionInterface::PeerConnectionState::kClosed;
  }
  return PeerConnectionInterface::PeerConnectionState::kNew;
}

PeerConnectionInterface::IceConnectionState FromRtciIceConnectionState(
    RtciCrIceConnectionState state) {
  switch (state) {
    case RTCI_CR_ICE_NEW:
      return PeerConnectionInterface::kIceConnectionNew;
    case RTCI_CR_ICE_CHECKING:
      return PeerConnectionInterface::kIceConnectionChecking;
    case RTCI_CR_ICE_CONNECTED:
      return PeerConnectionInterface::kIceConnectionConnected;
    case RTCI_CR_ICE_COMPLETED:
      return PeerConnectionInterface::kIceConnectionCompleted;
    case RTCI_CR_ICE_DISCONNECTED:
      return PeerConnectionInterface::kIceConnectionDisconnected;
    case RTCI_CR_ICE_FAILED:
      return PeerConnectionInterface::kIceConnectionFailed;
    case RTCI_CR_ICE_CLOSED:
      return PeerConnectionInterface::kIceConnectionClosed;
  }
  return PeerConnectionInterface::kIceConnectionNew;
}

PeerConnectionInterface::IceGatheringState FromRtciIceGatheringState(
    RtciCrIceGatheringState state) {
  switch (state) {
    case RTCI_CR_ICE_GATHERING_NEW:
      return PeerConnectionInterface::kIceGatheringNew;
    case RTCI_CR_ICE_GATHERING_GATHERING:
      return PeerConnectionInterface::kIceGatheringGathering;
    case RTCI_CR_ICE_GATHERING_COMPLETE:
      return PeerConnectionInterface::kIceGatheringComplete;
  }
  return PeerConnectionInterface::kIceGatheringNew;
}

RtciCrTransceiverDirection ToRtciDirection(
    webrtc::RtpTransceiverDirection dir) {
  switch (dir) {
    case webrtc::RtpTransceiverDirection::kSendRecv:
      return RTCI_CR_DIR_SENDRECV;
    case webrtc::RtpTransceiverDirection::kSendOnly:
      return RTCI_CR_DIR_SENDONLY;
    case webrtc::RtpTransceiverDirection::kRecvOnly:
      return RTCI_CR_DIR_RECVONLY;
    case webrtc::RtpTransceiverDirection::kInactive:
    case webrtc::RtpTransceiverDirection::kStopped:
      return RTCI_CR_DIR_INACTIVE;
  }
}

webrtc::RTCError StatusToRtcError(RtciCrStatus status,
                                  std::string_view context) {
  if (status == RTCI_CR_OK) {
    return webrtc::RTCError::OK();
  }
  webrtc::RTCErrorType type = webrtc::RTCErrorType::INTERNAL_ERROR;
  switch (status) {
    case RTCI_CR_OK:
      return webrtc::RTCError::OK();
    case RTCI_CR_ERR_NULL:
    case RTCI_CR_ERR_INVALID_ARG:
      type = webrtc::RTCErrorType::INVALID_PARAMETER;
      break;
    case RTCI_CR_ERR_CLOSED:
      type = webrtc::RTCErrorType::INVALID_STATE;
      break;
    case RTCI_CR_ERR_PROTOCOL:
      type = webrtc::RTCErrorType::INTERNAL_ERROR;
      break;
    case RTCI_CR_ERR_NOT_FOUND:
      type = webrtc::RTCErrorType::INVALID_PARAMETER;
      break;
    case RTCI_CR_ERR_INTERNAL:
    case RTCI_CR_ERR_PANIC:
      type = webrtc::RTCErrorType::INTERNAL_ERROR;
      break;
  }
  return webrtc::RTCError(type, LastBridgeError(context));
}

// ============================================================================
// JSON -> webrtc::RTCStatsReport Marshaling
// ============================================================================

std::string ToLowerAscii(std::string_view input) {
  std::string out(input);
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::optional<std::string> GetOptionalString(const base::DictValue& dict,
                                             std::string_view key) {
  const std::string* v = dict.FindString(key);
  if (!v || v->empty()) {
    return std::nullopt;
  }
  return *v;
}

std::optional<double> GetOptionalDouble(const base::DictValue& dict,
                                        std::string_view key) {
  return dict.FindDouble(key);
}

std::optional<uint64_t> GetOptionalUint64(const base::DictValue& dict,
                                          std::string_view key) {
  if (auto d = dict.FindDouble(key); d.has_value() && *d >= 0.0) {
    return static_cast<uint64_t>(*d);
  }
  return std::nullopt;
}

std::optional<uint32_t> GetOptionalUint32(const base::DictValue& dict,
                                          std::string_view key) {
  if (auto d = dict.FindDouble(key); d.has_value() && *d >= 0.0) {
    return static_cast<uint32_t>(*d);
  }
  return std::nullopt;
}

std::optional<int32_t> GetOptionalInt32(const base::DictValue& dict,
                                        std::string_view key) {
  if (auto d = dict.FindDouble(key); d.has_value()) {
    return static_cast<int32_t>(*d);
  }
  return std::nullopt;
}

std::optional<bool> GetOptionalBool(const base::DictValue& dict,
                                    std::string_view key) {
  return dict.FindBool(key);
}

// Validates enum values against the exact W3C WebIDL strings that Blink's
// `SET_STAT_ENUM` expects (an unrecognized string would crash `.value()`).
std::optional<std::string> ValidateEnum(
    const std::optional<std::string>& raw,
    std::initializer_list<std::string_view> allowed) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  std::string lower = ToLowerAscii(*raw);
  for (std::string_view a : allowed) {
    if (lower == a) {
      return std::string(a);
    }
  }
  return std::nullopt;
}

// Maps `rtci`'s `tlsGroup` name (or numeric code) to the IANA TLS NamedGroup
// uint16 codepoint expected by `webrtc::RTCTransportStats::tls_group`.
std::optional<uint32_t> ParseTlsGroupCodepoint(const base::DictValue& dict) {
  if (auto n = GetOptionalUint32(dict, "tlsGroup"); n.has_value()) {
    return *n & 0xFFFFu;
  }
  const std::string* s = dict.FindString("tlsGroup");
  if (!s || s->empty()) {
    return std::nullopt;
  }
  std::string lower = ToLowerAscii(*s);
  if (lower == "x25519mlkem768") {
    return 0x11ECu;  // 4588 - IANA X25519MLKEM768
  }
  if (lower == "secp256r1mlkem768") {
    return 0x11EDu;  // 4589 - IANA SecP256r1MLKEM768
  }
  if (lower == "secp384r1mlkem1024") {
    return 0x11EEu;  // 4590 - IANA SecP384r1MLKEM1024
  }
  if (lower == "x25519") {
    return 0x001Du;  // 29
  }
  if (lower == "secp256r1" || lower == "p-256" || lower == "p256") {
    return 0x0017u;  // 23
  }
  if (lower == "secp384r1" || lower == "p-384" || lower == "p384") {
    return 0x0018u;  // 24
  }
  if (lower == "secp521r1" || lower == "p-521" || lower == "p521") {
    return 0x0019u;  // 25
  }
  uint32_t parsed = 0;
  if (base::StringToUint(*s, &parsed)) {
    return parsed & 0xFFFFu;
  }
  if (lower.rfind("0x", 0) == 0 && base::HexStringToUInt(*s, &parsed)) {
    return parsed & 0xFFFFu;
  }
  return std::nullopt;
}

webrtc::Timestamp ExtractTimestamp(const base::DictValue& dict,
                                   webrtc::Timestamp fallback) {
  if (auto ms = dict.FindDouble("timestamp");
      ms.has_value() && std::isfinite(*ms) && *ms > 0.0) {
    return webrtc::Timestamp::Micros(static_cast<int64_t>(*ms * 1000.0));
  }
  return fallback;
}

webrtc::scoped_refptr<webrtc::RTCStatsReport> ParseStatsReportFromJson(
    std::string_view json_text) {
  const webrtc::Timestamp now = webrtc::Timestamp::Micros(webrtc::TimeMicros());
  auto report = webrtc::RTCStatsReport::Create(now);

  std::optional<base::DictValue> root =
      base::JSONReader::ReadDict(json_text, base::JSON_PARSE_RFC);
  if (!root.has_value()) {
    return report;
  }

  for (const auto [key, value] : *root) {
    const base::DictValue* entry = value.GetIfDict();
    if (!entry) {
      continue;
    }
    const std::string* type_ptr = entry->FindString("type");
    if (!type_ptr) {
      continue;
    }
    const std::string id =
        GetOptionalString(*entry, "id").value_or(std::string(key));
    const webrtc::Timestamp ts = ExtractTimestamp(*entry, now);
    const std::string& type = *type_ptr;

    if (type == "peer-connection") {
      auto stats = std::make_unique<webrtc::RTCPeerConnectionStats>(id, ts);
      stats->data_channels_opened =
          GetOptionalUint32(*entry, "dataChannelsOpened");
      stats->data_channels_closed =
          GetOptionalUint32(*entry, "dataChannelsClosed");
      report->AddStats(std::move(stats));
    } else if (type == "transport") {
      auto stats = std::make_unique<webrtc::RTCTransportStats>(id, ts);
      stats->packets_sent = GetOptionalUint64(*entry, "packetsSent");
      stats->packets_received = GetOptionalUint64(*entry, "packetsReceived");
      stats->bytes_sent = GetOptionalUint64(*entry, "bytesSent");
      stats->bytes_received = GetOptionalUint64(*entry, "bytesReceived");
      stats->ice_role =
          ValidateEnum(GetOptionalString(*entry, "iceRole"),
                       {"unknown", "controlling", "controlled"});
      stats->ice_local_username_fragment =
          GetOptionalString(*entry, "iceLocalUsernameFragment");
      stats->dtls_state =
          ValidateEnum(GetOptionalString(*entry, "dtlsState"),
                       {"new", "connecting", "connected", "closed", "failed"});
      stats->ice_state = ValidateEnum(
          GetOptionalString(*entry, "iceState"),
          {"new", "checking", "connected", "completed", "disconnected",
           "failed", "closed"});
      stats->selected_candidate_pair_id =
          GetOptionalString(*entry, "selectedCandidatePairId");
      stats->local_certificate_id =
          GetOptionalString(*entry, "localCertificateId");
      stats->remote_certificate_id =
          GetOptionalString(*entry, "remoteCertificateId");
      stats->tls_version = GetOptionalString(*entry, "tlsVersion");
      stats->tls_group = ParseTlsGroupCodepoint(*entry);
      stats->dtls_cipher = GetOptionalString(*entry, "dtlsCipher");
      stats->dtls_role = ValidateEnum(GetOptionalString(*entry, "dtlsRole"),
                                      {"client", "server", "unknown"});
      stats->srtp_cipher = GetOptionalString(*entry, "srtpCipher");
      stats->selected_candidate_pair_changes =
          GetOptionalUint32(*entry, "selectedCandidatePairChanges");
      if (auto sent = GetOptionalInt32(*entry, "ccfbMessagesSent");
          sent.has_value()) {
        stats->ccfb_messages_sent = *sent;
      }
      if (auto recv = GetOptionalInt32(*entry, "ccfbMessagesReceived");
          recv.has_value()) {
        stats->ccfb_messages_received = *recv;
      }
      report->AddStats(std::move(stats));
    } else if (type == "data-channel") {
      auto stats = std::make_unique<webrtc::RTCDataChannelStats>(id, ts);
      stats->label = GetOptionalString(*entry, "label");
      if (const std::string* proto = entry->FindString("protocol")) {
        stats->protocol = *proto;
      }
      stats->data_channel_identifier =
          GetOptionalInt32(*entry, "dataChannelIdentifier");
      stats->state = ValidateEnum(GetOptionalString(*entry, "state"),
                                  {"connecting", "open", "closing", "closed"});
      stats->messages_sent = GetOptionalUint32(*entry, "messagesSent");
      stats->bytes_sent = GetOptionalUint64(*entry, "bytesSent");
      stats->messages_received = GetOptionalUint32(*entry, "messagesReceived");
      stats->bytes_received = GetOptionalUint64(*entry, "bytesReceived");
      report->AddStats(std::move(stats));
    } else if (type == "candidate-pair") {
      auto stats = std::make_unique<webrtc::RTCIceCandidatePairStats>(id, ts);
      stats->transport_id = GetOptionalString(*entry, "transportId");
      stats->local_candidate_id = GetOptionalString(*entry, "localCandidateId");
      stats->remote_candidate_id =
          GetOptionalString(*entry, "remoteCandidateId");
      auto raw_state = GetOptionalString(*entry, "state");
      if (raw_state.has_value() && ToLowerAscii(*raw_state) == "inprogress") {
        raw_state = "in-progress";
      }
      stats->state =
          ValidateEnum(raw_state,
                       {"frozen", "waiting", "in-progress", "failed",
                        "succeeded"});
      stats->priority = GetOptionalUint64(*entry, "priority");
      stats->nominated = GetOptionalBool(*entry, "nominated");
      stats->packets_sent = GetOptionalUint64(*entry, "packetsSent");
      stats->packets_received = GetOptionalUint64(*entry, "packetsReceived");
      stats->bytes_sent = GetOptionalUint64(*entry, "bytesSent");
      stats->bytes_received = GetOptionalUint64(*entry, "bytesReceived");
      stats->total_round_trip_time =
          GetOptionalDouble(*entry, "totalRoundTripTime");
      stats->current_round_trip_time =
          GetOptionalDouble(*entry, "currentRoundTripTime");
      stats->available_outgoing_bitrate =
          GetOptionalDouble(*entry, "availableOutgoingBitrate");
      stats->available_incoming_bitrate =
          GetOptionalDouble(*entry, "availableIncomingBitrate");
      stats->requests_received = GetOptionalUint64(*entry, "requestsReceived");
      stats->requests_sent = GetOptionalUint64(*entry, "requestsSent");
      stats->responses_received =
          GetOptionalUint64(*entry, "responsesReceived");
      stats->responses_sent = GetOptionalUint64(*entry, "responsesSent");
      stats->consent_requests_sent =
          GetOptionalUint64(*entry, "consentRequestsSent");
      stats->packets_discarded_on_send =
          GetOptionalUint64(*entry, "packetsDiscardedOnSend");
      stats->bytes_discarded_on_send =
          GetOptionalUint64(*entry, "bytesDiscardedOnSend");
      stats->last_packet_received_timestamp =
          GetOptionalDouble(*entry, "lastPacketReceivedTimestamp");
      stats->last_packet_sent_timestamp =
          GetOptionalDouble(*entry, "lastPacketSentTimestamp");
      report->AddStats(std::move(stats));
    } else if (type == "local-candidate" || type == "remote-candidate") {
      std::unique_ptr<webrtc::RTCIceCandidateStats> stats;
      if (type == "local-candidate") {
        stats = std::make_unique<webrtc::RTCLocalIceCandidateStats>(id, ts);
      } else {
        stats = std::make_unique<webrtc::RTCRemoteIceCandidateStats>(id, ts);
      }
      stats->transport_id = GetOptionalString(*entry, "transportId");
      stats->address = GetOptionalString(*entry, "address");
      stats->ip = stats->address;
      stats->port = GetOptionalInt32(*entry, "port");
      stats->protocol = GetOptionalString(*entry, "protocol");
      stats->candidate_type =
          ValidateEnum(GetOptionalString(*entry, "candidateType"),
                       {"host", "srflx", "prflx", "relay"});
      stats->priority = GetOptionalInt32(*entry, "priority");
      stats->url = GetOptionalString(*entry, "url");
      stats->relay_protocol =
          ValidateEnum(GetOptionalString(*entry, "relayProtocol"),
                       {"udp", "tcp", "tls"});
      stats->foundation = GetOptionalString(*entry, "foundation");
      stats->related_address = GetOptionalString(*entry, "relatedAddress");
      stats->related_port = GetOptionalInt32(*entry, "relatedPort");
      stats->username_fragment = GetOptionalString(*entry, "usernameFragment");
      stats->tcp_type = ValidateEnum(GetOptionalString(*entry, "tcpType"),
                                     {"active", "passive", "so"});
      stats->network_type = ValidateEnum(
          GetOptionalString(*entry, "networkType"),
          {"bluetooth", "cellular", "ethernet", "wifi", "wimax", "vpn",
           "unknown"});
      report->AddStats(std::move(stats));
    } else if (type == "certificate") {
      auto stats = std::make_unique<webrtc::RTCCertificateStats>(id, ts);
      stats->fingerprint = GetOptionalString(*entry, "fingerprint");
      stats->fingerprint_algorithm =
          GetOptionalString(*entry, "fingerprintAlgorithm");
      stats->base64_certificate =
          GetOptionalString(*entry, "base64Certificate");
      stats->issuer_certificate_id =
          GetOptionalString(*entry, "issuerCertificateId");
      report->AddStats(std::move(stats));
    } else if (type == "codec") {
      auto stats = std::make_unique<webrtc::RTCCodecStats>(id, ts);
      stats->transport_id = GetOptionalString(*entry, "transportId");
      stats->payload_type = GetOptionalUint32(*entry, "payloadType");
      stats->mime_type = GetOptionalString(*entry, "mimeType");
      stats->clock_rate = GetOptionalUint32(*entry, "clockRate");
      stats->channels = GetOptionalUint32(*entry, "channels");
      stats->sdp_fmtp_line = GetOptionalString(*entry, "sdpFmtpLine");
      report->AddStats(std::move(stats));
    } else if (type == "inbound-rtp") {
      auto stats = std::make_unique<webrtc::RTCInboundRtpStreamStats>(id, ts);
      stats->ssrc = GetOptionalUint32(*entry, "ssrc");
      stats->kind = GetOptionalString(*entry, "kind");
      stats->transport_id = GetOptionalString(*entry, "transportId");
      stats->codec_id = GetOptionalString(*entry, "codecId");
      stats->mid = GetOptionalString(*entry, "mid");
      stats->packets_received = GetOptionalUint32(*entry, "packetsReceived");
      stats->bytes_received = GetOptionalUint64(*entry, "bytesReceived");
      stats->packets_lost = GetOptionalInt32(*entry, "packetsLost");
      stats->jitter = GetOptionalDouble(*entry, "jitter");
      stats->frames_received = GetOptionalUint32(*entry, "framesReceived");
      stats->frames_decoded = GetOptionalUint32(*entry, "framesDecoded");
      stats->key_frames_decoded = GetOptionalUint32(*entry, "keyFramesDecoded");
      stats->frame_width = GetOptionalUint32(*entry, "frameWidth");
      stats->frame_height = GetOptionalUint32(*entry, "frameHeight");
      stats->frames_per_second = GetOptionalDouble(*entry, "framesPerSecond");
      stats->total_decode_time = GetOptionalDouble(*entry, "totalDecodeTime");
      report->AddStats(std::move(stats));
    } else if (type == "outbound-rtp") {
      auto stats = std::make_unique<webrtc::RTCOutboundRtpStreamStats>(id, ts);
      stats->ssrc = GetOptionalUint32(*entry, "ssrc");
      stats->kind = GetOptionalString(*entry, "kind");
      stats->transport_id = GetOptionalString(*entry, "transportId");
      stats->codec_id = GetOptionalString(*entry, "codecId");
      stats->mid = GetOptionalString(*entry, "mid");
      stats->packets_sent = GetOptionalUint64(*entry, "packetsSent");
      stats->bytes_sent = GetOptionalUint64(*entry, "bytesSent");
      stats->active = GetOptionalBool(*entry, "active");
      stats->frames_encoded = GetOptionalUint32(*entry, "framesEncoded");
      stats->key_frames_encoded =
          GetOptionalUint32(*entry, "keyFramesEncoded");
      stats->frames_sent = GetOptionalUint32(*entry, "framesSent");
      stats->frame_width = GetOptionalUint32(*entry, "frameWidth");
      stats->frame_height = GetOptionalUint32(*entry, "frameHeight");
      stats->frames_per_second = GetOptionalDouble(*entry, "framesPerSecond");
      stats->total_encode_time = GetOptionalDouble(*entry, "totalEncodeTime");
      report->AddStats(std::move(stats));
    }
  }

  return report;
}

// ============================================================================
// Shared Bridge Handle (decouples DataChannel lifetime from PeerConnection)
// ============================================================================

struct SharedBridgeHandle {
  std::mutex mutex;
  RtciCrPeerConnection* pc = nullptr;
  bool closed = false;
  std::atomic<bool> connected{false};
};

// ============================================================================
// Chromium P2PSocketManager Broker (`IpcPacketSocketFactory` + `IpcNetworkManager`)
// ============================================================================

class RtciChromiumSocketBroker {
 public:
  RtciChromiumSocketBroker(webrtc::Thread* network_thread,
                           webrtc::PacketSocketFactory* socket_factory,
                           webrtc::NetworkManager* network_manager,
                           webrtc::Environment env,
                           bool default_public_interface_only = false)
      : network_thread_(network_thread),
        socket_factory_(socket_factory),
        network_manager_(network_manager),
        env_(std::move(env)),
        default_public_interface_only_(default_public_interface_only) {
    if (network_thread_ && network_manager_) {
      network_thread_->PostTask([nm = network_manager_]() {
        nm->StartUpdating();
      });
    }
  }

  ~RtciChromiumSocketBroker() {
    CloseAll();
    if (network_thread_ && network_manager_) {
      network_thread_->PostTask([nm = network_manager_]() {
        nm->StopUpdating();
      });
    }
  }

  RtciCrSocketOps BuildSocketOps() const {
    RtciCrSocketOps ops{};
    ops.udp_bind = &StaticUdpBind;
    ops.udp_send_to = &StaticUdpSendTo;
    ops.udp_close = &StaticUdpClose;
    ops.get_interfaces = &StaticGetInterfaces;
    ops.resolve_host = &StaticResolveHost;
    return ops;
  }

  void CloseAll() {
    if (!network_thread_) {
      return;
    }
    auto close_task = [this]() {
      std::unordered_map<int64_t, std::unique_ptr<SocketEntry>> to_close;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        to_close.swap(sockets_);
      }
      for (auto& [id, entry] : to_close) {
        entry->closed.store(true, std::memory_order_release);
        if (entry->socket) {
          entry->socket->DeregisterReceivedPacketCallback();
          entry->socket->UnsubscribeAddressReady(entry.get());
          entry->socket->UnsubscribeCloseEvent(entry.get());
          entry->socket->Close();
        }
      }
      to_close.clear();
    };
    if (network_thread_->IsCurrent()) {
      close_task();
    } else {
      base::WaitableEvent done;
      network_thread_->PostTask([&]() {
        close_task();
        done.Signal();
      });
      done.TimedWait(base::Seconds(2));
    }
  }

 private:
  struct SocketEntry {
    std::unique_ptr<webrtc::AsyncPacketSocket> socket;
    RtciCrUdpRecvCallback on_recv = nullptr;
    void* rust_socket_ctx = nullptr;
    std::atomic<bool> closed{false};
  };

  int64_t UdpBind(const char* local_ip,
                  uint16_t local_port,
                  RtciCrUdpRecvCallback on_recv,
                  void* rust_socket_ctx,
                  char* out_bound_ip,
                  size_t out_bound_ip_cap,
                  uint16_t* out_bound_port) {
    if (!network_thread_ || !socket_factory_ || !local_ip || !out_bound_ip ||
        out_bound_ip_cap == 0 || !out_bound_port) {
      return -1;
    }
    struct BindState {
      std::mutex mutex;
      webrtc::SocketAddress bound_addr;
      bool bind_ok = false;
      int64_t assigned_id = -1;
      base::WaitableEvent done;
    };
    auto bind_state = std::make_shared<BindState>();
    const std::string ip_str(local_ip);

    auto do_bind = [this, ip_str, local_port, on_recv, rust_socket_ctx,
                    bind_state]() {
      webrtc::SocketAddress local_addr(ip_str, local_port);
      auto sock = socket_factory_->CreateUdpSocket(env_, local_addr, 0, 0);
      if (!sock) {
        bind_state->done.Signal();
        return;
      }

      auto entry = std::make_unique<SocketEntry>();
      entry->on_recv = on_recv;
      entry->rust_socket_ctx = rust_socket_ctx;
      SocketEntry* raw_entry = entry.get();

      sock->RegisterReceivedPacketCallback(
          [raw_entry](webrtc::AsyncPacketSocket* /*s*/,
                      const webrtc::ReceivedIpPacket& pkt) {
            if (raw_entry->closed.load(std::memory_order_acquire) ||
                !raw_entry->on_recv) {
              return;
            }
            const std::string src_ip = pkt.source_address().ipaddr().ToString();
            const uint16_t src_port = pkt.source_address().port();
            const std::span<const uint8_t> payload = pkt.payload();
            int8_t ecn = -1;
            switch (pkt.ecn()) {
              case webrtc::EcnMarking::kNotEct:
                ecn = 0;
                break;
              case webrtc::EcnMarking::kEct1:
                ecn = 1;
                break;
              case webrtc::EcnMarking::kEct0:
                ecn = 2;
                break;
              case webrtc::EcnMarking::kCe:
                ecn = 3;
                break;
            }
            raw_entry->on_recv(raw_entry->rust_socket_ctx, src_ip.c_str(),
                               src_port, payload.data(), payload.size(), ecn);
          });

      const int64_t id = next_socket_id_.fetch_add(1, std::memory_order_acq_rel);
      const bool already_bound =
          (sock->GetState() == webrtc::AsyncPacketSocket::STATE_BOUND &&
           sock->GetLocalAddress().port() != 0);
      if (already_bound) {
        {
          std::lock_guard<std::mutex> lock(bind_state->mutex);
          bind_state->bound_addr = sock->GetLocalAddress();
          bind_state->bind_ok = true;
          bind_state->assigned_id = id;
        }
        entry->socket = std::move(sock);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          sockets_[id] = std::move(entry);
        }
        bind_state->done.Signal();
        return;
      }

      // Async Mojo P2PSocketManager::CreateSocket bind: wake immediately on
      // either AddressReady (success) OR CloseEvent (asynchronous bind error).
      sock->SubscribeAddressReady(
          raw_entry, [id, bind_state](webrtc::AsyncPacketSocket* /*s*/,
                                      const webrtc::SocketAddress& a) {
            {
              std::lock_guard<std::mutex> lock(bind_state->mutex);
              bind_state->bound_addr = a;
              bind_state->bind_ok = (a.port() != 0);
              bind_state->assigned_id = id;
            }
            bind_state->done.Signal();
          });
      sock->SubscribeCloseEvent(
          raw_entry, [bind_state](webrtc::AsyncPacketSocket* /*s*/, int /*err*/) {
            bind_state->done.Signal();
          });

      entry->socket = std::move(sock);
      {
        std::lock_guard<std::mutex> lock(mutex_);
        sockets_[id] = std::move(entry);
      }
      {
        std::lock_guard<std::mutex> lock(bind_state->mutex);
        bind_state->assigned_id = id;
      }
    };

    if (network_thread_->IsCurrent()) {
      do_bind();
    } else {
      network_thread_->PostTask(std::move(do_bind));
      bind_state->done.TimedWait(base::Seconds(2));
    }

    bool bind_ok = false;
    int64_t assigned_id = -1;
    webrtc::SocketAddress bound_addr;
    {
      std::lock_guard<std::mutex> lock(bind_state->mutex);
      bind_ok = bind_state->bind_ok;
      assigned_id = bind_state->assigned_id;
      bound_addr = bind_state->bound_addr;
    }

    if (!bind_ok || assigned_id < 0) {
      if (assigned_id >= 0) {
        UdpClose(assigned_id);
      }
      return -1;
    }

    const std::string bound_ip = bound_addr.ipaddr().ToString();
    const size_t copy_len =
        std::min(bound_ip.size(), out_bound_ip_cap - 1);
    std::memcpy(out_bound_ip, bound_ip.data(), copy_len);
    out_bound_ip[copy_len] = '\0';
    *out_bound_port = bound_addr.port();
    return assigned_id;
  }

  int32_t UdpSendTo(int64_t socket_id,
                    const char* dst_ip,
                    uint16_t dst_port,
                    const uint8_t* data,
                    size_t len,
                    uint8_t traffic_class) {
    if (!network_thread_ || !dst_ip || (len > 0 && !data)) {
      return -1;
    }
    std::string ip_copy(dst_ip);
    std::vector<uint8_t> buf;
    if (len > 0) {
      buf.assign(data, data + len);
    }
    auto send_task = [this, socket_id, ip_copy = std::move(ip_copy), dst_port,
                      buf = std::move(buf), traffic_class]() {
      webrtc::AsyncPacketSocket* sock = nullptr;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sockets_.find(socket_id);
        if (it != sockets_.end() && it->second &&
            !it->second->closed.load(std::memory_order_acquire)) {
          sock = it->second->socket.get();
        }
      }
      if (!sock) {
        return;
      }
      webrtc::SocketAddress dst(ip_copy, dst_port);
      webrtc::AsyncSocketPacketOptions opts;
      const uint8_t dscp = traffic_class >> 2;
      if (dscp != 0) {
        opts.dscp = static_cast<webrtc::DiffServCodePoint>(dscp);
      }
      opts.ect_1 = ((traffic_class & 0x03) == 0x01);
      sock->SendTo(buf.data(), buf.size(), dst, opts);
    };
    if (network_thread_->IsCurrent()) {
      send_task();
    } else {
      network_thread_->PostTask(std::move(send_task));
    }
    return static_cast<int32_t>(len);
  }

  void UdpClose(int64_t socket_id) {
    if (!network_thread_) {
      return;
    }
    auto close_one = [this, socket_id]() {
      std::unique_ptr<SocketEntry> entry;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sockets_.find(socket_id);
        if (it != sockets_.end()) {
          entry = std::move(it->second);
          sockets_.erase(it);
        }
      }
      if (entry) {
        entry->closed.store(true, std::memory_order_release);
        if (entry->socket) {
          entry->socket->DeregisterReceivedPacketCallback();
          entry->socket->UnsubscribeAddressReady(entry.get());
          entry->socket->UnsubscribeCloseEvent(entry.get());
          entry->socket->Close();
        }
      }
    };
    if (network_thread_->IsCurrent()) {
      close_one();
    } else {
      base::WaitableEvent done;
      network_thread_->PostTask([&]() {
        close_one();
        done.Signal();
      });
      done.TimedWait(base::Seconds(2));
    }
  }

  int32_t GetInterfaces(RtciCrInterfaceCallback on_iface, void* rust_ctx) {
    if (!network_thread_ || !network_manager_ || !on_iface) {
      return 0;
    }
    struct IfaceInfo {
      std::string name;
      std::string ip;
      int32_t prefix_len;
    };
    std::vector<IfaceInfo> results;
    auto collect = [&]() {
      const auto nets = network_manager_->GetNetworks();
      // Prefer a single primary default-route address (IPv4 first, IPv6
      // fallback on IPv6-only hosts) so each PeerConnection opens 1 sandboxed
      // Mojo P2PSocket instead of 2+, halving per-PC IPC + RecvSlab RSS.
      webrtc::IPAddress default_ip;
      bool have_default =
          network_manager_->GetDefaultLocalAddress(AF_INET, &default_ip) &&
          !default_ip.IsNil();
      if (!have_default) {
        have_default =
            network_manager_->GetDefaultLocalAddress(AF_INET6, &default_ip) &&
            !default_ip.IsNil();
      }
      auto is_private_lan_ip = [](const std::string& ip_s) -> bool {
        if (ip_s.rfind("10.", 0) == 0 || ip_s.rfind("192.168.", 0) == 0 ||
            ip_s.rfind("169.254.", 0) == 0 || ip_s.rfind("fc", 0) == 0 ||
            ip_s.rfind("fd", 0) == 0 || ip_s.rfind("FC", 0) == 0 ||
            ip_s.rfind("FD", 0) == 0) {
          return true;
        }
        if (ip_s.rfind("172.", 0) == 0) {
          const size_t dot = ip_s.find('.', 4);
          if (dot != std::string::npos) {
            const int second = std::atoi(ip_s.substr(4, dot - 4).c_str());
            if (second >= 16 && second <= 31) {
              return true;
            }
          }
        }
        return false;
      };
      if (have_default) {
        const std::string ip_str = default_ip.ToString();
        if (!ip_str.empty() && ip_str != "0.0.0.0" && ip_str != "::" &&
            ip_str.rfind("fe80:", 0) != 0 && ip_str.rfind("FE80:", 0) != 0 &&
            (!default_public_interface_only_ || !is_private_lan_ip(ip_str))) {
          std::string iface_name = "default0";
          int32_t prefix_len = (default_ip.family() == AF_INET6) ? 64 : 24;
          for (const webrtc::Network* net : nets) {
            if (net && net->GetBestIP() == default_ip) {
              iface_name = net->name();
              prefix_len = static_cast<int32_t>(net->prefix_length());
              break;
            }
          }
          results.push_back(IfaceInfo{std::move(iface_name), ip_str, prefix_len});
          return;
        }
      }
      // Fallback: pick first non-link-local IPv4 interface, else first IPv6.
      std::optional<IfaceInfo> first_v4;
      std::optional<IfaceInfo> first_v6;
      for (const webrtc::Network* net : nets) {
        if (!net) {
          continue;
        }
        const webrtc::IPAddress ip = net->GetBestIP();
        if (ip.IsNil()) {
          continue;
        }
        const std::string ip_str = ip.ToString();
        if (ip_str.empty() || ip_str == "0.0.0.0" || ip_str == "::" ||
            ip_str.rfind("fe80:", 0) == 0 || ip_str.rfind("FE80:", 0) == 0 ||
            (default_public_interface_only_ && is_private_lan_ip(ip_str))) {
          continue;
        }
        IfaceInfo info{net->name(), ip_str,
                       static_cast<int32_t>(net->prefix_length())};
        if (ip.family() == AF_INET && !first_v4) {
          first_v4 = std::move(info);
        } else if (ip.family() == AF_INET6 && !first_v6) {
          first_v6 = std::move(info);
        }
      }
      if (first_v4) {
        results.push_back(std::move(*first_v4));
      } else if (first_v6) {
        results.push_back(std::move(*first_v6));
      }
    };
    // Wait briefly (up to 150ms) if IpcNetworkManager hasn't received its
    // initial Mojo network list from the browser yet, preventing split-brain
    // where pc1 falls back to 127.0.0.1 while pc2 gets LAN IPs 2ms later.
    for (int attempt = 0; attempt < 15; ++attempt) {
      results.clear();
      if (network_thread_->IsCurrent()) {
        collect();
        break;
      }
      base::WaitableEvent done;
      network_thread_->PostTask([&]() {
        collect();
        done.Signal();
      });
      done.TimedWait(base::Seconds(1));
      if (!results.empty()) {
        break;
      }
      base::PlatformThread::Sleep(base::Milliseconds(10));
    }
    for (const auto& iface : results) {
      on_iface(rust_ctx, iface.name.c_str(), iface.ip.c_str(),
               iface.prefix_len);
    }
    return static_cast<int32_t>(results.size());
  }

  int32_t ResolveHost(const char* host,
                      uint16_t port,
                      RtciCrResolveCallback on_addr,
                      void* rust_ctx) {
    if (!network_thread_ || !socket_factory_ || !host || !on_addr) {
      return -1;
    }
    const std::string host_str(host);
    std::vector<std::string> resolved_ips;
    auto done = std::make_shared<base::WaitableEvent>();
    auto resolver_holder =
        std::make_shared<std::unique_ptr<webrtc::AsyncDnsResolverInterface>>();

    auto do_resolve = [&, done, resolver_holder]() {
      *resolver_holder = socket_factory_->CreateAsyncDnsResolver();
      if (!*resolver_holder) {
        done->Signal();
        return;
      }
      webrtc::SocketAddress query(host_str, port);
      (*resolver_holder)->Start(query, [&, done, resolver_holder]() {
        if (*resolver_holder) {
          webrtc::SocketAddress out;
          if ((*resolver_holder)->result().GetResolvedAddress(AF_INET, &out)) {
            resolved_ips.push_back(out.ipaddr().ToString());
          }
          if ((*resolver_holder)->result().GetResolvedAddress(AF_INET6, &out)) {
            resolved_ips.push_back(out.ipaddr().ToString());
          }
          resolver_holder->reset();
        }
        done->Signal();
      });
    };

    if (network_thread_->IsCurrent()) {
      do_resolve();
    } else {
      network_thread_->PostTask(std::move(do_resolve));
      done->TimedWait(base::Seconds(3));
    }

    for (const auto& ip : resolved_ips) {
      on_addr(rust_ctx, ip.c_str(), port);
    }
    return static_cast<int32_t>(resolved_ips.size());
  }

  static int64_t StaticUdpBind(void* broker_ud,
                               const char* local_ip,
                               uint16_t local_port,
                               RtciCrUdpRecvCallback on_recv,
                               void* rust_socket_ctx,
                               char* out_bound_ip,
                               size_t out_bound_ip_cap,
                               uint16_t* out_bound_port) {
    auto* self = static_cast<RtciChromiumSocketBroker*>(broker_ud);
    return self ? self->UdpBind(local_ip, local_port, on_recv, rust_socket_ctx,
                                out_bound_ip, out_bound_ip_cap, out_bound_port)
                : -1;
  }

  static int32_t StaticUdpSendTo(void* broker_ud,
                                 int64_t socket_id,
                                 const char* dst_ip,
                                 uint16_t dst_port,
                                 const uint8_t* data,
                                 size_t len,
                                 uint8_t traffic_class) {
    auto* self = static_cast<RtciChromiumSocketBroker*>(broker_ud);
    return self ? self->UdpSendTo(socket_id, dst_ip, dst_port, data, len,
                                  traffic_class)
                : -1;
  }

  static void StaticUdpClose(void* broker_ud, int64_t socket_id) {
    auto* self = static_cast<RtciChromiumSocketBroker*>(broker_ud);
    if (self) {
      self->UdpClose(socket_id);
    }
  }

  static int32_t StaticGetInterfaces(void* broker_ud,
                                     RtciCrInterfaceCallback on_iface,
                                     void* rust_ctx) {
    auto* self = static_cast<RtciChromiumSocketBroker*>(broker_ud);
    return self ? self->GetInterfaces(on_iface, rust_ctx) : -1;
  }

  static int32_t StaticResolveHost(void* broker_ud,
                                   const char* host,
                                   uint16_t port,
                                   RtciCrResolveCallback on_addr,
                                   void* rust_ctx) {
    auto* self = static_cast<RtciChromiumSocketBroker*>(broker_ud);
    return self ? self->ResolveHost(host, port, on_addr, rust_ctx) : -1;
  }

  webrtc::Thread* const network_thread_;
  webrtc::PacketSocketFactory* const socket_factory_;
  webrtc::NetworkManager* const network_manager_;
  webrtc::Environment env_;
  const bool default_public_interface_only_ = false;

  std::mutex mutex_;
  std::atomic<int64_t> next_socket_id_{1};
  std::unordered_map<int64_t, std::unique_ptr<SocketEntry>> sockets_;
};

// ============================================================================
// RtciWebRtcDataChannel (webrtc::DataChannelInterface)
// ============================================================================

class RtciWebRtcDataChannel : public webrtc::DataChannelInterface {
 public:
  RtciWebRtcDataChannel(std::shared_ptr<SharedBridgeHandle> bridge,
                        uint32_t dc_id,
                        std::string label,
                        const webrtc::DataChannelInit& init,
                        DataState initial_state)
      : bridge_(std::move(bridge)),
        dc_id_(dc_id),
        label_(std::move(label)),
        init_(init),
        state_(initial_state) {}

  ~RtciWebRtcDataChannel() override = default;

  void RegisterObserver(webrtc::DataChannelObserver* observer) override {
    std::vector<webrtc::DataBuffer> queued;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      observer_ = observer;
      if (observer_) {
        queued.swap(pending_messages_);
      }
    }
    if (observer) {
      // Blink checks `max_message_size_.has_value()` on every `dc.send()`.
      observer->OnMaxMessageSize(262144);
      for (const auto& msg : queued) {
        observer->OnMessage(msg);
      }
    }
  }

  void UnregisterObserver() override {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = nullptr;
  }

  std::string label() const override { return label_; }

  bool reliable() const override {
    return !init_.maxRetransmits.has_value() &&
           !init_.maxRetransmitTime.has_value();
  }

  bool ordered() const override { return init_.ordered; }

  std::optional<int> maxRetransmitsOpt() const override {
    return init_.maxRetransmits;
  }

  std::optional<int> maxPacketLifeTime() const override {
    return init_.maxRetransmitTime;
  }

  std::string protocol() const override { return init_.protocol; }

  bool negotiated() const override { return init_.negotiated; }

  int id() const override { return static_cast<int>(dc_id_); }

  webrtc::PriorityValue priority() const override {
    return init_.priority.value_or(
        webrtc::PriorityValue(webrtc::Priority::kLow));
  }

  DataState state() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
  }

  uint32_t messages_sent() const override {
    return messages_sent_.load(std::memory_order_relaxed);
  }

  uint64_t bytes_sent() const override {
    return bytes_sent_.load(std::memory_order_relaxed);
  }

  uint32_t messages_received() const override {
    return messages_received_.load(std::memory_order_relaxed);
  }

  uint64_t bytes_received() const override {
    return bytes_received_.load(std::memory_order_relaxed);
  }

  uint64_t buffered_amount() const override {
    std::lock_guard<std::mutex> lock(bridge_->mutex);
    if (!bridge_->pc || bridge_->closed) {
      return 0;
    }
    return rtci_cr_dc_buffered_amount(bridge_->pc, dc_id_);
  }

  void Close() override {
    bool should_notify = false;
    webrtc::DataChannelObserver* obs = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_ != kClosed && state_ != kClosing) {
        state_ = kClosing;
        obs = observer_;
        should_notify = true;
      }
    }
    {
      std::lock_guard<std::mutex> bridge_lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        rtci_cr_dc_close(bridge_->pc, dc_id_);
      }
    }
    if (should_notify && obs) {
      obs->OnStateChange();
    }
  }

  bool Send(const webrtc::DataBuffer& buffer) override {
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> bridge_lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_dc_send(bridge_->pc, dc_id_, buffer.data.data(),
                                 buffer.data.size(), buffer.binary);
      }
    }
    if (status != RTCI_CR_OK) {
      return false;
    }
    messages_sent_.fetch_add(1, std::memory_order_relaxed);
    bytes_sent_.fetch_add(buffer.size(), std::memory_order_relaxed);
    return true;
  }

  void SendAsync(
      webrtc::DataBuffer buffer,
      absl::AnyInvocable<void(webrtc::RTCError) &&> on_complete) override {
    const uint64_t payload_size = buffer.size();
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> bridge_lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_dc_send(bridge_->pc, dc_id_, buffer.data.data(),
                                 buffer.data.size(), buffer.binary);
      }
    }
    if (status == RTCI_CR_OK) {
      messages_sent_.fetch_add(1, std::memory_order_relaxed);
      bytes_sent_.fetch_add(payload_size, std::memory_order_relaxed);
      webrtc::DataChannelObserver* obs = nullptr;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        obs = observer_;
      }
      if (obs && payload_size > 0) {
        obs->OnBufferedAmountChange(payload_size);
      }
      if (on_complete) {
        std::move(on_complete)(webrtc::RTCError::OK());
      }
    } else if (on_complete) {
      std::move(on_complete)(StatusToRtcError(status, "rtci_cr_dc_send"));
    }
  }

  // Invoked on signaling_thread from RtciWebRtcPeerConnection event pump.
  void OnBridgeStateChange(DataState new_state) {
    webrtc::DataChannelObserver* obs = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_ == new_state) {
        return;
      }
      state_ = new_state;
      obs = observer_;
    }
    if (obs) {
      if (new_state == kOpen) {
        obs->OnMaxMessageSize(262144);
      }
      obs->OnStateChange();
    }
  }

  void OnBridgeMessage(std::vector<uint8_t> payload, bool is_binary) {
    messages_received_.fetch_add(1, std::memory_order_relaxed);
    bytes_received_.fetch_add(payload.size(), std::memory_order_relaxed);

    webrtc::CopyOnWriteBuffer cow{std::span<const uint8_t>(payload)};
    webrtc::DataBuffer buffer(std::move(cow), is_binary);

    webrtc::DataChannelObserver* obs = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (observer_) {
        obs = observer_;
      } else {
        pending_messages_.push_back(std::move(buffer));
        return;
      }
    }
    obs->OnMessage(buffer);
  }

 private:
  std::shared_ptr<SharedBridgeHandle> bridge_;
  const uint32_t dc_id_;
  const std::string label_;
  const webrtc::DataChannelInit init_;

  mutable std::mutex mutex_;
  DataState state_ = kConnecting;
  webrtc::DataChannelObserver* observer_ = nullptr;
  std::vector<webrtc::DataBuffer> pending_messages_;

  std::atomic<uint32_t> messages_sent_{0};
  std::atomic<uint64_t> bytes_sent_{0};
  std::atomic<uint32_t> messages_received_{0};
  std::atomic<uint64_t> bytes_received_{0};
};

// ============================================================================
// Lightweight SctpTransportInterface shim for Blink maxMessageSize & sctp
// ============================================================================

class RtciSctpTransport : public webrtc::SctpTransportInterface {
 public:
  RtciSctpTransport() = default;
  ~RtciSctpTransport() override = default;

  webrtc::scoped_refptr<webrtc::DtlsTransportInterface> dtls_transport()
      const override {
    return nullptr;
  }

  webrtc::SctpTransportInformation Information() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return webrtc::SctpTransportInformation(state_, nullptr, 262144.0, 1024);
  }

  void RegisterObserver(
      webrtc::SctpTransportObserverInterface* observer) override {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = observer;
  }

  void UnregisterObserver() override {
    std::lock_guard<std::mutex> lock(mutex_);
    observer_ = nullptr;
  }

  void SetState(webrtc::SctpTransportState new_state) {
    webrtc::SctpTransportObserverInterface* obs = nullptr;
    webrtc::SctpTransportInformation info;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (state_ == new_state) {
        return;
      }
      state_ = new_state;
      obs = observer_;
      info = webrtc::SctpTransportInformation(state_, nullptr, 262144.0, 1024);
    }
    if (obs) {
      obs->OnStateChange(info);
    }
  }

 private:
  mutable std::mutex mutex_;
  webrtc::SctpTransportState state_ = webrtc::SctpTransportState::kConnecting;
  webrtc::SctpTransportObserverInterface* observer_ = nullptr;
};

// ============================================================================
// Lightweight RTP Transceiver / Sender / Receiver / Track Shims
// ============================================================================

class RtciAudioSource : public webrtc::AudioSourceInterface {
 public:
  explicit RtciAudioSource(webrtc::AudioOptions options, bool remote = false)
      : options_(std::move(options)), remote_(remote) {}
  SourceState state() const override { return kLive; }
  bool remote() const override { return remote_; }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void SetVolume(double volume) override {
    volume_.store(volume, std::memory_order_relaxed);
  }
  const webrtc::AudioOptions options() const override { return options_; }

 private:
  webrtc::AudioOptions options_;
  bool remote_ = false;
  std::atomic<double> volume_{1.0};
};

class RtciAudioTrack : public webrtc::AudioTrackInterface {
 public:
  explicit RtciAudioTrack(
      std::string id,
      webrtc::scoped_refptr<webrtc::AudioSourceInterface> source = nullptr)
      : id_(std::move(id)), source_(std::move(source)) {
    if (!source_) {
      source_ = webrtc::make_ref_counted<RtciAudioSource>(
          webrtc::AudioOptions{}, /*remote=*/true);
    }
  }

  std::string kind() const override { return kAudioKind; }
  std::string id() const override { return id_; }
  bool enabled() const override {
    return enabled_.load(std::memory_order_acquire);
  }
  bool set_enabled(bool enable) override {
    enabled_.store(enable, std::memory_order_release);
    return true;
  }
  TrackState state() const override {
    return state_.load(std::memory_order_acquire);
  }
  void RegisterObserver(webrtc::ObserverInterface* observer) override {
    if (!observer) {
      return;
    }
    std::lock_guard<std::mutex> lock(observer_mutex_);
    if (std::find(observers_.begin(), observers_.end(), observer) ==
        observers_.end()) {
      observers_.push_back(observer);
    }
  }
  void UnregisterObserver(webrtc::ObserverInterface* observer) override {
    if (!observer) {
      return;
    }
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observers_.erase(
        std::remove(observers_.begin(), observers_.end(), observer),
        observers_.end());
  }
  webrtc::AudioSourceInterface* GetSource() const override {
    return source_.get();
  }
  void AddSink(webrtc::AudioTrackSinkInterface* sink) override {
    if (!sink) {
      return;
    }
    if (source_ && !source_->remote()) {
      source_->AddSink(sink);
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    if (std::find(sinks_.begin(), sinks_.end(), sink) == sinks_.end()) {
      sinks_.push_back(sink);
    }
  }
  void RemoveSink(webrtc::AudioTrackSinkInterface* sink) override {
    if (!sink) {
      return;
    }
    if (source_ && !source_->remote()) {
      source_->RemoveSink(sink);
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
  }

  void DeliverAudio(const int16_t* pcm,
                    int sample_rate_hz,
                    size_t num_channels,
                    size_t num_frames) {
    if (!enabled_.load(std::memory_order_acquire) || !pcm || num_frames == 0) {
      return;
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    for (auto* sink : sinks_) {
      sink->OnData(pcm, /*bits_per_sample=*/16, sample_rate_hz, num_channels,
                   num_frames, std::nullopt);
    }
  }

  void SetEnded() {
    state_.store(kEnded, std::memory_order_release);
    std::vector<webrtc::ObserverInterface*> obs_copy;
    {
      std::lock_guard<std::mutex> lock(observer_mutex_);
      obs_copy = observers_;
    }
    for (auto* obs : obs_copy) {
      obs->OnChanged();
    }
  }

 private:
  std::string id_;
  webrtc::scoped_refptr<webrtc::AudioSourceInterface> source_;
  std::atomic<bool> enabled_{true};
  std::atomic<TrackState> state_{kLive};
  std::mutex sink_mutex_;
  std::vector<webrtc::AudioTrackSinkInterface*> sinks_;
  std::mutex observer_mutex_;
  std::vector<webrtc::ObserverInterface*> observers_;
};

// ============================================================================
// Audio Send Pipeline: Blink PCM -> Opus AudioEncoder -> RTP (PT=111) -> rtci
// ============================================================================

class RtciAudioSendPipeline : public webrtc::AudioTrackSinkInterface {
 public:
  RtciAudioSendPipeline(
      std::shared_ptr<SharedBridgeHandle> bridge,
      uint32_t transceiver_id,
      webrtc::scoped_refptr<webrtc::AudioEncoderFactory> encoder_factory,
      webrtc::Environment env)
      : bridge_(std::move(bridge)),
        transceiver_id_(transceiver_id),
        encoder_factory_(std::move(encoder_factory)),
        env_(std::move(env)),
        encode_runner_(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskPriority::USER_VISIBLE})) {}

  ~RtciAudioSendPipeline() override { Stop(); }

  void Stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    base::WaitableEvent done;
    encode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](RtciAudioSendPipeline* self, base::WaitableEvent* ev) {
              self->encoder_.reset();
              self->pcm_accum_.clear();
              ev->Signal();
            },
            base::Unretained(this), base::Unretained(&done)));
    done.TimedWait(base::Seconds(2));
  }

  // webrtc::AudioTrackSinkInterface:
  void OnData(const void* audio_data,
              int bits_per_sample,
              int sample_rate,
              size_t number_of_channels,
              size_t number_of_frames) override {
    OnData(audio_data, bits_per_sample, sample_rate, number_of_channels,
           number_of_frames, std::nullopt);
  }

  void OnData(
      const void* audio_data,
      int bits_per_sample,
      int sample_rate,
      size_t number_of_channels,
      size_t number_of_frames,
      std::optional<int64_t> /*absolute_capture_timestamp_ms*/) override {
    if (stopped_.load(std::memory_order_acquire) ||
        !bridge_->connected.load(std::memory_order_acquire) || !audio_data ||
        bits_per_sample != 16 || sample_rate <= 0 || number_of_channels == 0 ||
        number_of_frames == 0) {
      return;
    }
    const size_t total_samples = number_of_frames * number_of_channels;
    const auto* src = static_cast<const int16_t*>(audio_data);
    std::vector<int16_t> pcm(src, src + total_samples);
    encode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&RtciAudioSendPipeline::EncodePcmOnWorker,
                       base::Unretained(this), std::move(pcm), sample_rate,
                       number_of_channels, number_of_frames));
  }

 private:
  void EncodePcmOnWorker(std::vector<int16_t> pcm,
                         int sample_rate,
                         size_t num_channels,
                         size_t num_frames) {
    if (stopped_.load(std::memory_order_acquire) || !encoder_factory_) {
      return;
    }
    if (!encoder_) {
      webrtc::AudioEncoderFactory::Options opts;
      opts.payload_type = 111;
      webrtc::SdpAudioFormat fmt(
          "opus", 48000, 2, {{"minptime", "10"}, {"useinbandfec", "1"}});
      encoder_ = encoder_factory_->Create(env_, fmt, opts);
      if (!encoder_) {
        return;
      }
    }

    const int target_rate = encoder_->SampleRateHz();
    const size_t target_ch = encoder_->NumChannels();
    const size_t block_frames = static_cast<size_t>(target_rate / 100);  // 10ms
    const size_t block_samples = block_frames * target_ch;

    // Convert/resample incoming PCM into target_rate / target_ch interleaved int16.
    const size_t out_frames =
        (sample_rate == target_rate)
            ? num_frames
            : static_cast<size_t>(
                  (static_cast<uint64_t>(num_frames) * target_rate) /
                  static_cast<uint64_t>(sample_rate));
    for (size_t f = 0; f < out_frames; ++f) {
      const size_t src_f =
          (sample_rate == target_rate)
              ? f
              : std::min(num_frames - 1,
                         static_cast<size_t>(
                             (static_cast<uint64_t>(f) * sample_rate) /
                             static_cast<uint64_t>(target_rate)));
      for (size_t c = 0; c < target_ch; ++c) {
        const size_t src_c = std::min(c, num_channels - 1);
        pcm_accum_.push_back(pcm[src_f * num_channels + src_c]);
      }
    }

    uint32_t ssrc = ssrc_.load(std::memory_order_acquire);
    if (ssrc == 0) {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        ssrc = rtci_cr_pc_transceiver_ssrc(bridge_->pc, transceiver_id_);
        if (ssrc != 0) {
          ssrc_.store(ssrc, std::memory_order_release);
        }
      }
    }

    while (pcm_accum_.size() >= block_samples) {
      webrtc::Buffer encoded;
      auto info = encoder_->Encode(
          rtp_ts_, std::span<const int16_t>(pcm_accum_.data(), block_samples),
          &encoded);
      rtp_ts_ += static_cast<uint32_t>(block_frames);
      pcm_accum_.erase(pcm_accum_.begin(),
                       pcm_accum_.begin() + block_samples);

      if (info.encoded_bytes > 0 && !encoded.empty()) {
        const uint16_t seq = seq_num_++;
        const uint8_t pt =
            static_cast<uint8_t>((info.payload_type > 0 ? info.payload_type : 111) & 0x7F);
        const uint32_t pkt_ts = info.encoded_timestamp;

        std::vector<uint8_t> pkt(12 + encoded.size());
        pkt[0] = 0x80;  // V=2
        pkt[1] = static_cast<uint8_t>((first_packet_ ? 0x80u : 0x00u) | pt);
        pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        pkt[3] = static_cast<uint8_t>(seq & 0xFF);
        pkt[4] = static_cast<uint8_t>((pkt_ts >> 24) & 0xFF);
        pkt[5] = static_cast<uint8_t>((pkt_ts >> 16) & 0xFF);
        pkt[6] = static_cast<uint8_t>((pkt_ts >> 8) & 0xFF);
        pkt[7] = static_cast<uint8_t>(pkt_ts & 0xFF);
        pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
        pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
        pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
        pkt[11] = static_cast<uint8_t>(ssrc & 0xFF);
        std::memcpy(pkt.data() + 12, encoded.data(), encoded.size());
        first_packet_ = false;

        std::lock_guard<std::mutex> lock(bridge_->mutex);
        if (bridge_->pc && !bridge_->closed) {
          rtci_cr_pc_write_rtp(bridge_->pc, transceiver_id_, pkt.data(),
                               pkt.size());
        }
      }
    }
  }

  std::shared_ptr<SharedBridgeHandle> bridge_;
  const uint32_t transceiver_id_;
  webrtc::scoped_refptr<webrtc::AudioEncoderFactory> encoder_factory_;
  webrtc::Environment env_;
  scoped_refptr<base::SequencedTaskRunner> encode_runner_;

  std::unique_ptr<webrtc::AudioEncoder> encoder_;
  std::vector<int16_t> pcm_accum_;
  uint32_t rtp_ts_ = 0;
  uint16_t seq_num_ = 1;
  bool first_packet_ = true;

  std::atomic<bool> stopped_{false};
  std::atomic<uint32_t> ssrc_{0};
};

// ============================================================================
// Audio Receive Pipeline: rtci RTP (PT=111) -> Opus AudioDecoder -> RtciAudioTrack
// ============================================================================

class RtciAudioReceivePipeline {
 public:
  RtciAudioReceivePipeline(
      webrtc::scoped_refptr<RtciAudioTrack> target_track,
      webrtc::scoped_refptr<webrtc::AudioDecoderFactory> decoder_factory,
      webrtc::Environment env)
      : target_track_(std::move(target_track)),
        decoder_factory_(std::move(decoder_factory)),
        env_(std::move(env)),
        decode_runner_(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskPriority::USER_VISIBLE})) {}

  ~RtciAudioReceivePipeline() { Stop(); }

  void Stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    base::WaitableEvent done;
    decode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](RtciAudioReceivePipeline* self, base::WaitableEvent* ev) {
              self->decoder_.reset();
              ev->Signal();
            },
            base::Unretained(this), base::Unretained(&done)));
    done.TimedWait(base::Seconds(2));
  }

  void OnRtpPacket(uint32_t /*ssrc*/, std::vector<uint8_t> pkt) {
    if (stopped_.load(std::memory_order_acquire) || pkt.size() <= 12) {
      return;
    }
    decode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&RtciAudioReceivePipeline::DecodeRtpOnWorker,
                       base::Unretained(this), std::move(pkt)));
  }

 private:
  void DecodeRtpOnWorker(std::vector<uint8_t> pkt) {
    if (stopped_.load(std::memory_order_acquire) || pkt.size() <= 12 ||
        !decoder_factory_) {
      return;
    }
    const uint8_t b0 = pkt[0];
    if ((b0 >> 6) != 2) {
      return;
    }
    const bool has_padding = (b0 & 0x20) != 0;
    const bool has_ext = (b0 & 0x10) != 0;
    const size_t cc = b0 & 0x0F;
    size_t pos = 12 + cc * 4;
    if (pos >= pkt.size()) {
      return;
    }
    if (has_ext) {
      if (pos + 4 > pkt.size()) {
        return;
      }
      const size_t ext_words =
          (static_cast<size_t>(pkt[pos + 2]) << 8) | pkt[pos + 3];
      pos += 4 + ext_words * 4;
      if (pos >= pkt.size()) {
        return;
      }
    }
    size_t end = pkt.size();
    if (has_padding) {
      const uint8_t pad = pkt.back();
      if (pad == 0 || pad > end - pos) {
        return;
      }
      end -= pad;
    }
    if (pos >= end) {
      return;
    }

    if (!decoder_) {
      webrtc::SdpAudioFormat fmt("opus", 48000, 2);
      decoder_ = decoder_factory_->Create(env_, fmt, std::nullopt);
      if (!decoder_) {
        return;
      }
    }

    const int rate_hz = decoder_->SampleRateHz();
    const size_t channels = std::max<size_t>(1, decoder_->Channels());
    // Opus max frame size is 120ms @ 48 kHz = 5760 frames/channel.
    std::vector<int16_t> pcm(5760 * channels);
    webrtc::AudioDecoder::SpeechType speech_type =
        webrtc::AudioDecoder::kSpeech;
    const int samples = decoder_->Decode(
        pkt.data() + pos, end - pos, rate_hz, pcm.size() * sizeof(int16_t),
        pcm.data(), &speech_type);
    if (samples > 0 && target_track_) {
      const size_t frames = static_cast<size_t>(samples) / channels;
      target_track_->DeliverAudio(pcm.data(), rate_hz, channels, frames);
    }
  }

  webrtc::scoped_refptr<RtciAudioTrack> target_track_;
  webrtc::scoped_refptr<webrtc::AudioDecoderFactory> decoder_factory_;
  webrtc::Environment env_;
  scoped_refptr<base::SequencedTaskRunner> decode_runner_;

  std::unique_ptr<webrtc::AudioDecoder> decoder_;
  std::atomic<bool> stopped_{false};
};

class RtciVideoTrack : public webrtc::VideoTrackInterface {
 public:
  explicit RtciVideoTrack(std::string id) : id_(std::move(id)) {}
  std::string kind() const override { return kVideoKind; }
  std::string id() const override { return id_; }
  bool enabled() const override { return enabled_.load(std::memory_order_acquire); }
  bool set_enabled(bool enable) override {
    enabled_.store(enable, std::memory_order_release);
    return true;
  }
  TrackState state() const override { return state_.load(std::memory_order_acquire); }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  webrtc::VideoTrackSourceInterface* GetSource() const override {
    return nullptr;
  }

  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                       const webrtc::VideoSinkWants& /*wants*/) override {
    if (!sink) {
      return;
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    if (std::find(sinks_.begin(), sinks_.end(), sink) == sinks_.end()) {
      sinks_.push_back(sink);
    }
  }

  void RemoveSink(
      webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override {
    if (!sink) {
      return;
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    sinks_.erase(std::remove(sinks_.begin(), sinks_.end(), sink), sinks_.end());
  }

  void DeliverFrame(const webrtc::VideoFrame& frame) {
    if (!enabled_.load(std::memory_order_acquire)) {
      return;
    }
    std::lock_guard<std::mutex> lock(sink_mutex_);
    for (auto* sink : sinks_) {
      sink->OnFrame(frame);
    }
  }

  void SetEnded() { state_.store(kEnded, std::memory_order_release); }

 private:
  std::string id_;
  std::atomic<bool> enabled_{true};
  std::atomic<TrackState> state_{kLive};
  std::mutex sink_mutex_;
  std::vector<webrtc::VideoSinkInterface<webrtc::VideoFrame>*> sinks_;
};

// ============================================================================
// Multi-Codec Video RTP Helpers: VP8 (RFC 7741), VP9 (RFC 9628),
// H.264 (RFC 6184), and AV1 (RTP Payload Format for AV1)
// ============================================================================

enum class RtciVideoCodecKind {
  kVp8,
  kVp9,
  kH264,
  kAv1,
};

uint8_t PayloadTypeForVideoCodec(RtciVideoCodecKind kind) {
  switch (kind) {
    case RtciVideoCodecKind::kVp8:
      return 96;
    case RtciVideoCodecKind::kVp9:
      return 98;
    case RtciVideoCodecKind::kH264:
      return 102;
    case RtciVideoCodecKind::kAv1:
      return 41;
  }
  return 96;
}

RtciVideoCodecKind VideoCodecForPayloadType(uint8_t pt) {
  switch (pt) {
    case 98:
    case 100:
      return RtciVideoCodecKind::kVp9;
    case 102:
    case 108:
    case 118:
    case 119:
    case 120:
    case 121:
    case 123:
    case 125:
    case 127:
      return RtciVideoCodecKind::kH264;
    case 41:
    case 45:
      return RtciVideoCodecKind::kAv1;
    case 96:
    default:
      return RtciVideoCodecKind::kVp8;
  }
}

std::optional<RtciVideoCodecKind> VideoCodecFromName(const std::string& name) {
  std::string lower = base::ToLowerASCII(name);
  if (lower == "vp8" || lower == "video/vp8") {
    return RtciVideoCodecKind::kVp8;
  }
  if (lower == "vp9" || lower == "video/vp9") {
    return RtciVideoCodecKind::kVp9;
  }
  if (lower == "h264" || lower == "video/h264") {
    return RtciVideoCodecKind::kH264;
  }
  if (lower == "av1" || lower == "video/av1") {
    return RtciVideoCodecKind::kAv1;
  }
  return std::nullopt;
}

webrtc::VideoCodecType ToWebRtcVideoCodecType(RtciVideoCodecKind kind) {
  switch (kind) {
    case RtciVideoCodecKind::kVp8:
      return webrtc::kVideoCodecVP8;
    case RtciVideoCodecKind::kVp9:
      return webrtc::kVideoCodecVP9;
    case RtciVideoCodecKind::kH264:
      return webrtc::kVideoCodecH264;
    case RtciVideoCodecKind::kAv1:
      return webrtc::kVideoCodecAV1;
  }
  return webrtc::kVideoCodecVP8;
}

template <typename FactoryT>
webrtc::SdpVideoFormat PickSupportedVideoFormat(FactoryT* factory,
                                                RtciVideoCodecKind kind) {
  const char* want = "VP8";
  switch (kind) {
    case RtciVideoCodecKind::kVp8:
      want = "VP8";
      break;
    case RtciVideoCodecKind::kVp9:
      want = "VP9";
      break;
    case RtciVideoCodecKind::kH264:
      want = "H264";
      break;
    case RtciVideoCodecKind::kAv1:
      want = "AV1";
      break;
  }
  if (factory) {
    const auto formats = factory->GetSupportedFormats();
    if (kind == RtciVideoCodecKind::kH264) {
      // Prefer Constrained Baseline / Baseline packetization-mode=1 first.
      for (const auto& f : formats) {
        if (base::EqualsCaseInsensitiveASCII(f.name, want)) {
          auto pm = f.parameters.find("packetization-mode");
          auto pid = f.parameters.find("profile-level-id");
          if (pm != f.parameters.end() && pm->second == "1" &&
              pid != f.parameters.end() &&
              (pid->second.rfind("42e0", 0) == 0 ||
               pid->second.rfind("4200", 0) == 0)) {
            return f;
          }
        }
      }
    }
    for (const auto& f : formats) {
      if (base::EqualsCaseInsensitiveASCII(f.name, want)) {
        return f;
      }
    }
  }
  switch (kind) {
    case RtciVideoCodecKind::kVp8:
      return webrtc::SdpVideoFormat::VP8();
    case RtciVideoCodecKind::kVp9:
      return webrtc::SdpVideoFormat::VP9Profile0();
    case RtciVideoCodecKind::kH264:
      return webrtc::SdpVideoFormat::H264();
    case RtciVideoCodecKind::kAv1:
      return webrtc::SdpVideoFormat::AV1Profile0();
  }
  return webrtc::SdpVideoFormat::VP8();
}

struct H264NalSpan {
  const uint8_t* data;
  size_t len;
};

// Splits an Annex-B H.264 bitstream (`00 00 01` or `00 00 00 01` start codes)
// into raw NAL units without start-code prefixes.
std::vector<H264NalSpan> SplitAnnexBNals(const uint8_t* data, size_t size) {
  std::vector<H264NalSpan> nals;
  size_t i = 0;
  auto find_start = [&](size_t from, size_t* sc_len) -> size_t {
    for (size_t p = from; p + 2 < size; ++p) {
      if (data[p] == 0 && data[p + 1] == 0) {
        if (data[p + 2] == 1) {
          *sc_len = 3;
          return p;
        }
        if (p + 3 < size && data[p + 2] == 0 && data[p + 3] == 1) {
          *sc_len = 4;
          return p;
        }
      }
    }
    return size;
  };
  size_t sc_len = 0;
  size_t pos = find_start(0, &sc_len);
  if (pos == size) {
    if (size > 0) {
      nals.push_back(H264NalSpan{data, size});
    }
    return nals;
  }
  i = pos + sc_len;
  while (i < size) {
    size_t next_sc_len = 0;
    size_t next = find_start(i, &next_sc_len);
    if (next > i) {
      nals.push_back(H264NalSpan{data + i, next - i});
    }
    if (next >= size) {
      break;
    }
    i = next + next_sc_len;
  }
  return nals;
}

// ============================================================================
// Video Send Pipeline: Blink VideoFrame -> VP8/VP9/H.264/AV1 Encoder -> RTP -> rtci
// ============================================================================

class RtciVideoSendPipeline
    : public webrtc::VideoSinkInterface<webrtc::VideoFrame>,
      public webrtc::EncodedImageCallback {
 public:
  RtciVideoSendPipeline(
      std::shared_ptr<SharedBridgeHandle> bridge,
      uint32_t transceiver_id,
      std::shared_ptr<webrtc::VideoEncoderFactory> encoder_factory,
      webrtc::Environment env,
      RtciVideoCodecKind codec_kind = RtciVideoCodecKind::kVp8)
      : bridge_(std::move(bridge)),
        transceiver_id_(transceiver_id),
        encoder_factory_(std::move(encoder_factory)),
        env_(std::move(env)),
        encode_runner_(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskPriority::USER_VISIBLE})),
        desired_codec_(codec_kind) {}

  ~RtciVideoSendPipeline() override { Stop(); }

  void SetCodec(RtciVideoCodecKind kind) {
    desired_codec_.store(kind, std::memory_order_release);
    keyframe_requested_.store(true, std::memory_order_release);
  }

  void Stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    base::WaitableEvent done;
    encode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](RtciVideoSendPipeline* self, base::WaitableEvent* ev) {
              if (self->encoder_) {
                self->encoder_->RegisterEncodeCompleteCallback(nullptr);
                self->encoder_->Release();
                self->encoder_.reset();
              }
              ev->Signal();
            },
            base::Unretained(this), base::Unretained(&done)));
    done.TimedWait(base::Seconds(2));
  }

  void RequestKeyFrame() {
    keyframe_requested_.store(true, std::memory_order_release);
  }

  void SetTargetBitrate(uint64_t bitrate_bps) {
    if (bitrate_bps == 0) {
      return;
    }
    const uint32_t clamped = static_cast<uint32_t>(
        std::clamp<uint64_t>(bitrate_bps, 150000u, 4000000u));
    const uint32_t prev =
        target_bitrate_bps_.exchange(clamped, std::memory_order_acq_rel);
    if (prev == clamped || stopped_.load(std::memory_order_acquire)) {
      return;
    }
    rate_dirty_.store(true, std::memory_order_release);
  }

  uint32_t ssrc() const { return ssrc_.load(std::memory_order_acquire); }

  void FlushStats() {
    const uint32_t ssrc = ssrc_.load(std::memory_order_acquire);
    const uint32_t frames = frames_encoded_.load(std::memory_order_acquire);
    if (ssrc == 0 || frames == 0) {
      return;
    }
    const uint32_t keyframes =
        key_frames_encoded_.load(std::memory_order_acquire);
    const uint32_t w = frame_width_.load(std::memory_order_acquire);
    const uint32_t h = frame_height_.load(std::memory_order_acquire);
    const double fps = ComputeFps();
    const double enc_sec =
        static_cast<double>(total_encode_us_.load(std::memory_order_acquire)) /
        1e6;
    std::lock_guard<std::mutex> lock(bridge_->mutex);
    if (bridge_->pc && !bridge_->closed) {
      rtci_cr_pc_update_encoder_stats(bridge_->pc, ssrc, frames, keyframes, w,
                                      h, fps, enc_sec);
    }
  }

  // webrtc::VideoSinkInterface<webrtc::VideoFrame>:
  void OnFrame(const webrtc::VideoFrame& frame) override {
    if (stopped_.load(std::memory_order_acquire) ||
        !bridge_->connected.load(std::memory_order_acquire)) {
      return;
    }
    if (in_flight_.exchange(true, std::memory_order_acq_rel)) {
      return;  // Drop frame while encoder is busy to avoid backlog.
    }
    encode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&RtciVideoSendPipeline::EncodeFrameOnWorker,
                       base::Unretained(this), frame));
  }

  // webrtc::EncodedImageCallback:
  Result OnEncodedImage(
      const webrtc::EncodedImage& encoded_image,
      const webrtc::CodecSpecificInfo* /*codec_specific_info*/) override {
    if (stopped_.load(std::memory_order_acquire) ||
        !encoded_image.data() || encoded_image.size() == 0) {
      return Result(Result::OK);
    }

    uint32_t ssrc = ssrc_.load(std::memory_order_acquire);
    if (ssrc == 0) {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        ssrc = rtci_cr_pc_transceiver_ssrc(bridge_->pc, transceiver_id_);
        if (ssrc != 0) {
          ssrc_.store(ssrc, std::memory_order_release);
        }
      }
    }

    constexpr size_t kMaxPayloadBytes = 1150;
    const RtciVideoCodecKind kind = configured_codec_;
    const uint8_t pt = PayloadTypeForVideoCodec(kind);
    const uint8_t* payload = encoded_image.data();
    const size_t total = encoded_image.size();
    const uint32_t rtp_ts = encoded_image.RtpTimestamp();
    const bool is_key =
        (encoded_image._frameType == webrtc::VideoFrameType::kVideoFrameKey);

    auto send_rtp = [&](bool marker, const uint8_t* hdr_bytes, size_t hdr_len,
                        const uint8_t* body, size_t body_len) {
      const uint16_t seq = seq_num_++;
      std::vector<uint8_t> pkt(12 + hdr_len + body_len);
      pkt[0] = 0x80;  // V=2, P=0, X=0, CC=0
      pkt[1] = static_cast<uint8_t>((marker ? 0x80u : 0x00u) | (pt & 0x7Fu));
      pkt[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
      pkt[3] = static_cast<uint8_t>(seq & 0xFF);
      pkt[4] = static_cast<uint8_t>((rtp_ts >> 24) & 0xFF);
      pkt[5] = static_cast<uint8_t>((rtp_ts >> 16) & 0xFF);
      pkt[6] = static_cast<uint8_t>((rtp_ts >> 8) & 0xFF);
      pkt[7] = static_cast<uint8_t>(rtp_ts & 0xFF);
      pkt[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
      pkt[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
      pkt[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
      pkt[11] = static_cast<uint8_t>(ssrc & 0xFF);
      if (hdr_len > 0) {
        std::memcpy(pkt.data() + 12, hdr_bytes, hdr_len);
      }
      if (body_len > 0) {
        std::memcpy(pkt.data() + 12 + hdr_len, body, body_len);
      }
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        rtci_cr_pc_write_rtp(bridge_->pc, transceiver_id_, pkt.data(),
                             pkt.size());
      }
    };

    if (kind == RtciVideoCodecKind::kVp8) {
      // RFC 7741 VP8 payload descriptor: 1 byte, S=1 (0x10) on first packet.
      size_t offset = 0;
      bool first = true;
      while (offset < total) {
        const size_t chunk = std::min(kMaxPayloadBytes, total - offset);
        const bool last = (offset + chunk >= total);
        const uint8_t desc = first ? 0x10u : 0x00u;
        send_rtp(last, &desc, 1, payload + offset, chunk);
        offset += chunk;
        first = false;
      }
    } else if (kind == RtciVideoCodecKind::kVp9) {
      // RFC 9628 VP9 payload descriptor: 1 byte (P=0x40 inter, B=0x08 start, E=0x04 end).
      size_t offset = 0;
      bool first = true;
      while (offset < total) {
        const size_t chunk = std::min(kMaxPayloadBytes, total - offset);
        const bool last = (offset + chunk >= total);
        const uint8_t desc = static_cast<uint8_t>(
            (is_key ? 0x00u : 0x40u) | (first ? 0x08u : 0x00u) |
            (last ? 0x04u : 0x00u));
        send_rtp(last, &desc, 1, payload + offset, chunk);
        offset += chunk;
        first = false;
      }
    } else if (kind == RtciVideoCodecKind::kH264) {
      // RFC 6184 H.264: Single NAL unit or FU-A fragmentation (type 28).
      const auto nals = SplitAnnexBNals(payload, total);
      for (size_t ni = 0; ni < nals.size(); ++ni) {
        const auto& nal = nals[ni];
        const bool is_last_nal = (ni + 1 == nals.size());
        if (nal.len <= kMaxPayloadBytes) {
          send_rtp(is_last_nal, nullptr, 0, nal.data, nal.len);
        } else {
          const uint8_t nal_hdr = nal.data[0];
          const uint8_t fu_ind = static_cast<uint8_t>((nal_hdr & 0xE0u) | 28u);
          const uint8_t nal_type = nal_hdr & 0x1Fu;
          size_t offset = 1;
          bool first_frag = true;
          while (offset < nal.len) {
            const size_t chunk =
                std::min(kMaxPayloadBytes - 2, nal.len - offset);
            const bool last_frag = (offset + chunk >= nal.len);
            const uint8_t fu_hdr = static_cast<uint8_t>(
                (first_frag ? 0x80u : 0x00u) | (last_frag ? 0x40u : 0x00u) |
                nal_type);
            const uint8_t hdr[2] = {fu_ind, fu_hdr};
            send_rtp(is_last_nal && last_frag, hdr, 2, nal.data + offset,
                     chunk);
            offset += chunk;
            first_frag = false;
          }
        }
      }
    } else {
      // RTP Payload Format for AV1: 1-byte Aggregation Header (Z|Y|W=1|N).
      size_t offset = 0;
      bool first = true;
      while (offset < total) {
        const size_t chunk = std::min(kMaxPayloadBytes, total - offset);
        const bool last = (offset + chunk >= total);
        const uint8_t agg_hdr = static_cast<uint8_t>(
            (first ? 0x00u : 0x80u) | (last ? 0x00u : 0x40u) | 0x10u |
            ((first && is_key) ? 0x08u : 0x00u));
        send_rtp(last, &agg_hdr, 1, payload + offset, chunk);
        offset += chunk;
        first = false;
      }
    }

    const uint32_t count =
        frames_encoded_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (is_key) {
      key_frames_encoded_.fetch_add(1, std::memory_order_relaxed);
    }
    frame_width_.store(encoded_image._encodedWidth, std::memory_order_relaxed);
    frame_height_.store(encoded_image._encodedHeight,
                        std::memory_order_relaxed);
    RecordFrameTime(webrtc::TimeMicros());
    if (count == 1 || (count % 15) == 0) {
      FlushStats();
    }
    return Result(Result::OK);
  }

  void OnFrameDropped(uint32_t /*rtp_timestamp*/,
                      int /*spatial_id*/,
                      bool /*is_end_of_temporal_unit*/) override {}

 private:
  void RecordFrameTime(int64_t now_us) {
    std::lock_guard<std::mutex> lock(fps_mutex_);
    frame_times_us_.push_back(now_us);
    while (!frame_times_us_.empty() &&
           (now_us - frame_times_us_.front()) > 1000000) {
      frame_times_us_.pop_front();
    }
  }

  double ComputeFps() const {
    const int64_t now_us = webrtc::TimeMicros();
    std::lock_guard<std::mutex> lock(fps_mutex_);
    size_t recent = 0;
    for (int64_t t : frame_times_us_) {
      if ((now_us - t) <= 1000000) {
        recent++;
      }
    }
    return static_cast<double>(recent);
  }

  void EncodeFrameOnWorker(webrtc::VideoFrame frame) {
    struct ResetInFlight {
      std::atomic<bool>& flag;
      ~ResetInFlight() { flag.store(false, std::memory_order_release); }
    } reset{in_flight_};

    if (stopped_.load(std::memory_order_acquire) || !encoder_factory_) {
      return;
    }
    auto buf = frame.video_frame_buffer();
    if (!buf) {
      return;
    }
    webrtc::scoped_refptr<webrtc::I420BufferInterface> i420 = buf->ToI420();
    if (!i420) {
      return;
    }

    const int width = i420->width();
    const int height = i420->height();
    if (width <= 0 || height <= 0) {
      return;
    }

    const RtciVideoCodecKind want_codec =
        desired_codec_.load(std::memory_order_acquire);
    if (!encoder_ || configured_width_ != width ||
        configured_height_ != height || configured_codec_ != want_codec) {
      if (encoder_) {
        encoder_->RegisterEncodeCompleteCallback(nullptr);
        encoder_->Release();
        encoder_.reset();
      }
      const auto init_for_codec = [&](RtciVideoCodecKind kind) -> bool {
        webrtc::SdpVideoFormat fmt =
            PickSupportedVideoFormat(encoder_factory_.get(), kind);
        auto enc = encoder_factory_->Create(env_, fmt);
        if (!enc) {
          return false;
        }
        webrtc::VideoCodec codec{};
        codec.codecType = ToWebRtcVideoCodecType(kind);
        codec.width = static_cast<uint16_t>(width);
        codec.height = static_cast<uint16_t>(height);
        codec.startBitrate = 800;
        codec.maxBitrate = 2000;
        codec.minBitrate = 100;
        codec.maxFramerate = 30;
        codec.qpMax = 56;
        codec.numberOfSimulcastStreams = 0;
        codec.mode = webrtc::VideoCodecMode::kRealtimeVideo;
        if (kind == RtciVideoCodecKind::kVp8) {
          *codec.VP8() = webrtc::VideoEncoder::GetDefaultVp8Settings();
        } else if (kind == RtciVideoCodecKind::kVp9) {
          *codec.VP9() = webrtc::VideoEncoder::GetDefaultVp9Settings();
        } else if (kind == RtciVideoCodecKind::kH264) {
          *codec.H264() = webrtc::VideoEncoder::GetDefaultH264Settings();
        } else if (kind == RtciVideoCodecKind::kAv1) {
          codec.SetScalabilityMode(webrtc::ScalabilityMode::kL1T1);
        }
        webrtc::VideoEncoder::Settings settings(/*number_of_cores=*/2,
                                                /*max_payload_size=*/1150);
        if (enc->InitEncode(&codec, settings) != 0) {
          return false;
        }
        enc->RegisterEncodeCompleteCallback(this);
        webrtc::VideoBitrateAllocation alloc;
        alloc.SetBitrate(0, 0, target_bitrate_bps_.load(std::memory_order_acquire));
        enc->SetRates(
            webrtc::VideoEncoder::RateControlParameters(alloc, 30.0));
        rate_dirty_.store(false, std::memory_order_release);
        encoder_ = std::move(enc);
        configured_codec_ = kind;
        configured_width_ = width;
        configured_height_ = height;
        keyframe_requested_.store(true, std::memory_order_release);
        return true;
      };

      if (!init_for_codec(want_codec)) {
        if (want_codec == RtciVideoCodecKind::kVp8 ||
            !init_for_codec(RtciVideoCodecKind::kVp8)) {
          return;
        }
        desired_codec_.store(RtciVideoCodecKind::kVp8,
                             std::memory_order_release);
      }
    }

    const int64_t now_us = webrtc::TimeMicros();
    if (first_frame_us_ == 0) {
      first_frame_us_ = now_us;
    }
    const uint32_t rtp_ts = static_cast<uint32_t>(
        ((now_us - first_frame_us_) * 90) / 1000);

    webrtc::VideoFrame encode_frame =
        webrtc::VideoFrame::Builder()
            .set_video_frame_buffer(i420)
            .set_timestamp_rtp(rtp_ts)
            .set_timestamp_us(now_us)
            .set_rotation(frame.rotation())
            .build();

    const uint32_t encoded_so_far =
        frames_encoded_.load(std::memory_order_relaxed);
    // Periodically poll rtci's GCC/TWCC congestion controller target bitrate
    // (~every 500ms at 30fps) and apply encoder rate updates cleanly.
    if (encoded_so_far > 0 && (encoded_so_far % 15) == 0) {
      uint64_t cc_bps = 0;
      {
        std::lock_guard<std::mutex> lock(bridge_->mutex);
        if (bridge_->pc && !bridge_->closed) {
          cc_bps = rtci_cr_pc_target_bitrate(bridge_->pc, transceiver_id_);
        }
      }
      if (cc_bps > 0) {
        SetTargetBitrate(cc_bps);
      }
    }
    if (rate_dirty_.exchange(false, std::memory_order_acq_rel) && encoder_) {
      webrtc::VideoBitrateAllocation alloc;
      alloc.SetBitrate(0, 0,
                       target_bitrate_bps_.load(std::memory_order_acquire));
      encoder_->SetRates(
          webrtc::VideoEncoder::RateControlParameters(alloc, 30.0));
    }
    const bool want_key =
        keyframe_requested_.exchange(false, std::memory_order_acq_rel) ||
        encoded_so_far == 0 || (encoded_so_far % 150) == 0;
    std::vector<webrtc::VideoFrameType> types = {
        want_key ? webrtc::VideoFrameType::kVideoFrameKey
                 : webrtc::VideoFrameType::kVideoFrameDelta};

    const int64_t t0 = webrtc::TimeMicros();
    encoder_->Encode(encode_frame, &types);
    total_encode_us_.fetch_add(webrtc::TimeMicros() - t0,
                               std::memory_order_relaxed);
  }

  std::shared_ptr<SharedBridgeHandle> bridge_;
  const uint32_t transceiver_id_;
  std::shared_ptr<webrtc::VideoEncoderFactory> encoder_factory_;
  webrtc::Environment env_;
  scoped_refptr<base::SequencedTaskRunner> encode_runner_;

  std::unique_ptr<webrtc::VideoEncoder> encoder_;
  std::atomic<RtciVideoCodecKind> desired_codec_{RtciVideoCodecKind::kVp8};
  RtciVideoCodecKind configured_codec_ = RtciVideoCodecKind::kVp8;
  int configured_width_ = 0;
  int configured_height_ = 0;
  int64_t first_frame_us_ = 0;
  uint16_t seq_num_ = 1;

  std::atomic<bool> stopped_{false};
  std::atomic<bool> in_flight_{false};
  std::atomic<bool> keyframe_requested_{true};
  std::atomic<bool> rate_dirty_{false};
  std::atomic<uint32_t> target_bitrate_bps_{1000000};
  std::atomic<uint32_t> ssrc_{0};
  std::atomic<uint32_t> frames_encoded_{0};
  std::atomic<uint32_t> key_frames_encoded_{0};
  std::atomic<uint32_t> frame_width_{0};
  std::atomic<uint32_t> frame_height_{0};
  std::atomic<int64_t> total_encode_us_{0};

  mutable std::mutex fps_mutex_;
  std::deque<int64_t> frame_times_us_;
};

// ============================================================================
// Video Receive Pipeline: rtci RTP -> VP8/VP9/H.264/AV1 Depacketizer -> Decoder -> RtciVideoTrack
// ============================================================================

class RtciVideoReceivePipeline : public webrtc::DecodedImageCallback {
 public:
  RtciVideoReceivePipeline(
      std::shared_ptr<SharedBridgeHandle> bridge,
      webrtc::scoped_refptr<RtciVideoTrack> target_track,
      std::shared_ptr<webrtc::VideoDecoderFactory> decoder_factory,
      webrtc::Environment env)
      : bridge_(std::move(bridge)),
        target_track_(std::move(target_track)),
        decoder_factory_(std::move(decoder_factory)),
        env_(std::move(env)),
        decode_runner_(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskPriority::USER_VISIBLE})) {}

  ~RtciVideoReceivePipeline() override { Stop(); }

  void Stop() {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    base::WaitableEvent done;
    decode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](RtciVideoReceivePipeline* self, base::WaitableEvent* ev) {
              if (self->decoder_) {
                self->decoder_->RegisterDecodeCompleteCallback(nullptr);
                self->decoder_->Release();
                self->decoder_.reset();
              }
              ev->Signal();
            },
            base::Unretained(this), base::Unretained(&done)));
    done.TimedWait(base::Seconds(2));
  }

  void OnRtpPacket(uint32_t ssrc, std::vector<uint8_t> pkt) {
    if (stopped_.load(std::memory_order_acquire) || pkt.size() < 13) {
      return;
    }
    decode_runner_->PostTask(
        FROM_HERE,
        base::BindOnce(&RtciVideoReceivePipeline::ProcessRtpOnWorker,
                       base::Unretained(this), ssrc, std::move(pkt)));
  }

  void FlushStats() {
    const uint32_t ssrc = ssrc_.load(std::memory_order_acquire);
    const uint32_t decoded = frames_decoded_.load(std::memory_order_acquire);
    const uint32_t received = frames_received_.load(std::memory_order_acquire);
    if (ssrc == 0 || (decoded == 0 && received == 0)) {
      return;
    }
    const uint32_t keyframes =
        key_frames_decoded_.load(std::memory_order_acquire);
    const uint32_t w = frame_width_.load(std::memory_order_acquire);
    const uint32_t h = frame_height_.load(std::memory_order_acquire);
    const double fps = ComputeFps();
    const double dec_sec =
        static_cast<double>(total_decode_us_.load(std::memory_order_acquire)) /
        1e6;
    std::lock_guard<std::mutex> lock(bridge_->mutex);
    if (bridge_->pc && !bridge_->closed) {
      rtci_cr_pc_update_decoder_stats(bridge_->pc, ssrc, received, decoded,
                                      keyframes, w, h, fps, dec_sec);
    }
  }

  // webrtc::DecodedImageCallback:
  int32_t Decoded(webrtc::VideoFrame& decoded_image) override {
    if (stopped_.load(std::memory_order_acquire)) {
      return 0;
    }
    const int64_t now_us = webrtc::TimeMicros();
    decoded_image.set_timestamp_us(now_us);
    const uint32_t count =
        frames_decoded_.fetch_add(1, std::memory_order_acq_rel) + 1;
    frame_width_.store(static_cast<uint32_t>(decoded_image.width()),
                       std::memory_order_relaxed);
    frame_height_.store(static_cast<uint32_t>(decoded_image.height()),
                        std::memory_order_relaxed);
    RecordFrameTime(now_us);
    if (target_track_) {
      target_track_->DeliverFrame(decoded_image);
    }
    if (count == 1 || (count % 15) == 0) {
      FlushStats();
    }
    return 0;
  }

 private:
  void RecordFrameTime(int64_t now_us) {
    std::lock_guard<std::mutex> lock(fps_mutex_);
    frame_times_us_.push_back(now_us);
    while (!frame_times_us_.empty() &&
           (now_us - frame_times_us_.front()) > 1000000) {
      frame_times_us_.pop_front();
    }
  }

  double ComputeFps() const {
    const int64_t now_us = webrtc::TimeMicros();
    std::lock_guard<std::mutex> lock(fps_mutex_);
    size_t recent = 0;
    for (int64_t t : frame_times_us_) {
      if ((now_us - t) <= 1000000) {
        recent++;
      }
    }
    return static_cast<double>(recent);
  }

  void ProcessRtpOnWorker(uint32_t ssrc, std::vector<uint8_t> pkt) {
    if (stopped_.load(std::memory_order_acquire) || pkt.size() < 13) {
      return;
    }
    if (ssrc != 0) {
      ssrc_.store(ssrc, std::memory_order_release);
    }

    const uint8_t b0 = pkt[0];
    if ((b0 >> 6) != 2) {
      return;
    }
    const bool has_padding = (b0 & 0x20) != 0;
    const bool has_ext = (b0 & 0x10) != 0;
    const size_t cc = b0 & 0x0F;
    const bool marker = (pkt[1] & 0x80) != 0;
    const uint8_t pt = pkt[1] & 0x7F;
    const uint32_t rtp_ts = (static_cast<uint32_t>(pkt[4]) << 24) |
                            (static_cast<uint32_t>(pkt[5]) << 16) |
                            (static_cast<uint32_t>(pkt[6]) << 8) |
                            static_cast<uint32_t>(pkt[7]);

    size_t pos = 12 + cc * 4;
    if (pos >= pkt.size()) {
      return;
    }
    if (has_ext) {
      if (pos + 4 > pkt.size()) {
        return;
      }
      const size_t ext_words =
          (static_cast<size_t>(pkt[pos + 2]) << 8) | pkt[pos + 3];
      pos += 4 + ext_words * 4;
      if (pos >= pkt.size()) {
        return;
      }
    }

    size_t end = pkt.size();
    if (has_padding) {
      const uint8_t pad = pkt.back();
      if (pad == 0 || pad > end - pos) {
        return;
      }
      end -= pad;
    }
    if (pos >= end) {
      return;
    }

    const RtciVideoCodecKind kind = VideoCodecForPayloadType(pt);
    if (kind != active_codec_) {
      frame_buf_.clear();
      have_frame_ = false;
      got_keyframe_ = false;
      frame_is_key_ = false;
      if (decoder_) {
        decoder_->RegisterDecodeCompleteCallback(nullptr);
        decoder_->Release();
        decoder_.reset();
      }
      active_codec_ = kind;
    }

    if (kind == RtciVideoCodecKind::kVp8) {
      // RFC 7741 VP8 payload descriptor.
      const uint8_t vp8_0 = pkt[pos++];
      const bool vp8_x = (vp8_0 & 0x80) != 0;
      const bool vp8_s = (vp8_0 & 0x10) != 0;
      if (vp8_x) {
        if (pos >= end) {
          return;
        }
        const uint8_t vp8_ext = pkt[pos++];
        const bool vp8_i = (vp8_ext & 0x80) != 0;
        const bool vp8_l = (vp8_ext & 0x40) != 0;
        const bool vp8_t = (vp8_ext & 0x20) != 0;
        const bool vp8_k = (vp8_ext & 0x10) != 0;
        if (vp8_i) {
          if (pos >= end) {
            return;
          }
          const bool m = (pkt[pos++] & 0x80) != 0;
          if (m) {
            if (pos >= end) {
              return;
            }
            pos++;
          }
        }
        if (vp8_l) {
          if (pos >= end) {
            return;
          }
          pos++;
        }
        if (vp8_t || vp8_k) {
          if (pos >= end) {
            return;
          }
          pos++;
        }
      }
      if (pos >= end) {
        return;
      }
      if (vp8_s || !have_frame_ || rtp_ts != current_ts_) {
        frame_buf_.clear();
        current_ts_ = rtp_ts;
        have_frame_ = vp8_s;
        frame_is_key_ = false;
      }
      if (!have_frame_) {
        return;
      }
      frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos, pkt.begin() + end);
      if (!marker || frame_buf_.empty()) {
        return;
      }
      frame_is_key_ = (frame_buf_[0] & 0x01) == 0;
    } else if (kind == RtciVideoCodecKind::kVp9) {
      // RFC 9628 VP9 payload descriptor.
      const uint8_t d0 = pkt[pos++];
      const bool has_i = (d0 & 0x80) != 0;
      const bool has_p = (d0 & 0x40) != 0;
      const bool has_l = (d0 & 0x20) != 0;
      const bool has_f = (d0 & 0x10) != 0;
      const bool is_b = (d0 & 0x08) != 0;
      const bool has_v = (d0 & 0x02) != 0;
      if (has_i) {
        if (pos >= end) {
          return;
        }
        const bool m = (pkt[pos++] & 0x80) != 0;
        if (m) {
          if (pos >= end) {
            return;
          }
          pos++;
        }
      }
      if (has_l) {
        if (pos >= end) {
          return;
        }
        pos++;
        if (!has_f) {
          if (pos >= end) {
            return;
          }
          pos++;
        }
      }
      if (has_p && has_f) {
        for (int n = 0; n < 3 && pos < end; ++n) {
          const uint8_t pd = pkt[pos++];
          if ((pd & 0x01) == 0) {
            break;
          }
        }
      }
      if (has_v) {
        if (pos >= end) {
          return;
        }
        const uint8_t ss = pkt[pos++];
        const size_t n_s = ((ss >> 5) & 0x07) + 1;
        const bool y = (ss & 0x10) != 0;
        const bool g = (ss & 0x08) != 0;
        if (y) {
          pos += n_s * 4;
        }
        if (g && pos < end) {
          const size_t n_g = pkt[pos++];
          for (size_t gi = 0; gi < n_g && pos < end; ++gi) {
            const uint8_t pg = pkt[pos++];
            const size_t r = (pg >> 2) & 0x03;
            pos += r;
          }
        }
      }
      if (pos >= end) {
        return;
      }
      if (is_b || !have_frame_ || rtp_ts != current_ts_) {
        frame_buf_.clear();
        current_ts_ = rtp_ts;
        have_frame_ = is_b;
        frame_is_key_ = !has_p;
      }
      if (!have_frame_) {
        return;
      }
      frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos, pkt.begin() + end);
      if (!marker || frame_buf_.empty()) {
        return;
      }
    } else if (kind == RtciVideoCodecKind::kH264) {
      // RFC 6184 H.264: Single NAL (1..23), STAP-A (24), FU-A (28) -> Annex-B.
      if (!have_frame_ || rtp_ts != current_ts_) {
        frame_buf_.clear();
        current_ts_ = rtp_ts;
        have_frame_ = true;
        frame_is_key_ = false;
      }
      const auto append_start_code = [&]() {
        frame_buf_.push_back(0x00);
        frame_buf_.push_back(0x00);
        frame_buf_.push_back(0x00);
        frame_buf_.push_back(0x01);
      };
      const uint8_t nal_hdr = pkt[pos];
      const uint8_t nal_type = nal_hdr & 0x1Fu;
      if (nal_type >= 1 && nal_type <= 23) {
        if (nal_type == 5 || nal_type == 7) {
          frame_is_key_ = true;
        }
        append_start_code();
        frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos,
                          pkt.begin() + end);
      } else if (nal_type == 24) {
        // STAP-A
        pos++;
        while (pos + 2 <= end) {
          const size_t nalu_sz =
              (static_cast<size_t>(pkt[pos]) << 8) | pkt[pos + 1];
          pos += 2;
          if (nalu_sz == 0 || pos + nalu_sz > end) {
            break;
          }
          const uint8_t inner_type = pkt[pos] & 0x1Fu;
          if (inner_type == 5 || inner_type == 7) {
            frame_is_key_ = true;
          }
          append_start_code();
          frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos,
                            pkt.begin() + pos + nalu_sz);
          pos += nalu_sz;
        }
      } else if (nal_type == 28 && pos + 2 <= end) {
        // FU-A
        const uint8_t fu_ind = pkt[pos];
        const uint8_t fu_hdr = pkt[pos + 1];
        const bool s = (fu_hdr & 0x80) != 0;
        const uint8_t orig_type = fu_hdr & 0x1Fu;
        if (s) {
          if (orig_type == 5 || orig_type == 7) {
            frame_is_key_ = true;
          }
          append_start_code();
          frame_buf_.push_back(
              static_cast<uint8_t>((fu_ind & 0xE0u) | orig_type));
        }
        frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos + 2,
                          pkt.begin() + end);
      }
      if (!marker || frame_buf_.empty()) {
        return;
      }
    } else {
      // RTP Payload Format for AV1: 1-byte Aggregation Header (Z|Y|W(2)|N).
      const uint8_t agg = pkt[pos++];
      const bool z = (agg & 0x80) != 0;
      const uint8_t w = (agg >> 4) & 0x03;
      const bool n = (agg & 0x08) != 0;
      if (!have_frame_ || rtp_ts != current_ts_) {
        if (z) {
          return;  // Continuation fragment without start.
        }
        frame_buf_.clear();
        current_ts_ = rtp_ts;
        have_frame_ = true;
        frame_is_key_ = n;
      } else if (n) {
        frame_is_key_ = true;
      }
      if (w == 1) {
        frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos,
                          pkt.begin() + end);
      } else {
        // W == 0 (all elements LEB128-prefixed) or W == 2/3 (last unprefixed).
        uint8_t elem_idx = 0;
        while (pos < end) {
          const bool has_len = (w == 0) || (elem_idx + 1 < w);
          if (!has_len) {
            frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos,
                              pkt.begin() + end);
            break;
          }
          size_t obu_len = 0;
          int shift = 0;
          bool ok = false;
          while (pos < end && shift < 28) {
            const uint8_t b = pkt[pos++];
            obu_len |= static_cast<size_t>(b & 0x7Fu) << shift;
            shift += 7;
            if ((b & 0x80u) == 0) {
              ok = true;
              break;
            }
          }
          if (!ok || pos + obu_len > end) {
            break;
          }
          frame_buf_.insert(frame_buf_.end(), pkt.begin() + pos,
                            pkt.begin() + pos + obu_len);
          pos += obu_len;
          elem_idx++;
        }
      }
      if (!marker || frame_buf_.empty()) {
        return;
      }
    }

    // Complete video frame assembled!
    frames_received_.fetch_add(1, std::memory_order_relaxed);
    const bool is_key = frame_is_key_;
    if (!got_keyframe_) {
      if (!is_key) {
        SendPliIfNeeded();
        frame_buf_.clear();
        have_frame_ = false;
        return;
      }
      got_keyframe_ = true;
    }
    if (is_key) {
      key_frames_decoded_.fetch_add(1, std::memory_order_relaxed);
    }

    if (!decoder_ && decoder_factory_) {
      webrtc::SdpVideoFormat fmt =
          PickSupportedVideoFormat(decoder_factory_.get(), active_codec_);
      decoder_ = decoder_factory_->Create(env_, fmt);
      if (decoder_) {
        webrtc::VideoDecoder::Settings settings;
        settings.set_codec_type(ToWebRtcVideoCodecType(active_codec_));
        settings.set_number_of_cores(2);
        if (!decoder_->Configure(settings)) {
          decoder_.reset();
        } else {
          decoder_->RegisterDecodeCompleteCallback(this);
        }
      }
    }

    if (decoder_) {
      webrtc::EncodedImage encoded;
      encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(
          frame_buf_.data(), frame_buf_.size()));
      encoded.SetRtpTimestamp(current_ts_);
      encoded._frameType = is_key ? webrtc::VideoFrameType::kVideoFrameKey
                                  : webrtc::VideoFrameType::kVideoFrameDelta;
      const int64_t t0 = webrtc::TimeMicros();
      const int32_t dec_err = decoder_->Decode(encoded, webrtc::TimeMillis());
      total_decode_us_.fetch_add(webrtc::TimeMicros() - t0,
                                 std::memory_order_relaxed);
      if (dec_err != 0) {
        got_keyframe_ = false;
        SendPliIfNeeded();
      }
    }

    frame_buf_.clear();
    have_frame_ = false;
    frame_is_key_ = false;
  }

  void SendPliIfNeeded() {
    const uint32_t media_ssrc = ssrc_.load(std::memory_order_acquire);
    if (media_ssrc == 0 || !bridge_->connected.load(std::memory_order_acquire)) {
      return;
    }
    const int64_t now_us = webrtc::TimeMicros();
    if (now_us - last_pli_us_ < 250000) {
      return;
    }
    last_pli_us_ = now_us;
    std::lock_guard<std::mutex> lock(bridge_->mutex);
    if (bridge_->pc && !bridge_->closed) {
      rtci_cr_pc_send_pli(bridge_->pc, media_ssrc);
    }
  }

  std::shared_ptr<SharedBridgeHandle> bridge_;
  webrtc::scoped_refptr<RtciVideoTrack> target_track_;
  std::shared_ptr<webrtc::VideoDecoderFactory> decoder_factory_;
  webrtc::Environment env_;
  scoped_refptr<base::SequencedTaskRunner> decode_runner_;

  std::unique_ptr<webrtc::VideoDecoder> decoder_;
  RtciVideoCodecKind active_codec_ = RtciVideoCodecKind::kVp8;
  std::vector<uint8_t> frame_buf_;
  uint32_t current_ts_ = 0;
  bool have_frame_ = false;
  bool got_keyframe_ = false;
  bool frame_is_key_ = false;
  int64_t last_pli_us_ = 0;

  std::atomic<bool> stopped_{false};
  std::atomic<uint32_t> ssrc_{0};
  std::atomic<uint32_t> frames_received_{0};
  std::atomic<uint32_t> frames_decoded_{0};
  std::atomic<uint32_t> key_frames_decoded_{0};
  std::atomic<uint32_t> frame_width_{0};
  std::atomic<uint32_t> frame_height_{0};
  std::atomic<int64_t> total_decode_us_{0};

  mutable std::mutex fps_mutex_;
  std::deque<int64_t> frame_times_us_;
};

class RtciRtpSender : public webrtc::RtpSenderInterface {
 public:
  RtciRtpSender(
      webrtc::MediaType media_type,
      std::string id,
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
      std::vector<std::string> stream_ids,
      std::vector<webrtc::RtpEncodingParameters> init_send_encodings,
      std::shared_ptr<SharedBridgeHandle> bridge,
      uint32_t rtci_transceiver_id,
      std::shared_ptr<webrtc::VideoEncoderFactory> encoder_factory,
      webrtc::scoped_refptr<webrtc::AudioEncoderFactory> audio_encoder_factory,
      webrtc::Environment env)
      : media_type_(media_type),
        id_(std::move(id)),
        stream_ids_(std::move(stream_ids)),
        init_send_encodings_(std::move(init_send_encodings)),
        bridge_(std::move(bridge)),
        rtci_transceiver_id_(rtci_transceiver_id),
        encoder_factory_(std::move(encoder_factory)),
        audio_encoder_factory_(std::move(audio_encoder_factory)),
        env_(std::move(env)) {
    parameters_.encodings = init_send_encodings_;
    if (parameters_.encodings.empty()) {
      parameters_.encodings.emplace_back();
    }
    if (track) {
      AttachTrackLocked(std::move(track));
    }
  }

  ~RtciRtpSender() override { DetachAndStop(); }

  void DetachAndStop() {
    webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> old_track;
    std::unique_ptr<RtciVideoSendPipeline> old_video;
    std::unique_ptr<RtciAudioSendPipeline> old_audio;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      old_track = std::move(track_);
      old_video = std::move(video_pipeline_);
      old_audio = std::move(audio_pipeline_);
    }
    if (old_track && old_video &&
        old_track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind) {
      static_cast<webrtc::VideoTrackInterface*>(old_track.get())
          ->RemoveSink(old_video.get());
    }
    if (old_track && old_audio &&
        old_track->kind() == webrtc::MediaStreamTrackInterface::kAudioKind) {
      static_cast<webrtc::AudioTrackInterface*>(old_track.get())
          ->RemoveSink(old_audio.get());
    }
    if (old_video) {
      old_video->Stop();
    }
    if (old_audio) {
      old_audio->Stop();
    }
  }

  void RequestKeyFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (video_pipeline_) {
      video_pipeline_->RequestKeyFrame();
    }
  }

  void SetTargetBitrate(uint64_t bitrate_bps) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (video_pipeline_) {
      video_pipeline_->SetTargetBitrate(bitrate_bps);
    }
  }

  uint32_t rtci_transceiver_id() const { return rtci_transceiver_id_; }

  uint32_t video_ssrc() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return video_pipeline_ ? video_pipeline_->ssrc() : 0;
  }

  void SetPreferredVideoCodec(RtciVideoCodecKind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    preferred_video_codec_ = kind;
    if (video_pipeline_) {
      video_pipeline_->SetCodec(kind);
    }
  }

  void FlushStats() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (video_pipeline_) {
      video_pipeline_->FlushStats();
    }
  }

  bool SetTrack(webrtc::MediaStreamTrackInterface* track) override {
    DetachAndStop();
    if (track) {
      std::lock_guard<std::mutex> lock(mutex_);
      AttachTrackLocked(
          webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface>(track));
    }
    return true;
  }
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track()
      const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return track_;
  }
  webrtc::scoped_refptr<webrtc::DtlsTransportInterface> dtls_transport()
      const override {
    return nullptr;
  }
  uint32_t ssrc() const override {
    std::lock_guard<std::mutex> lock(bridge_->mutex);
    if (bridge_->pc && !bridge_->closed) {
      return rtci_cr_pc_transceiver_ssrc(bridge_->pc, rtci_transceiver_id_);
    }
    return 0;
  }
  webrtc::MediaType media_type() const override { return media_type_; }
  std::string id() const override { return id_; }
  std::vector<std::string> stream_ids() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stream_ids_;
  }
  void SetStreams(const std::vector<std::string>& stream_ids) override {
    std::lock_guard<std::mutex> lock(mutex_);
    stream_ids_ = stream_ids;
  }
  std::vector<webrtc::RtpEncodingParameters> init_send_encodings()
      const override {
    return init_send_encodings_;
  }
  webrtc::RtpParameters GetParameters() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    webrtc::RtpParameters out = parameters_;
    if (out.transaction_id.empty()) {
      out.transaction_id = id_ + "-tx";
    }
    if (out.encodings.empty()) {
      webrtc::RtpEncodingParameters enc;
      enc.active = true;
      out.encodings.push_back(std::move(enc));
    }
    return out;
  }
  webrtc::RTCError SetParameters(
      const webrtc::RtpParameters& parameters) override {
    std::lock_guard<std::mutex> lock(mutex_);
    parameters_ = parameters;
    if (video_pipeline_ && !parameters_.encodings.empty() &&
        parameters_.encodings[0].max_bitrate_bps.has_value() &&
        *parameters_.encodings[0].max_bitrate_bps > 0) {
      video_pipeline_->SetTargetBitrate(
          static_cast<uint64_t>(*parameters_.encodings[0].max_bitrate_bps));
    }
    return webrtc::RTCError::OK();
  }
  void SetParametersAsync(
      const webrtc::RtpParameters& parameters,
      webrtc::SetParametersCallback callback) override {
    webrtc::RTCError err = SetParameters(parameters);
    if (callback) {
      std::move(callback)(std::move(err));
    }
  }
  webrtc::scoped_refptr<webrtc::DtmfSenderInterface> GetDtmfSender()
      const override {
    return nullptr;
  }
  void SetFrameEncryptor(
      webrtc::scoped_refptr<webrtc::FrameEncryptorInterface> /*enc*/) override {
  }
  webrtc::scoped_refptr<webrtc::FrameEncryptorInterface> GetFrameEncryptor()
      const override {
    return nullptr;
  }

 private:
  void AttachTrackLocked(
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track) {
    track_ = std::move(track);
    if (track_ && media_type_ == webrtc::MediaType::VIDEO &&
        track_->kind() == webrtc::MediaStreamTrackInterface::kVideoKind &&
        encoder_factory_) {
      video_pipeline_ = std::make_unique<RtciVideoSendPipeline>(
          bridge_, rtci_transceiver_id_, encoder_factory_, env_,
          preferred_video_codec_);
      static_cast<webrtc::VideoTrackInterface*>(track_.get())
          ->AddOrUpdateSink(video_pipeline_.get(), webrtc::VideoSinkWants());
    } else if (track_ && media_type_ == webrtc::MediaType::AUDIO &&
               track_->kind() ==
                   webrtc::MediaStreamTrackInterface::kAudioKind &&
               audio_encoder_factory_) {
      audio_pipeline_ = std::make_unique<RtciAudioSendPipeline>(
          bridge_, rtci_transceiver_id_, audio_encoder_factory_, env_);
      static_cast<webrtc::AudioTrackInterface*>(track_.get())
          ->AddSink(audio_pipeline_.get());
    }
  }

  const webrtc::MediaType media_type_;
  const std::string id_;
  mutable std::mutex mutex_;
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track_;
  std::vector<std::string> stream_ids_;
  std::vector<webrtc::RtpEncodingParameters> init_send_encodings_;
  webrtc::RtpParameters parameters_;
  std::shared_ptr<SharedBridgeHandle> bridge_;
  const uint32_t rtci_transceiver_id_;
  std::shared_ptr<webrtc::VideoEncoderFactory> encoder_factory_;
  webrtc::scoped_refptr<webrtc::AudioEncoderFactory> audio_encoder_factory_;
  webrtc::Environment env_;
  std::unique_ptr<RtciVideoSendPipeline> video_pipeline_;
  std::unique_ptr<RtciAudioSendPipeline> audio_pipeline_;
  RtciVideoCodecKind preferred_video_codec_ = RtciVideoCodecKind::kVp8;
};

class RtciRtpReceiver : public webrtc::RtpReceiverInterface {
 public:
  RtciRtpReceiver(
      webrtc::MediaType media_type,
      std::string id,
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
      webrtc::scoped_refptr<RtciVideoTrack> video_track = nullptr,
      webrtc::scoped_refptr<RtciAudioTrack> audio_track = nullptr)
      : media_type_(media_type),
        id_(std::move(id)),
        track_(std::move(track)),
        video_track_(std::move(video_track)),
        audio_track_(std::move(audio_track)) {}

  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track()
      const override {
    return track_;
  }
  webrtc::scoped_refptr<RtciVideoTrack> rtci_video_track() const {
    return video_track_;
  }
  webrtc::scoped_refptr<RtciAudioTrack> rtci_audio_track() const {
    return audio_track_;
  }
  webrtc::MediaType media_type() const override { return media_type_; }
  std::string id() const override { return id_; }
  std::vector<std::string> stream_ids() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stream_ids_;
  }
  void SetStreamIds(std::vector<std::string> ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    stream_ids_ = std::move(ids);
  }
  webrtc::RtpParameters GetParameters() const override { return {}; }
  void SetObserver(
      webrtc::RtpReceiverObserverInterface* /*observer*/) override {}
  void SetJitterBufferMinimumDelay(
      std::optional<double> /*delay_seconds*/) override {}

 private:
  const webrtc::MediaType media_type_;
  const std::string id_;
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track_;
  webrtc::scoped_refptr<RtciVideoTrack> video_track_;
  webrtc::scoped_refptr<RtciAudioTrack> audio_track_;
  mutable std::mutex mutex_;
  std::vector<std::string> stream_ids_;
};

class RtciRtpTransceiver : public webrtc::RtpTransceiverInterface {
 public:
  RtciRtpTransceiver(
      uint32_t rtci_transceiver_id,
      webrtc::MediaType media_type,
      webrtc::scoped_refptr<RtciRtpSender> sender,
      webrtc::scoped_refptr<RtciRtpReceiver> receiver,
      webrtc::RtpTransceiverDirection direction,
      std::shared_ptr<SharedBridgeHandle> bridge = nullptr)
      : rtci_transceiver_id_(rtci_transceiver_id),
        media_type_(media_type),
        sender_(std::move(sender)),
        receiver_(std::move(receiver)),
        direction_(direction),
        bridge_(std::move(bridge)) {}

  uint32_t rtci_id() const { return rtci_transceiver_id_; }
  webrtc::scoped_refptr<RtciRtpSender> rtci_sender() const { return sender_; }
  webrtc::scoped_refptr<RtciRtpReceiver> rtci_receiver() const {
    return receiver_;
  }

  void SetMid(std::string mid) {
    std::lock_guard<std::mutex> lock(mutex_);
    mid_ = std::move(mid);
  }
  void SetCurrentDirection(webrtc::RtpTransceiverDirection dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    current_direction_ = dir;
  }
  void SetFiredDirection(webrtc::RtpTransceiverDirection dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    fired_direction_ = dir;
  }

  webrtc::MediaType media_type() const override { return media_type_; }
  std::optional<std::string> mid() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return mid_;
  }
  webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender() const override {
    return sender_;
  }
  webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver()
      const override {
    return receiver_;
  }
  bool stopped() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopped_;
  }
  bool stopping() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopped_;
  }
  webrtc::RtpTransceiverDirection direction() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return direction_;
  }
  webrtc::RTCError SetDirectionWithError(
      webrtc::RtpTransceiverDirection new_direction) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      direction_ = new_direction;
    }
    if (bridge_) {
      RtciCrTransceiverDirection mapped = RTCI_CR_DIR_SENDRECV;
      switch (new_direction) {
        case webrtc::RtpTransceiverDirection::kSendRecv:
          mapped = RTCI_CR_DIR_SENDRECV;
          break;
        case webrtc::RtpTransceiverDirection::kSendOnly:
          mapped = RTCI_CR_DIR_SENDONLY;
          break;
        case webrtc::RtpTransceiverDirection::kRecvOnly:
          mapped = RTCI_CR_DIR_RECVONLY;
          break;
        case webrtc::RtpTransceiverDirection::kInactive:
        case webrtc::RtpTransceiverDirection::kStopped:
          mapped = RTCI_CR_DIR_INACTIVE;
          break;
      }
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        rtci_cr_pc_set_transceiver_direction(bridge_->pc, rtci_transceiver_id_,
                                             mapped);
      }
    }
    return webrtc::RTCError::OK();
  }
  std::optional<webrtc::RtpTransceiverDirection> current_direction()
      const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_direction_;
  }
  std::optional<webrtc::RtpTransceiverDirection> fired_direction()
      const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return fired_direction_;
  }
  webrtc::RTCError StopStandard() override {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    direction_ = webrtc::RtpTransceiverDirection::kStopped;
    return webrtc::RTCError::OK();
  }
  void StopInternal() override {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    direction_ = webrtc::RtpTransceiverDirection::kStopped;
  }
  webrtc::RTCError SetCodecPreferences(
      std::span<webrtc::RtpCodecCapability> codecs) override {
    std::optional<RtciVideoCodecKind> chosen_video;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      codec_preferences_.assign(codecs.begin(), codecs.end());
      if (media_type_ == webrtc::MediaType::VIDEO) {
        for (const auto& c : codec_preferences_) {
          if (auto kind = VideoCodecFromName(c.name)) {
            chosen_video = *kind;
            break;
          }
        }
      }
    }
    if (chosen_video && sender_) {
      sender_->SetPreferredVideoCodec(*chosen_video);
    }
    return webrtc::RTCError::OK();
  }
  std::vector<webrtc::RtpCodecCapability> codec_preferences() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return codec_preferences_;
  }
  std::vector<webrtc::RtpHeaderExtensionCapability>
  GetHeaderExtensionsToNegotiate() const override {
    return {};
  }
  std::vector<webrtc::RtpHeaderExtensionCapability>
  GetNegotiatedHeaderExtensions() const override {
    return {};
  }
  webrtc::RTCError SetHeaderExtensionsToNegotiate(
      std::span<const webrtc::RtpHeaderExtensionCapability> /*exts*/) override {
    return webrtc::RTCError::OK();
  }

 private:
  const uint32_t rtci_transceiver_id_;
  const webrtc::MediaType media_type_;
  webrtc::scoped_refptr<RtciRtpSender> sender_;
  webrtc::scoped_refptr<RtciRtpReceiver> receiver_;

  mutable std::mutex mutex_;
  std::optional<std::string> mid_;
  bool stopped_ = false;
  webrtc::RtpTransceiverDirection direction_;
  std::optional<webrtc::RtpTransceiverDirection> current_direction_;
  std::optional<webrtc::RtpTransceiverDirection> fired_direction_;
  std::vector<webrtc::RtpCodecCapability> codec_preferences_;
  std::shared_ptr<SharedBridgeHandle> bridge_;
};

// ============================================================================
// RtciWebRtcPeerConnection (webrtc::PeerConnectionInterface)
// ============================================================================

class RtciWebRtcPeerConnection : public webrtc::PeerConnectionInterface {
 public:
  struct CallbackContext : public std::enable_shared_from_this<CallbackContext> {
    std::mutex mutex;
    std::recursive_mutex dispatch_mutex;
    bool alive = true;
    RtciWebRtcPeerConnection* pc = nullptr;
    webrtc::Thread* signaling_thread = nullptr;
  };

  RtciWebRtcPeerConnection(const RTCConfiguration& config,
                           webrtc::PeerConnectionObserver* observer,
                           RtciPeerConnectionDeps deps)
      : config_(config),
        observer_(observer),
        signaling_thread_(deps.signaling_thread),
        env_(deps.env.has_value() ? std::move(*deps.env)
                                  : webrtc::CreateEnvironment()),
        video_encoder_factory_(std::move(deps.video_encoder_factory)),
        video_decoder_factory_(std::move(deps.video_decoder_factory)),
        audio_encoder_factory_(std::move(deps.audio_encoder_factory)),
        audio_decoder_factory_(std::move(deps.audio_decoder_factory)),
        tracer_(std::move(deps.tracer)),
        bridge_(std::make_shared<SharedBridgeHandle>()),
        cb_ctx_(std::make_shared<CallbackContext>()),
        disable_non_proxied_udp_(deps.disable_non_proxied_udp) {
    cb_ctx_->pc = this;
    cb_ctx_->signaling_thread = signaling_thread_;
    if (deps.network_thread && deps.socket_factory) {
      socket_broker_ = std::make_unique<RtciChromiumSocketBroker>(
          deps.network_thread, deps.socket_factory, deps.network_manager, env_,
          deps.default_public_interface_only);
    }
  }

  webrtc::RTCError Initialize() {
    RtciCrFactory* factory = GetGlobalRtciFactory();
    if (!factory) {
      return webrtc::RTCError(webrtc::RTCErrorType::INTERNAL_ERROR,
                              LastBridgeError("rtci_cr_factory_create failed"));
    }

    const std::string config_json =
        SerializeConfigToJson(config_, disable_non_proxied_udp_);
    const RtciCrCallbacks cbs = BuildCallbacks();

    RtciCrPeerConnection* raw_pc = nullptr;
    if (socket_broker_) {
      const RtciCrSocketOps sops = socket_broker_->BuildSocketOps();
      raw_pc = rtci_cr_pc_create_ex(factory, config_json.c_str(), &cbs,
                                    cb_ctx_.get(), &sops, socket_broker_.get());
    } else {
      raw_pc = rtci_cr_pc_create(factory, config_json.c_str(), &cbs,
                                 cb_ctx_.get());
    }
    if (!raw_pc) {
      return webrtc::RTCError(webrtc::RTCErrorType::INTERNAL_ERROR,
                              LastBridgeError("rtci_cr_pc_create failed"));
    }

    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      bridge_->pc = raw_pc;
    }
    return webrtc::RTCError::OK();
  }

  // --------------------------------------------------------------------------
  // Media Tracks & Transceivers
  // --------------------------------------------------------------------------

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpSenderInterface>>
  AddTrack(webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
           const std::vector<std::string>& stream_ids) override {
    return AddTrack(std::move(track), stream_ids, {});
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpSenderInterface>>
  AddTrack(
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
      const std::vector<std::string>& stream_ids,
      const std::vector<webrtc::RtpEncodingParameters>& init_send_encodings)
      override {
    if (!track) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "track is null");
    }
    webrtc::RtpTransceiverInit init;
    init.direction = webrtc::RtpTransceiverDirection::kSendRecv;
    init.stream_ids = stream_ids;
    init.send_encodings = init_send_encodings;
    auto tx_or_err = AddTransceiver(std::move(track), init);
    if (!tx_or_err.ok()) {
      return tx_or_err.MoveError();
    }
    return tx_or_err.value()->sender();
  }

  webrtc::RTCError RemoveTrackOrError(
      webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender) override {
    if (!sender) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "sender is null");
    }
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    sender->SetTrack(nullptr);
    return webrtc::RTCError::OK();
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  AddTransceiver(
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track) override {
    return AddTransceiver(std::move(track), webrtc::RtpTransceiverInit());
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  AddTransceiver(webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
                 const webrtc::RtpTransceiverInit& init) override {
    if (!track) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "track is null");
    }
    webrtc::MediaType media_type = webrtc::MediaType::UNSUPPORTED;
    if (track->kind() == webrtc::MediaStreamTrackInterface::kAudioKind) {
      media_type = webrtc::MediaType::AUDIO;
    } else if (track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind) {
      media_type = webrtc::MediaType::VIDEO;
    } else {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "unsupported track kind");
    }
    return AddTransceiverInternal(media_type, std::move(track), init);
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  AddTransceiver(webrtc::MediaType media_type) override {
    return AddTransceiver(media_type, webrtc::RtpTransceiverInit());
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  AddTransceiver(webrtc::MediaType media_type,
                 const webrtc::RtpTransceiverInit& init) override {
    return AddTransceiverInternal(media_type, nullptr, init);
  }

  std::vector<webrtc::scoped_refptr<webrtc::RtpSenderInterface>> GetSenders()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::vector<webrtc::scoped_refptr<webrtc::RtpSenderInterface>> out;
    out.reserve(transceivers_.size());
    for (const auto& tx : transceivers_) {
      out.push_back(tx->sender());
    }
    return out;
  }

  std::vector<webrtc::scoped_refptr<webrtc::RtpReceiverInterface>>
  GetReceivers() const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::vector<webrtc::scoped_refptr<webrtc::RtpReceiverInterface>> out;
    out.reserve(transceivers_.size());
    for (const auto& tx : transceivers_) {
      out.push_back(tx->receiver());
    }
    return out;
  }

  std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  GetTransceivers() const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>> out;
    out.reserve(transceivers_.size());
    for (const auto& tx : transceivers_) {
      out.push_back(tx);
    }
    return out;
  }

  // --------------------------------------------------------------------------
  // Statistics
  // --------------------------------------------------------------------------

  bool GetStats(webrtc::StatsObserver* observer,
                webrtc::MediaStreamTrackInterface* /*track*/,
                StatsOutputLevel /*level*/) override {
    if (!observer) {
      return false;
    }
    webrtc::scoped_refptr<webrtc::StatsObserver> obs(observer);
    PostToSignalingThread([obs = std::move(obs)]() {
      webrtc::StatsReports empty;
      obs->OnComplete(empty);
    });
    return true;
  }

  void GetStats(webrtc::RTCStatsCollectorCallback* callback) override {
    if (!callback) {
      return;
    }
    webrtc::scoped_refptr<webrtc::RTCStatsCollectorCallback> cb(callback);
    FlushMediaStats();
    std::string stats_json = FetchStatsJson();
    auto report = ParseStatsReportFromJson(stats_json);
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [cb = std::move(cb), report = std::move(report)]() {
            cb->OnStatsDelivered(report);
          });
    } else {
      cb->OnStatsDelivered(report);
    }
  }

  void GetStats(
      webrtc::scoped_refptr<webrtc::RtpSenderInterface> /*selector*/,
      webrtc::scoped_refptr<webrtc::RTCStatsCollectorCallback> callback)
      override {
    GetStats(callback.get());
  }

  void GetStats(
      webrtc::scoped_refptr<webrtc::RtpReceiverInterface> /*selector*/,
      webrtc::scoped_refptr<webrtc::RTCStatsCollectorCallback> callback)
      override {
    GetStats(callback.get());
  }

  // --------------------------------------------------------------------------
  // DataChannels
  // --------------------------------------------------------------------------

  webrtc::RTCErrorOr<webrtc::scoped_refptr<DataChannelInterface>>
  CreateDataChannelOrError(const std::string& label,
                           const webrtc::DataChannelInit* config) override {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }

    webrtc::DataChannelInit init;
    if (config) {
      init = *config;
    }

    int32_t max_retransmits = init.maxRetransmits.value_or(-1);
    int32_t max_packet_life_time = init.maxRetransmitTime.value_or(-1);

    int64_t dc_id_or_err = -static_cast<int64_t>(RTCI_CR_ERR_CLOSED);
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        dc_id_or_err = rtci_cr_pc_create_data_channel(
            bridge_->pc, label.c_str(), init.ordered, max_retransmits,
            max_packet_life_time);
      }
    }
    if (dc_id_or_err < 0) {
      return StatusToRtcError(static_cast<RtciCrStatus>(-dc_id_or_err),
                              "rtci_cr_pc_create_data_channel");
    }

    const uint32_t dc_id = static_cast<uint32_t>(dc_id_or_err);
    auto dc = webrtc::make_ref_counted<RtciWebRtcDataChannel>(
        bridge_, dc_id, label, init, DataChannelInterface::kConnecting);
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      data_channels_[dc_id] = dc;
    }
    return webrtc::scoped_refptr<DataChannelInterface>(dc);
  }

  // --------------------------------------------------------------------------
  // Session Descriptions & JSEP
  // --------------------------------------------------------------------------

  const webrtc::SessionDescriptionInterface* local_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (pending_local_description_) {
      return pending_local_description_.get();
    }
    return current_local_description_.get();
  }

  const webrtc::SessionDescriptionInterface* remote_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (pending_remote_description_) {
      return pending_remote_description_.get();
    }
    return current_remote_description_.get();
  }

  const webrtc::SessionDescriptionInterface* current_local_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return current_local_description_.get();
  }

  const webrtc::SessionDescriptionInterface* current_remote_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return current_remote_description_.get();
  }

  const webrtc::SessionDescriptionInterface* pending_local_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return pending_local_description_.get();
  }

  const webrtc::SessionDescriptionInterface* pending_remote_description()
      const override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return pending_remote_description_.get();
  }

  void RestartIce() override {
    ice_restart_pending_.store(true, std::memory_order_release);
    if (IsClosed()) {
      return;
    }
    auto self_ctx = cb_ctx_;
    PostToSignalingThread([self_ctx = std::move(self_ctx)]() {
      std::lock_guard<std::recursive_mutex> dispatch_lock(
          self_ctx->dispatch_mutex);
      RtciWebRtcPeerConnection* pc = nullptr;
      {
        std::lock_guard<std::mutex> lock(self_ctx->mutex);
        if (!self_ctx->alive || !self_ctx->pc) {
          return;
        }
        pc = self_ctx->pc;
      }
      pc->FireNegotiationNeededOnSignalingThread();
    });
  }

  void CreateOffer(webrtc::CreateSessionDescriptionObserver* observer,
                   const RTCOfferAnswerOptions& options) override {
    if (!observer) {
      return;
    }
    if (IsClosed()) {
      observer->OnFailure(webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                                           "PeerConnection is closed"));
      return;
    }

    const bool do_ice_restart =
        options.ice_restart ||
        ice_restart_pending_.exchange(false, std::memory_order_acq_rel);

    char* sdp_ptr = nullptr;
    size_t sdp_len = 0;
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_pc_create_offer(bridge_->pc, do_ice_restart, &sdp_ptr,
                                         &sdp_len);
      }
    }
    if (status != RTCI_CR_OK) {
      observer->OnFailure(
          StatusToRtcError(status, "rtci_cr_pc_create_offer"));
      return;
    }

    const std::string sdp = TakeBridgeString(sdp_ptr, sdp_len);
    webrtc::SdpParseError parse_error;
    auto desc = webrtc::CreateSessionDescription(webrtc::SdpType::kOffer, sdp,
                                                 &parse_error);
    if (!desc) {
      observer->OnFailure(webrtc::RTCError(
          webrtc::RTCErrorType::INTERNAL_ERROR,
          "Failed to parse rtci offer SDP: " + parse_error.description));
      return;
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      last_created_offer_raw_sdp_ = sdp;
      last_created_offer_webrtc_sdp_ = desc->ToString();
    }
    desc->RelinquishThreadOwnership();
    observer->OnSuccess(desc.release());
  }

  void CreateAnswer(webrtc::CreateSessionDescriptionObserver* observer,
                    const RTCOfferAnswerOptions& /*options*/) override {
    if (!observer) {
      return;
    }
    if (IsClosed()) {
      observer->OnFailure(webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                                           "PeerConnection is closed"));
      return;
    }

    char* sdp_ptr = nullptr;
    size_t sdp_len = 0;
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_pc_create_answer(bridge_->pc, &sdp_ptr, &sdp_len);
      }
    }
    if (status != RTCI_CR_OK) {
      observer->OnFailure(
          StatusToRtcError(status, "rtci_cr_pc_create_answer"));
      return;
    }

    const std::string sdp = TakeBridgeString(sdp_ptr, sdp_len);
    webrtc::SdpParseError parse_error;
    auto desc = webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer, sdp,
                                                 &parse_error);
    if (!desc) {
      observer->OnFailure(webrtc::RTCError(
          webrtc::RTCErrorType::INTERNAL_ERROR,
          "Failed to parse rtci answer SDP: " + parse_error.description));
      return;
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      last_created_answer_raw_sdp_ = sdp;
      last_created_answer_webrtc_sdp_ = desc->ToString();
    }
    desc->RelinquishThreadOwnership();
    observer->OnSuccess(desc.release());
  }

  void SetLocalDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> desc,
      webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface>
          observer) override {
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           desc = std::move(desc), observer = std::move(observer)]() mutable {
            webrtc::RTCError err = self->ApplyLocalDescription(std::move(desc));
            if (observer) {
              observer->OnSetLocalDescriptionComplete(std::move(err));
            }
          });
      return;
    }
    webrtc::RTCError err = ApplyLocalDescription(std::move(desc));
    if (observer) {
      observer->OnSetLocalDescriptionComplete(std::move(err));
    }
  }

  void SetLocalDescription(
      webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface>
          observer) override {
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           observer = std::move(observer)]() mutable {
            std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
            webrtc::RTCError err = self->CreateImplicitLocalDescription(&desc);
            if (err.ok()) {
              err = self->ApplyLocalDescription(std::move(desc));
            }
            if (observer) {
              observer->OnSetLocalDescriptionComplete(std::move(err));
            }
          });
      return;
    }
    // Implicit SetLocalDescription(): create offer or answer based on
    // current signaling state per W3C WebRTC 1.0.
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
    webrtc::RTCError err = CreateImplicitLocalDescription(&desc);
    if (err.ok()) {
      err = ApplyLocalDescription(std::move(desc));
    }
    if (observer) {
      observer->OnSetLocalDescriptionComplete(std::move(err));
    }
  }

  void SetLocalDescription(webrtc::SetSessionDescriptionObserver* observer,
                           webrtc::SessionDescriptionInterface* desc) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> owned(desc);
    webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(observer);
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           owned = std::move(owned), obs = std::move(obs)]() mutable {
            webrtc::RTCError err =
                self->ApplyLocalDescription(std::move(owned));
            if (obs) {
              if (err.ok()) {
                obs->OnSuccess();
              } else {
                obs->OnFailure(std::move(err));
              }
            }
          });
      return;
    }
    webrtc::RTCError err = ApplyLocalDescription(std::move(owned));
    if (obs) {
      if (err.ok()) {
        obs->OnSuccess();
      } else {
        obs->OnFailure(std::move(err));
      }
    }
  }

  void SetLocalDescription(
      webrtc::SetSessionDescriptionObserver* observer) override {
    webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(observer);
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           obs = std::move(obs)]() mutable {
            std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
            webrtc::RTCError err = self->CreateImplicitLocalDescription(&desc);
            if (err.ok()) {
              err = self->ApplyLocalDescription(std::move(desc));
            }
            if (obs) {
              if (err.ok()) {
                obs->OnSuccess();
              } else {
                obs->OnFailure(std::move(err));
              }
            }
          });
      return;
    }
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
    webrtc::RTCError err = CreateImplicitLocalDescription(&desc);
    if (err.ok()) {
      err = ApplyLocalDescription(std::move(desc));
    }
    if (obs) {
      if (err.ok()) {
        obs->OnSuccess();
      } else {
        obs->OnFailure(std::move(err));
      }
    }
  }

  void SetRemoteDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> desc,
      webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface>
          observer) override {
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           desc = std::move(desc), observer = std::move(observer)]() mutable {
            webrtc::RTCError err =
                self->ApplyRemoteDescription(std::move(desc));
            if (observer) {
              observer->OnSetRemoteDescriptionComplete(std::move(err));
            }
          });
      return;
    }
    webrtc::RTCError err = ApplyRemoteDescription(std::move(desc));
    if (observer) {
      observer->OnSetRemoteDescriptionComplete(std::move(err));
    }
  }

  void SetRemoteDescription(
      webrtc::SetSessionDescriptionObserver* observer,
      webrtc::SessionDescriptionInterface* desc) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> owned(desc);
    webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(observer);
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           owned = std::move(owned), obs = std::move(obs)]() mutable {
            webrtc::RTCError err =
                self->ApplyRemoteDescription(std::move(owned));
            if (obs) {
              if (err.ok()) {
                obs->OnSuccess();
              } else {
                obs->OnFailure(std::move(err));
              }
            }
          });
      return;
    }
    webrtc::RTCError err = ApplyRemoteDescription(std::move(owned));
    if (obs) {
      if (err.ok()) {
        obs->OnSuccess();
      } else {
        obs->OnFailure(std::move(err));
      }
    }
  }

  bool ShouldFireNegotiationNeededEvent(uint32_t event_id) override {
    return !IsClosed() &&
           event_id == negotiation_needed_event_id_.load(
                           std::memory_order_acquire);
  }

  // --------------------------------------------------------------------------
  // Configuration & ICE Candidates
  // --------------------------------------------------------------------------

  RTCConfiguration GetConfiguration() override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return config_;
  }

  webrtc::RTCError SetConfiguration(const RTCConfiguration& config) override {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    config_ = config;
    return webrtc::RTCError::OK();
  }

  bool AddIceCandidate(const webrtc::IceCandidate* candidate) override {
    return AddIceCandidateInternal(candidate).ok();
  }

  void AddIceCandidate(std::unique_ptr<webrtc::IceCandidate> candidate,
                       std::function<void(webrtc::RTCError)> callback) override {
    if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
      signaling_thread_->PostTask(
          [self = webrtc::scoped_refptr<RtciWebRtcPeerConnection>(this),
           candidate = std::move(candidate),
           callback = std::move(callback)]() mutable {
            webrtc::RTCError err =
                self->AddIceCandidateInternal(candidate.get());
            if (callback) {
              callback(std::move(err));
            }
          });
      return;
    }
    webrtc::RTCError err = AddIceCandidateInternal(candidate.get());
    if (callback) {
      callback(std::move(err));
    }
  }

  bool RemoveIceCandidate(const webrtc::IceCandidate* /*candidate*/) override {
    return true;
  }

  // --------------------------------------------------------------------------
  // Bitrate, Audio, Transports, State Accessors, Event Logs
  // --------------------------------------------------------------------------

  webrtc::RTCError SetBitrate(
      const webrtc::BitrateSettings& /*bitrate*/) override {
    return webrtc::RTCError::OK();
  }

  void ReconfigureBandwidthEstimation(
      const webrtc::BandwidthEstimationSettings& /*settings*/) override {}

  void SetAudioPlayout(bool /*playout*/) override {}
  void SetAudioRecording(bool /*recording*/) override {}

  webrtc::scoped_refptr<webrtc::DtlsTransportInterface>
  LookupDtlsTransportByMid(const std::string& /*mid*/) override {
    return nullptr;
  }

  webrtc::scoped_refptr<webrtc::SctpTransportInterface> GetSctpTransport()
      const override {
    return sctp_transport_;
  }

  SignalingState signaling_state() override {
    return signaling_state_.load(std::memory_order_acquire);
  }

  IceConnectionState ice_connection_state() override {
    return ice_connection_state_.load(std::memory_order_acquire);
  }

  IceConnectionState standardized_ice_connection_state() override {
    return ice_connection_state_.load(std::memory_order_acquire);
  }

  PeerConnectionState peer_connection_state() override {
    return connection_state_.load(std::memory_order_acquire);
  }

  IceGatheringState ice_gathering_state() override {
    return ice_gathering_state_.load(std::memory_order_acquire);
  }

  std::optional<bool> can_trickle_ice_candidates() override { return true; }

  void AddAdaptationResource(
      webrtc::scoped_refptr<webrtc::Resource> /*resource*/) override {}

  bool StartRtcEventLog(std::unique_ptr<webrtc::RtcEventLogOutput> /*output*/,
                        int64_t /*output_period_ms*/) override {
    return false;
  }

  bool StartRtcEventLog(
      std::unique_ptr<webrtc::RtcEventLogOutput> /*output*/) override {
    return false;
  }

  void StopRtcEventLog() override {}

  void SetDataChannelEventObserver(
      std::unique_ptr<webrtc::DataChannelEventObserverInterface> observer)
      override {
    std::lock_guard<std::mutex> lock(state_mutex_);
    dc_event_observer_ = std::move(observer);
  }

  void Close() override {
    {
      std::lock_guard<std::recursive_mutex> dispatch_lock(
          cb_ctx_->dispatch_mutex);
      observer_ = nullptr;
    }
    bridge_->connected.store(false, std::memory_order_release);

    StopMediaPipelines();

    RtciCrPeerConnection* raw_pc = nullptr;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (!bridge_->closed) {
        bridge_->closed = true;
        raw_pc = bridge_->pc;
      }
    }
    if (raw_pc) {
      rtci_cr_pc_close(raw_pc);
    }

    signaling_state_.store(kClosed, std::memory_order_release);
    ice_connection_state_.store(kIceConnectionClosed,
                                std::memory_order_release);
    connection_state_.store(PeerConnectionState::kClosed,
                            std::memory_order_release);

    std::vector<webrtc::scoped_refptr<RtciWebRtcDataChannel>> channels;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      channels.reserve(data_channels_.size());
      for (auto& [id, dc] : data_channels_) {
        channels.push_back(dc);
      }
    }
    for (auto& dc : channels) {
      dc->OnBridgeStateChange(DataChannelInterface::kClosed);
    }
  }

  webrtc::Thread* signaling_thread() const override {
    return signaling_thread_;
  }

 protected:
  ~RtciWebRtcPeerConnection() override {
    // 1. Stop any future observer/signaling dispatch and wait for any in-flight
    //    signaling-thread callback to finish before tearing down `this`.
    {
      std::lock_guard<std::recursive_mutex> dispatch_lock(
          cb_ctx_->dispatch_mutex);
      std::lock_guard<std::mutex> ctx_lock(cb_ctx_->mutex);
      cb_ctx_->alive = false;
      cb_ctx_->pc = nullptr;
      observer_ = nullptr;
    }
    bridge_->connected.store(false, std::memory_order_release);

    // 2. Detach senders and stop video encode/decode pipelines before destroying
    //    the Rust peer connection.
    StopMediaPipelines();

    // 3. Detach raw bridge handle so DataChannels cannot call into freed `pc`,
    //    then destroy the Rust handle outside the lock (blocks until the Tokio
    //    event pump exits and all ChromiumUdpSockets close cleanly).
    RtciCrPeerConnection* raw_pc = nullptr;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      bridge_->closed = true;
      raw_pc = bridge_->pc;
      bridge_->pc = nullptr;
    }
    if (raw_pc) {
      rtci_cr_pc_destroy(raw_pc);
    }

    // 4. Destroy socket broker ONLY after `rtci_cr_pc_destroy` has returned and
    //    dropped every `ChromiumUdpSocket`.
    socket_broker_.reset();
  }

 private:
  bool IsClosed() const {
    return signaling_state_.load(std::memory_order_acquire) == kClosed;
  }

  void PostToSignalingThread(absl::AnyInvocable<void() &&> task) {
    if (signaling_thread_) {
      signaling_thread_->PostTask(std::move(task));
    } else {
      std::move(task)();
    }
  }

  std::string FetchStatsJson() {
    char* json_ptr = nullptr;
    size_t json_len = 0;
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc) {
        status =
            rtci_cr_pc_get_stats_json(bridge_->pc, &json_ptr, &json_len);
      }
    }
    if (status != RTCI_CR_OK) {
      return "{}";
    }
    return TakeBridgeString(json_ptr, json_len);
  }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>
  AddTransceiverInternal(
      webrtc::MediaType media_type,
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
      const webrtc::RtpTransceiverInit& init) {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    RtciCrMediaKind kind;
    if (media_type == webrtc::MediaType::AUDIO) {
      kind = RTCI_CR_MEDIA_AUDIO;
    } else if (media_type == webrtc::MediaType::VIDEO) {
      kind = RTCI_CR_MEDIA_VIDEO;
    } else {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "unsupported media type");
    }

    int64_t tx_id_or_err = -static_cast<int64_t>(RTCI_CR_ERR_CLOSED);
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        tx_id_or_err = rtci_cr_pc_add_transceiver(
            bridge_->pc, kind, ToRtciDirection(init.direction));
      }
    }
    if (tx_id_or_err < 0) {
      return StatusToRtcError(static_cast<RtciCrStatus>(-tx_id_or_err),
                              "rtci_cr_pc_add_transceiver");
    }

    const uint32_t tx_id = static_cast<uint32_t>(tx_id_or_err);
    const std::string id_suffix = base::NumberToString(tx_id);
    auto sender = webrtc::make_ref_counted<RtciRtpSender>(
        media_type, "rtci-sender-" + id_suffix, std::move(track),
        init.stream_ids, init.send_encodings, bridge_, tx_id,
        video_encoder_factory_, audio_encoder_factory_, env_);

    webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> recv_track;
    webrtc::scoped_refptr<RtciVideoTrack> rtci_video_track;
    webrtc::scoped_refptr<RtciAudioTrack> rtci_audio_track;
    if (media_type == webrtc::MediaType::AUDIO) {
      rtci_audio_track = webrtc::make_ref_counted<RtciAudioTrack>(
          "rtci-remote-audio-" + id_suffix);
      recv_track = rtci_audio_track;
    } else {
      rtci_video_track = webrtc::make_ref_counted<RtciVideoTrack>(
          "rtci-remote-video-" + id_suffix);
      recv_track = rtci_video_track;
    }
    auto receiver = webrtc::make_ref_counted<RtciRtpReceiver>(
        media_type, "rtci-receiver-" + id_suffix, std::move(recv_track),
        rtci_video_track, rtci_audio_track);

    auto transceiver = webrtc::make_ref_counted<RtciRtpTransceiver>(
        tx_id, media_type, std::move(sender), std::move(receiver),
        init.direction, bridge_);
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      transceivers_.push_back(transceiver);
      if (rtci_video_track && video_decoder_factory_) {
        std::lock_guard<std::mutex> rx_lock(rx_mutex_);
        video_rx_pipelines_.push_back(std::make_shared<RtciVideoReceivePipeline>(
            bridge_, rtci_video_track, video_decoder_factory_, env_));
      } else if (rtci_audio_track && audio_decoder_factory_) {
        std::lock_guard<std::mutex> rx_lock(rx_mutex_);
        audio_rx_pipelines_.push_back(std::make_shared<RtciAudioReceivePipeline>(
            rtci_audio_track, audio_decoder_factory_, env_));
      }
    }
    return webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>(transceiver);
  }

  void StopMediaPipelines() {
    std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> txs;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      txs = transceivers_;
    }
    for (auto& tx : txs) {
      if (tx->rtci_sender()) {
        tx->rtci_sender()->DetachAndStop();
      }
      if (tx->rtci_receiver() && tx->rtci_receiver()->rtci_video_track()) {
        tx->rtci_receiver()->rtci_video_track()->SetEnded();
      }
      if (tx->rtci_receiver() && tx->rtci_receiver()->rtci_audio_track()) {
        tx->rtci_receiver()->rtci_audio_track()->SetEnded();
      }
    }
    std::vector<std::shared_ptr<RtciVideoReceivePipeline>> rx_list;
    std::vector<std::shared_ptr<RtciAudioReceivePipeline>> audio_rx_list;
    {
      std::lock_guard<std::mutex> rx_lock(rx_mutex_);
      rx_list.swap(video_rx_pipelines_);
      ssrc_to_rx_.clear();
      audio_rx_list.swap(audio_rx_pipelines_);
      ssrc_to_audio_rx_.clear();
    }
    for (auto& rx : rx_list) {
      rx->Stop();
    }
    for (auto& arx : audio_rx_list) {
      arx->Stop();
    }
  }

  void FlushMediaStats() {
    std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> txs;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      txs = transceivers_;
    }
    for (auto& tx : txs) {
      if (tx->rtci_sender()) {
        tx->rtci_sender()->FlushStats();
      }
    }
    std::vector<std::shared_ptr<RtciVideoReceivePipeline>> rx_list;
    {
      std::lock_guard<std::mutex> rx_lock(rx_mutex_);
      rx_list = video_rx_pipelines_;
    }
    for (auto& rx : rx_list) {
      rx->FlushStats();
    }
  }

  void SyncTransceiversFromDescription(
      const webrtc::SessionDescriptionInterface* desc,
      bool is_remote,
      webrtc::SdpType sdp_type) {
    if (!desc || !desc->description()) {
      return;
    }
    const bool negotiated = (sdp_type == webrtc::SdpType::kAnswer);
    std::lock_guard<std::mutex> lock(state_mutex_);

    for (const auto& content : desc->description()->contents()) {
      if (content.type != webrtc::MediaProtocolType::kRtp ||
          !content.media_description()) {
        continue;
      }
      const auto* media_desc = content.media_description();
      const webrtc::MediaType mtype = media_desc->type();
      if (mtype != webrtc::MediaType::AUDIO &&
          mtype != webrtc::MediaType::VIDEO) {
        continue;
      }
      const std::string mid = content.mid();

      webrtc::scoped_refptr<RtciRtpTransceiver> matched;
      for (const auto& tx : transceivers_) {
        if (tx->mid().has_value() && *tx->mid() == mid) {
          matched = tx;
          break;
        }
      }
      if (!matched) {
        for (const auto& tx : transceivers_) {
          if (!tx->mid().has_value() && tx->media_type() == mtype) {
            matched = tx;
            break;
          }
        }
      }
      if (!matched && is_remote) {
        const uint32_t synth_id =
            static_cast<uint32_t>(transceivers_.size() + 1000);
        const std::string id_suffix = base::NumberToString(synth_id);
        auto sender = webrtc::make_ref_counted<RtciRtpSender>(
            mtype, "rtci-sender-" + id_suffix, nullptr,
            std::vector<std::string>{},
            std::vector<webrtc::RtpEncodingParameters>{}, bridge_, synth_id,
            video_encoder_factory_, audio_encoder_factory_, env_);

        webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> recv_track;
        webrtc::scoped_refptr<RtciVideoTrack> rtci_video_track;
        webrtc::scoped_refptr<RtciAudioTrack> rtci_audio_track;
        if (mtype == webrtc::MediaType::AUDIO) {
          rtci_audio_track = webrtc::make_ref_counted<RtciAudioTrack>(
              "rtci-remote-audio-" + id_suffix);
          recv_track = rtci_audio_track;
        } else {
          rtci_video_track = webrtc::make_ref_counted<RtciVideoTrack>(
              "rtci-remote-video-" + id_suffix);
          recv_track = rtci_video_track;
        }
        auto receiver = webrtc::make_ref_counted<RtciRtpReceiver>(
            mtype, "rtci-receiver-" + id_suffix, std::move(recv_track),
            rtci_video_track, rtci_audio_track);

        matched = webrtc::make_ref_counted<RtciRtpTransceiver>(
            synth_id, mtype, std::move(sender), std::move(receiver),
            webrtc::RtpTransceiverDirection::kRecvOnly, bridge_);
        transceivers_.push_back(matched);
        if (rtci_video_track && video_decoder_factory_) {
          std::lock_guard<std::mutex> rx_lock(rx_mutex_);
          video_rx_pipelines_.push_back(
              std::make_shared<RtciVideoReceivePipeline>(
                  bridge_, rtci_video_track, video_decoder_factory_, env_));
        } else if (rtci_audio_track && audio_decoder_factory_) {
          std::lock_guard<std::mutex> rx_lock(rx_mutex_);
          audio_rx_pipelines_.push_back(
              std::make_shared<RtciAudioReceivePipeline>(
                  rtci_audio_track, audio_decoder_factory_, env_));
        }
      }

      if (!matched) {
        continue;
      }
      if (!mid.empty()) {
        matched->SetMid(mid);
      }
      if (is_remote && matched->rtci_receiver()) {
        std::vector<std::string> remote_stream_ids;
        for (const auto& sp : media_desc->streams()) {
          for (const auto& sid : sp.stream_ids()) {
            if (!sid.empty() &&
                std::find(remote_stream_ids.begin(), remote_stream_ids.end(),
                          sid) == remote_stream_ids.end()) {
              remote_stream_ids.push_back(sid);
            }
          }
        }
        if (remote_stream_ids.empty() &&
            (media_desc->direction() ==
                 webrtc::RtpTransceiverDirection::kSendRecv ||
             media_desc->direction() ==
                 webrtc::RtpTransceiverDirection::kSendOnly)) {
          remote_stream_ids.push_back("rtci-stream-" + mid);
        }
        if (!remote_stream_ids.empty()) {
          matched->rtci_receiver()->SetStreamIds(std::move(remote_stream_ids));
        }
      }
      if (is_remote) {
        const auto remote_dir = media_desc->direction();
        const bool remote_sends =
            (remote_dir == webrtc::RtpTransceiverDirection::kSendRecv ||
             remote_dir == webrtc::RtpTransceiverDirection::kSendOnly);
        const auto local_dir = matched->direction();
        const bool local_sends =
            (local_dir == webrtc::RtpTransceiverDirection::kSendRecv ||
             local_dir == webrtc::RtpTransceiverDirection::kSendOnly);
        if (remote_sends) {
          matched->SetFiredDirection(
              local_sends ? webrtc::RtpTransceiverDirection::kSendRecv
                          : webrtc::RtpTransceiverDirection::kRecvOnly);
        } else {
          matched->SetFiredDirection(
              local_sends ? webrtc::RtpTransceiverDirection::kSendOnly
                          : webrtc::RtpTransceiverDirection::kInactive);
        }
      }
      if (negotiated) {
        matched->SetCurrentDirection(matched->direction());
      }
    }
  }

  webrtc::RTCError CreateImplicitLocalDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface>* out_desc) {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    const SignalingState st = signaling_state();
    const bool create_answer =
        (st == kHaveRemoteOffer || st == kHaveLocalPrAnswer);

    char* sdp_ptr = nullptr;
    size_t sdp_len = 0;
    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        if (create_answer) {
          status = rtci_cr_pc_create_answer(bridge_->pc, &sdp_ptr, &sdp_len);
        } else {
          const bool do_ice_restart =
              ice_restart_pending_.exchange(false, std::memory_order_acq_rel);
          status = rtci_cr_pc_create_offer(bridge_->pc, do_ice_restart,
                                           &sdp_ptr, &sdp_len);
        }
      }
    }
    if (status != RTCI_CR_OK) {
      return StatusToRtcError(
          status,
          create_answer ? "rtci_cr_pc_create_answer" : "rtci_cr_pc_create_offer");
    }

    const std::string sdp = TakeBridgeString(sdp_ptr, sdp_len);
    const webrtc::SdpType sdp_type =
        create_answer ? webrtc::SdpType::kAnswer : webrtc::SdpType::kOffer;
    webrtc::SdpParseError parse_error;
    auto desc = webrtc::CreateSessionDescription(sdp_type, sdp, &parse_error);
    if (!desc) {
      return webrtc::RTCError(
          webrtc::RTCErrorType::INTERNAL_ERROR,
          "Failed to parse implicit SDP: " + parse_error.description);
    }
    desc->RelinquishThreadOwnership();
    *out_desc = std::move(desc);
    return webrtc::RTCError::OK();
  }

  webrtc::RTCError ApplyLocalDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    if (!desc) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "SessionDescription is null");
    }

    const webrtc::SdpType sdp_type = desc->GetType();
    std::string sdp;
    if (sdp_type != webrtc::SdpType::kRollback) {
      sdp = desc->ToString();
      // Blink round-trips our SDP through libwebrtc's parser/serializer, which
      // subtly normalizes attributes/order; substitute the exact verbatim SDP
      // produced by rtci when the application did not modify the description.
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (sdp_type == webrtc::SdpType::kOffer &&
          !last_created_offer_raw_sdp_.empty() &&
          sdp == last_created_offer_webrtc_sdp_) {
        sdp = last_created_offer_raw_sdp_;
      } else if (sdp_type == webrtc::SdpType::kAnswer &&
                 !last_created_answer_raw_sdp_.empty() &&
                 sdp == last_created_answer_webrtc_sdp_) {
        sdp = last_created_answer_raw_sdp_;
      }
    }

    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_pc_set_local_description(
            bridge_->pc, ToRtciSdpType(sdp_type),
            sdp.empty() ? nullptr : sdp.c_str());
      }
    }
    if (status != RTCI_CR_OK) {
      return StatusToRtcError(status, "rtci_cr_pc_set_local_description");
    }

    desc->RelinquishThreadOwnership();
    SyncTransceiversFromDescription(desc.get(), /*is_remote=*/false, sdp_type);
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      switch (sdp_type) {
        case webrtc::SdpType::kOffer:
          pending_local_description_ = std::move(desc);
          signaling_state_.store(kHaveLocalOffer, std::memory_order_release);
          break;
        case webrtc::SdpType::kPrAnswer:
          pending_local_description_ = std::move(desc);
          signaling_state_.store(kHaveLocalPrAnswer, std::memory_order_release);
          break;
        case webrtc::SdpType::kAnswer:
          current_local_description_ = std::move(desc);
          pending_local_description_.reset();
          if (pending_remote_description_) {
            current_remote_description_ =
                std::move(pending_remote_description_);
          }
          signaling_state_.store(kStable, std::memory_order_release);
          break;
        case webrtc::SdpType::kRollback:
          pending_local_description_.reset();
          signaling_state_.store(kStable, std::memory_order_release);
          break;
      }
    }
    return webrtc::RTCError::OK();
  }

  webrtc::RTCError ApplyRemoteDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> desc) {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }
    if (!desc) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                              "SessionDescription is null");
    }

    const webrtc::SdpType sdp_type = desc->GetType();
    std::string sdp;
    if (sdp_type != webrtc::SdpType::kRollback) {
      sdp = desc->ToString();
      // Blink round-trips our SDP through libwebrtc's parser/serializer, which
      // subtly normalizes attributes/order; substitute the exact verbatim SDP
      // produced by rtci when the application did not modify the description.
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (sdp_type == webrtc::SdpType::kOffer &&
          !last_created_offer_raw_sdp_.empty() &&
          sdp == last_created_offer_webrtc_sdp_) {
        sdp = last_created_offer_raw_sdp_;
      } else if (sdp_type == webrtc::SdpType::kAnswer &&
                 !last_created_answer_raw_sdp_.empty() &&
                 sdp == last_created_answer_webrtc_sdp_) {
        sdp = last_created_answer_raw_sdp_;
      }
    }

    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_pc_set_remote_description(
            bridge_->pc, ToRtciSdpType(sdp_type),
            sdp.empty() ? nullptr : sdp.c_str());
      }
    }
    if (status != RTCI_CR_OK) {
      return StatusToRtcError(status, "rtci_cr_pc_set_remote_description");
    }

    desc->RelinquishThreadOwnership();
    SyncTransceiversFromDescription(desc.get(), /*is_remote=*/true, sdp_type);
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      switch (sdp_type) {
        case webrtc::SdpType::kOffer:
          pending_remote_description_ = std::move(desc);
          signaling_state_.store(kHaveRemoteOffer, std::memory_order_release);
          break;
        case webrtc::SdpType::kPrAnswer:
          pending_remote_description_ = std::move(desc);
          signaling_state_.store(kHaveRemotePrAnswer,
                                 std::memory_order_release);
          break;
        case webrtc::SdpType::kAnswer:
          current_remote_description_ = std::move(desc);
          pending_remote_description_.reset();
          if (pending_local_description_) {
            current_local_description_ = std::move(pending_local_description_);
          }
          signaling_state_.store(kStable, std::memory_order_release);
          break;
        case webrtc::SdpType::kRollback:
          pending_remote_description_.reset();
          signaling_state_.store(kStable, std::memory_order_release);
          break;
      }
    }
    return webrtc::RTCError::OK();
  }

  webrtc::RTCError AddIceCandidateInternal(
      const webrtc::IceCandidate* candidate) {
    if (IsClosed()) {
      return webrtc::RTCError(webrtc::RTCErrorType::INVALID_STATE,
                              "PeerConnection is closed");
    }

    std::string cand_sdp;
    std::string sdp_mid;
    int32_t mline_index = -1;
    if (candidate) {
      cand_sdp = candidate->ToString();
      sdp_mid = candidate->sdp_mid();
      mline_index = candidate->sdp_mline_index();
    }

    RtciCrStatus status = RTCI_CR_ERR_CLOSED;
    {
      std::lock_guard<std::mutex> lock(bridge_->mutex);
      if (bridge_->pc && !bridge_->closed) {
        status = rtci_cr_pc_add_ice_candidate(
            bridge_->pc, cand_sdp.c_str(),
            sdp_mid.empty() ? nullptr : sdp_mid.c_str(), mline_index);
      }
    }
    if (status != RTCI_CR_OK) {
      return StatusToRtcError(status, "rtci_cr_pc_add_ice_candidate");
    }

    if (candidate) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      webrtc::SessionDescriptionInterface* target =
          pending_remote_description_ ? pending_remote_description_.get()
                                      : current_remote_description_.get();
      if (target) {
        target->AddCandidate(candidate);
        target->RelinquishThreadOwnership();
      }
    }
    return webrtc::RTCError::OK();
  }

  // --------------------------------------------------------------------------
  // Event Dispatch on Signaling Thread
  // --------------------------------------------------------------------------

  void FireNegotiationNeededOnSignalingThread() {
    if (!observer_ || IsClosed()) {
      return;
    }
    const uint32_t event_id =
        negotiation_needed_event_id_.fetch_add(1, std::memory_order_acq_rel) +
        1;
    observer_->OnNegotiationNeededEvent(event_id);
  }

  void OnIceCandidateOnSignalingThread(std::string candidate_sdp,
                                       std::optional<std::string> sdp_mid,
                                       int32_t sdp_mline_index) {
    if (!observer_ || IsClosed()) {
      return;
    }
    // Blink's RTCPeerConnectionHandler::Observer::OnIceCandidate DCHECKs
    // `!sdp.empty()`; end-of-candidates is signaled via OnIceGatheringChange.
    if (candidate_sdp.empty()) {
      return;
    }

    const std::string mid = sdp_mid.value_or(std::string());
    const int mline = sdp_mline_index >= 0 ? sdp_mline_index : 0;
    webrtc::SdpParseError error;
    auto ice_cand =
        webrtc::IceCandidate::Create(mid, mline, candidate_sdp, &error);
    if (!ice_cand) {
      DLOG(WARNING) << "rtci: failed to parse gathered ICE candidate: "
                    << error.description << " (" << candidate_sdp << ")";
      return;
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      webrtc::SessionDescriptionInterface* target =
          pending_local_description_ ? pending_local_description_.get()
                                     : current_local_description_.get();
      if (target) {
        target->AddCandidate(ice_cand.get());
        target->RelinquishThreadOwnership();
      }
    }
    observer_->OnIceCandidate(ice_cand.get());
  }

  void OnConnectionStateOnSignalingThread(RtciCrConnectionState state) {
    const auto mapped = FromRtciConnectionState(state);
    connection_state_.store(mapped, std::memory_order_release);
    const bool is_conn = (mapped == PeerConnectionState::kConnected);
    bridge_->connected.store(is_conn, std::memory_order_release);
    if (is_conn) {
      std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> txs;
      {
        std::lock_guard<std::mutex> lock(state_mutex_);
        txs = transceivers_;
      }
      for (auto& tx : txs) {
        if (tx->rtci_sender()) {
          tx->rtci_sender()->RequestKeyFrame();
        }
      }
    }
    if (observer_) {
      observer_->OnConnectionChange(mapped);
    }
  }

  void OnIceConnectionStateOnSignalingThread(RtciCrIceConnectionState state) {
    const auto mapped = FromRtciIceConnectionState(state);
    ice_connection_state_.store(mapped, std::memory_order_release);
    if (observer_) {
      observer_->OnIceConnectionChange(mapped);
      observer_->OnStandardizedIceConnectionChange(mapped);
    }
  }

  void OnIceGatheringStateOnSignalingThread(RtciCrIceGatheringState state) {
    const auto mapped = FromRtciIceGatheringState(state);
    ice_gathering_state_.store(mapped, std::memory_order_release);
    if (observer_) {
      observer_->OnIceGatheringChange(mapped);
    }
  }

  void OnSignalingStateOnSignalingThread(RtciCrSignalingState state) {
    const auto mapped = FromRtciSignalingState(state);
    signaling_state_.store(mapped, std::memory_order_release);
    if (observer_) {
      observer_->OnSignalingChange(mapped);
    }
  }

  void OnDataChannelOnSignalingThread(uint32_t dc_id, std::string label) {
    if (!observer_ || IsClosed()) {
      return;
    }
    webrtc::scoped_refptr<RtciWebRtcDataChannel> dc;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      auto it = data_channels_.find(dc_id);
      if (it != data_channels_.end()) {
        dc = it->second;
      } else {
        webrtc::DataChannelInit init;
        init.id = static_cast<int>(dc_id);
        dc = webrtc::make_ref_counted<RtciWebRtcDataChannel>(
            bridge_, dc_id, std::move(label), init,
            DataChannelInterface::kOpen);
        data_channels_[dc_id] = dc;
      }
    }
    observer_->OnDataChannel(dc);
  }

  void OnDataChannelOpenOnSignalingThread(uint32_t dc_id) {
    webrtc::scoped_refptr<RtciWebRtcDataChannel> dc;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      auto it = data_channels_.find(dc_id);
      if (it != data_channels_.end()) {
        dc = it->second;
      }
    }
    if (dc) {
      dc->OnBridgeStateChange(DataChannelInterface::kOpen);
    }
  }

  void OnDataChannelCloseOnSignalingThread(uint32_t dc_id) {
    webrtc::scoped_refptr<RtciWebRtcDataChannel> dc;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      auto it = data_channels_.find(dc_id);
      if (it != data_channels_.end()) {
        dc = it->second;
      }
    }
    if (dc) {
      dc->OnBridgeStateChange(DataChannelInterface::kClosed);
    }
  }

  void OnDataChannelMessageOnSignalingThread(uint32_t dc_id,
                                             std::vector<uint8_t> payload,
                                             bool is_binary) {
    webrtc::scoped_refptr<RtciWebRtcDataChannel> dc;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      auto it = data_channels_.find(dc_id);
      if (it != data_channels_.end()) {
        dc = it->second;
      }
    }
    if (dc) {
      dc->OnBridgeMessage(std::move(payload), is_binary);
    }
  }

  // --------------------------------------------------------------------------
  // Static C Callback Trampolines (invoked on Tokio worker threads)
  // --------------------------------------------------------------------------

  template <typename Fn>
  static void DispatchToSignaling(void* user_data, Fn&& fn) {
    auto* raw_ctx = static_cast<CallbackContext*>(user_data);
    if (!raw_ctx) {
      return;
    }
    std::shared_ptr<CallbackContext> self_ctx;
    webrtc::Thread* sig = nullptr;
    {
      std::lock_guard<std::mutex> lock(raw_ctx->mutex);
      if (!raw_ctx->alive || !raw_ctx->pc || !raw_ctx->signaling_thread) {
        return;
      }
      self_ctx = raw_ctx->shared_from_this();
      sig = raw_ctx->signaling_thread;
    }

    sig->PostTask([self_ctx = std::move(self_ctx),
                   fn = std::forward<Fn>(fn)]() mutable {
      std::lock_guard<std::recursive_mutex> dispatch_lock(
          self_ctx->dispatch_mutex);
      RtciWebRtcPeerConnection* pc = nullptr;
      {
        std::lock_guard<std::mutex> lock(self_ctx->mutex);
        if (!self_ctx->alive || !self_ctx->pc) {
          return;
        }
        pc = self_ctx->pc;
      }
      fn(pc);
    });
  }

  static RtciCrCallbacks BuildCallbacks() {
    RtciCrCallbacks cbs{};
    cbs.on_ice_candidate = &HandleIceCandidate;
    cbs.on_connection_state = &HandleConnectionState;
    cbs.on_ice_connection_state = &HandleIceConnectionState;
    cbs.on_ice_gathering_state = &HandleIceGatheringState;
    cbs.on_signaling_state = &HandleSignalingState;
    cbs.on_negotiation_needed = &HandleNegotiationNeeded;
    cbs.on_data_channel = &HandleDataChannel;
    cbs.on_data_channel_open = &HandleDataChannelOpen;
    cbs.on_data_channel_close = &HandleDataChannelClose;
    cbs.on_data_channel_message = &HandleDataChannelMessage;
    cbs.on_rtp_packet = &HandleRtpPacket;
    cbs.on_keyframe_request = &HandleKeyFrameRequest;
    cbs.on_target_bitrate = &HandleTargetBitrate;
    return cbs;
  }

  void DispatchKeyFrameRequest(uint32_t tx_id, uint32_t ssrc) {
    std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> txs;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      txs = transceivers_;
    }
    bool matched_any = false;
    for (auto& tx : txs) {
      auto sender = tx->rtci_sender();
      if (!sender) {
        continue;
      }
      if ((tx_id != UINT32_MAX && tx->rtci_id() == tx_id) ||
          (ssrc != 0 && sender->video_ssrc() == ssrc)) {
        sender->RequestKeyFrame();
        matched_any = true;
      }
    }
    if (!matched_any) {
      for (auto& tx : txs) {
        if (auto sender = tx->rtci_sender()) {
          sender->RequestKeyFrame();
        }
      }
    }
  }

  void DispatchTargetBitrate(uint32_t tx_id, uint32_t ssrc, uint64_t bps) {
    std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> txs;
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      txs = transceivers_;
    }
    bool matched_any = false;
    for (auto& tx : txs) {
      auto sender = tx->rtci_sender();
      if (!sender) {
        continue;
      }
      if ((tx_id != UINT32_MAX && tx->rtci_id() == tx_id) ||
          (ssrc != 0 && sender->video_ssrc() == ssrc)) {
        sender->SetTargetBitrate(bps);
        matched_any = true;
      }
    }
    if (!matched_any) {
      for (auto& tx : txs) {
        if (auto sender = tx->rtci_sender()) {
          sender->SetTargetBitrate(bps);
        }
      }
    }
  }

  static void HandleKeyFrameRequest(void* user_data,
                                    uint32_t tx_id,
                                    uint32_t ssrc) {
    if (!user_data) {
      return;
    }
    auto* raw_ctx = static_cast<CallbackContext*>(user_data);
    std::lock_guard<std::mutex> lock(raw_ctx->mutex);
    if (!raw_ctx->alive || !raw_ctx->pc) {
      return;
    }
    raw_ctx->pc->DispatchKeyFrameRequest(tx_id, ssrc);
  }

  static void HandleTargetBitrate(void* user_data,
                                  uint32_t tx_id,
                                  uint32_t ssrc,
                                  uint64_t bitrate_bps) {
    if (!user_data || bitrate_bps == 0) {
      return;
    }
    auto* raw_ctx = static_cast<CallbackContext*>(user_data);
    std::lock_guard<std::mutex> lock(raw_ctx->mutex);
    if (!raw_ctx->alive || !raw_ctx->pc) {
      return;
    }
    raw_ctx->pc->DispatchTargetBitrate(tx_id, ssrc, bitrate_bps);
  }

  void DispatchInboundRtp(uint32_t ssrc, std::vector<uint8_t> pkt) {
    if (pkt.size() < 12) {
      return;
    }
    const uint8_t pt = pkt[1] & 0x7F;
    const bool is_audio =
        (pt == 111 || pt == 63 || pt == 9 || pt == 0 || pt == 8 || pt == 13);
    if (is_audio) {
      std::shared_ptr<RtciAudioReceivePipeline> audio_target;
      {
        std::lock_guard<std::mutex> lock(rx_mutex_);
        auto it = ssrc_to_audio_rx_.find(ssrc);
        if (it != ssrc_to_audio_rx_.end()) {
          audio_target = it->second;
        } else if (!audio_rx_pipelines_.empty()) {
          for (const auto& candidate : audio_rx_pipelines_) {
            bool used = false;
            for (const auto& [existing_ssrc, existing_rx] : ssrc_to_audio_rx_) {
              if (existing_rx == candidate) {
                used = true;
                break;
              }
            }
            if (!used) {
              audio_target = candidate;
              break;
            }
          }
          if (!audio_target) {
            audio_target = audio_rx_pipelines_.front();
          }
          if (ssrc != 0 && audio_target) {
            ssrc_to_audio_rx_[ssrc] = audio_target;
          }
        }
      }
      if (audio_target) {
        audio_target->OnRtpPacket(ssrc, std::move(pkt));
      }
      return;
    }

    std::shared_ptr<RtciVideoReceivePipeline> target;
    {
      std::lock_guard<std::mutex> lock(rx_mutex_);
      auto it = ssrc_to_rx_.find(ssrc);
      if (it != ssrc_to_rx_.end()) {
        target = it->second;
      } else if (!video_rx_pipelines_.empty()) {
        for (const auto& candidate : video_rx_pipelines_) {
          bool used = false;
          for (const auto& [existing_ssrc, existing_rx] : ssrc_to_rx_) {
            if (existing_rx == candidate) {
              used = true;
              break;
            }
          }
          if (!used) {
            target = candidate;
            break;
          }
        }
        if (!target) {
          target = video_rx_pipelines_.front();
        }
        if (ssrc != 0 && target) {
          ssrc_to_rx_[ssrc] = target;
        }
      }
    }
    if (target) {
      target->OnRtpPacket(ssrc, std::move(pkt));
    }
  }

  static void HandleRtpPacket(void* user_data,
                              uint32_t ssrc,
                              const uint8_t* rtp_bytes,
                              size_t len) {
    if (!user_data || !rtp_bytes || len < 13) {
      return;
    }
    auto* raw_ctx = static_cast<CallbackContext*>(user_data);
    std::vector<uint8_t> copy(rtp_bytes, rtp_bytes + len);
    std::lock_guard<std::mutex> lock(raw_ctx->mutex);
    if (!raw_ctx->alive || !raw_ctx->pc) {
      return;
    }
    raw_ctx->pc->DispatchInboundRtp(ssrc, std::move(copy));
  }

  static void HandleIceCandidate(void* user_data,
                                 const char* candidate,
                                 const char* sdp_mid,
                                 int32_t sdp_mline_index) {
    std::string cand_copy = candidate ? std::string(candidate) : std::string();
    std::optional<std::string> mid_copy =
        sdp_mid ? std::optional<std::string>(sdp_mid) : std::nullopt;
    DispatchToSignaling(
        user_data,
        [cand_copy = std::move(cand_copy), mid_copy = std::move(mid_copy),
         sdp_mline_index](RtciWebRtcPeerConnection* pc) mutable {
          pc->OnIceCandidateOnSignalingThread(
              std::move(cand_copy), std::move(mid_copy), sdp_mline_index);
        });
  }

  static void HandleConnectionState(void* user_data,
                                    RtciCrConnectionState state) {
    DispatchToSignaling(user_data, [state](RtciWebRtcPeerConnection* pc) {
      pc->OnConnectionStateOnSignalingThread(state);
    });
  }

  static void HandleIceConnectionState(void* user_data,
                                       RtciCrIceConnectionState state) {
    DispatchToSignaling(user_data, [state](RtciWebRtcPeerConnection* pc) {
      pc->OnIceConnectionStateOnSignalingThread(state);
    });
  }

  static void HandleIceGatheringState(void* user_data,
                                      RtciCrIceGatheringState state) {
    DispatchToSignaling(user_data, [state](RtciWebRtcPeerConnection* pc) {
      pc->OnIceGatheringStateOnSignalingThread(state);
    });
  }

  static void HandleSignalingState(void* user_data,
                                   RtciCrSignalingState state) {
    DispatchToSignaling(user_data, [state](RtciWebRtcPeerConnection* pc) {
      pc->OnSignalingStateOnSignalingThread(state);
    });
  }

  static void HandleNegotiationNeeded(void* user_data) {
    DispatchToSignaling(user_data, [](RtciWebRtcPeerConnection* pc) {
      pc->FireNegotiationNeededOnSignalingThread();
    });
  }

  static void HandleDataChannel(void* user_data,
                                uint32_t dc_id,
                                const char* label) {
    std::string label_copy = label ? std::string(label) : std::string();
    DispatchToSignaling(
        user_data,
        [dc_id, label_copy = std::move(label_copy)](
            RtciWebRtcPeerConnection* pc) mutable {
          pc->OnDataChannelOnSignalingThread(dc_id, std::move(label_copy));
        });
  }

  static void HandleDataChannelOpen(void* user_data, uint32_t dc_id) {
    DispatchToSignaling(user_data, [dc_id](RtciWebRtcPeerConnection* pc) {
      pc->OnDataChannelOpenOnSignalingThread(dc_id);
    });
  }

  static void HandleDataChannelClose(void* user_data, uint32_t dc_id) {
    DispatchToSignaling(user_data, [dc_id](RtciWebRtcPeerConnection* pc) {
      pc->OnDataChannelCloseOnSignalingThread(dc_id);
    });
  }

  static void HandleDataChannelMessage(void* user_data,
                                       uint32_t dc_id,
                                       const uint8_t* data,
                                       size_t len,
                                       bool is_binary) {
    std::vector<uint8_t> copy;
    if (data && len > 0) {
      copy.assign(data, data + len);
    }
    DispatchToSignaling(
        user_data,
        [dc_id, copy = std::move(copy),
         is_binary](RtciWebRtcPeerConnection* pc) mutable {
          pc->OnDataChannelMessageOnSignalingThread(dc_id, std::move(copy),
                                                    is_binary);
        });
  }

  // --------------------------------------------------------------------------
  // Members
  // --------------------------------------------------------------------------

  mutable std::mutex state_mutex_;
  RTCConfiguration config_;
  webrtc::PeerConnectionObserver* observer_ = nullptr;
  webrtc::Thread* signaling_thread_ = nullptr;
  webrtc::Environment env_;
  std::shared_ptr<webrtc::VideoEncoderFactory> video_encoder_factory_;
  std::shared_ptr<webrtc::VideoDecoderFactory> video_decoder_factory_;
  webrtc::scoped_refptr<webrtc::AudioEncoderFactory> audio_encoder_factory_;
  webrtc::scoped_refptr<webrtc::AudioDecoderFactory> audio_decoder_factory_;
  std::unique_ptr<RtciChromiumSocketBroker> socket_broker_;
  std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer_;
  std::unique_ptr<webrtc::DataChannelEventObserverInterface> dc_event_observer_;

  std::shared_ptr<SharedBridgeHandle> bridge_;
  std::shared_ptr<CallbackContext> cb_ctx_;
  const bool disable_non_proxied_udp_ = false;

  std::mutex rx_mutex_;
  std::vector<std::shared_ptr<RtciVideoReceivePipeline>> video_rx_pipelines_;
  std::unordered_map<uint32_t, std::shared_ptr<RtciVideoReceivePipeline>>
      ssrc_to_rx_;
  std::vector<std::shared_ptr<RtciAudioReceivePipeline>> audio_rx_pipelines_;
  std::unordered_map<uint32_t, std::shared_ptr<RtciAudioReceivePipeline>>
      ssrc_to_audio_rx_;

  std::unique_ptr<webrtc::SessionDescriptionInterface>
      pending_local_description_;
  std::unique_ptr<webrtc::SessionDescriptionInterface>
      current_local_description_;
  std::unique_ptr<webrtc::SessionDescriptionInterface>
      pending_remote_description_;
  std::unique_ptr<webrtc::SessionDescriptionInterface>
      current_remote_description_;
  std::string last_created_offer_raw_sdp_;
  std::string last_created_offer_webrtc_sdp_;
  std::string last_created_answer_raw_sdp_;
  std::string last_created_answer_webrtc_sdp_;

  std::unordered_map<uint32_t, webrtc::scoped_refptr<RtciWebRtcDataChannel>>
      data_channels_;
  std::vector<webrtc::scoped_refptr<RtciRtpTransceiver>> transceivers_;
  webrtc::scoped_refptr<RtciSctpTransport> sctp_transport_ =
      webrtc::make_ref_counted<RtciSctpTransport>();

  std::atomic<SignalingState> signaling_state_{kStable};
  std::atomic<IceConnectionState> ice_connection_state_{kIceConnectionNew};
  std::atomic<PeerConnectionState> connection_state_{PeerConnectionState::kNew};
  std::atomic<IceGatheringState> ice_gathering_state_{kIceGatheringNew};
  std::atomic<uint32_t> negotiation_needed_event_id_{0};
  std::atomic<bool> ice_restart_pending_{false};
};

// ============================================================================
// Lightweight PeerConnectionFactoryInterface (replaces libwebrtc PeerConnectionFactory)
// ============================================================================

class RtciLocalVideoTrack : public webrtc::VideoTrackInterface {
 public:
  RtciLocalVideoTrack(
      std::string id,
      webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> source)
      : id_(std::move(id)), source_(std::move(source)) {}

  std::string kind() const override { return kVideoKind; }
  std::string id() const override { return id_; }
  bool enabled() const override {
    return enabled_.load(std::memory_order_acquire);
  }
  bool set_enabled(bool enable) override {
    enabled_.store(enable, std::memory_order_release);
    return true;
  }
  TrackState state() const override { return kLive; }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  webrtc::VideoTrackSourceInterface* GetSource() const override {
    return source_.get();
  }
  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                       const webrtc::VideoSinkWants& wants) override {
    if (source_ && sink) {
      source_->AddOrUpdateSink(sink, wants);
    }
  }
  void RemoveSink(
      webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override {
    if (source_ && sink) {
      source_->RemoveSink(sink);
    }
  }

 private:
  std::string id_;
  webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> source_;
  std::atomic<bool> enabled_{true};
};

class RtciLocalMediaStream : public webrtc::MediaStreamInterface {
 public:
  explicit RtciLocalMediaStream(std::string id) : id_(std::move(id)) {}
  std::string id() const override { return id_; }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  webrtc::AudioTrackVector GetAudioTracks() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return audio_tracks_;
  }
  webrtc::VideoTrackVector GetVideoTracks() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return video_tracks_;
  }
  webrtc::scoped_refptr<webrtc::AudioTrackInterface> FindAudioTrack(
      const std::string& track_id) override {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& t : audio_tracks_) {
      if (t->id() == track_id) {
        return t;
      }
    }
    return nullptr;
  }
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> FindVideoTrack(
      const std::string& track_id) override {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& t : video_tracks_) {
      if (t->id() == track_id) {
        return t;
      }
    }
    return nullptr;
  }
  bool AddTrack(
      webrtc::scoped_refptr<webrtc::AudioTrackInterface> track) override {
    if (!track) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    audio_tracks_.push_back(std::move(track));
    return true;
  }
  bool AddTrack(
      webrtc::scoped_refptr<webrtc::VideoTrackInterface> track) override {
    if (!track) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    video_tracks_.push_back(std::move(track));
    return true;
  }
  bool RemoveTrack(
      webrtc::scoped_refptr<webrtc::AudioTrackInterface> track) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find(audio_tracks_.begin(), audio_tracks_.end(), track);
    if (it == audio_tracks_.end()) {
      return false;
    }
    audio_tracks_.erase(it);
    return true;
  }
  bool RemoveTrack(
      webrtc::scoped_refptr<webrtc::VideoTrackInterface> track) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find(video_tracks_.begin(), video_tracks_.end(), track);
    if (it == video_tracks_.end()) {
      return false;
    }
    video_tracks_.erase(it);
    return true;
  }

 private:
  std::string id_;
  std::mutex mutex_;
  webrtc::AudioTrackVector audio_tracks_;
  webrtc::VideoTrackVector video_tracks_;
};

class RtciPeerConnectionFactory
    : public webrtc::PeerConnectionFactoryInterface {
 public:
  void SetOptions(const Options& options) override { options_ = options; }

  webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
  CreatePeerConnectionOrError(
      const webrtc::PeerConnectionInterface::RTCConfiguration& /*cfg*/,
      webrtc::PeerConnectionDependencies /*deps*/) override {
    return webrtc::RTCError(
        webrtc::RTCErrorType::UNSUPPORTED_OPERATION,
        "Use rtci_chromium::CreateRtciPeerConnection under USE_RTCI_WEBRTC");
  }

  webrtc::RtpCapabilities GetRtpSenderCapabilities(
      webrtc::MediaType kind) const override {
    return BuildCapabilities(kind);
  }

  webrtc::RtpCapabilities GetRtpReceiverCapabilities(
      webrtc::MediaType kind) const override {
    return BuildCapabilities(kind);
  }

  webrtc::scoped_refptr<webrtc::MediaStreamInterface> CreateLocalMediaStream(
      const std::string& stream_id) override {
    return webrtc::make_ref_counted<RtciLocalMediaStream>(stream_id);
  }

  webrtc::scoped_refptr<webrtc::AudioSourceInterface> CreateAudioSource(
      const webrtc::AudioOptions& options) override {
    return webrtc::make_ref_counted<RtciAudioSource>(options);
  }

  webrtc::scoped_refptr<webrtc::VideoTrackInterface> CreateVideoTrack(
      webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> source,
      absl::string_view label) override {
    return webrtc::make_ref_counted<RtciLocalVideoTrack>(std::string(label),
                                                         std::move(source));
  }

  webrtc::scoped_refptr<webrtc::AudioTrackInterface> CreateAudioTrack(
      const std::string& label,
      webrtc::AudioSourceInterface* source) override {
    return webrtc::make_ref_counted<RtciAudioTrack>(
        label, webrtc::scoped_refptr<webrtc::AudioSourceInterface>(source));
  }

  void StopAecDump() override {}

 private:
  static webrtc::RtpCapabilities BuildCapabilities(webrtc::MediaType kind) {
    webrtc::RtpCapabilities caps;
    if (kind == webrtc::MediaType::AUDIO) {
      auto add_audio = [&](const char* name, int clock, int channels) {
        webrtc::RtpCodecCapability c;
        c.name = name;
        c.kind = webrtc::MediaType::AUDIO;
        c.clock_rate = clock;
        c.num_channels = channels;
        caps.codecs.push_back(std::move(c));
      };
      add_audio("opus", 48000, 2);
      add_audio("red", 48000, 2);
      add_audio("G722", 8000, 1);
      add_audio("PCMU", 8000, 1);
      add_audio("PCMA", 8000, 1);
      add_audio("CN", 8000, 1);
      add_audio("telephone-event", 48000, 1);
    } else if (kind == webrtc::MediaType::VIDEO) {
      auto add_video =
          [&](const char* name,
              std::initializer_list<std::pair<const char*, const char*>> params) {
            webrtc::RtpCodecCapability c;
            c.name = name;
            c.kind = webrtc::MediaType::VIDEO;
            c.clock_rate = 90000;
            for (const auto& kv : params) {
              c.parameters[kv.first] = kv.second;
            }
            caps.codecs.push_back(std::move(c));
          };
      add_video("VP8", {});
      add_video("rtx", {});
      add_video("VP9", {{"profile-id", "0"}});
      add_video("H264", {{"level-asymmetry-allowed", "1"},
                         {"packetization-mode", "1"},
                         {"profile-level-id", "42001f"}});
      add_video("H264", {{"level-asymmetry-allowed", "1"},
                         {"packetization-mode", "1"},
                         {"profile-level-id", "42e01f"}});
      add_video("AV1", {{"profile", "0"}});
    }
    return caps;
  }

  Options options_;
};

}  // namespace

webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>
CreateRtciPeerConnectionFactory() {
  return webrtc::make_ref_counted<RtciPeerConnectionFactory>();
}

RtciPeerConnectionDeps::RtciPeerConnectionDeps() = default;
RtciPeerConnectionDeps::RtciPeerConnectionDeps(RtciPeerConnectionDeps&&) =
    default;
RtciPeerConnectionDeps& RtciPeerConnectionDeps::operator=(
    RtciPeerConnectionDeps&&) = default;
RtciPeerConnectionDeps::~RtciPeerConnectionDeps() = default;

webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    RtciPeerConnectionDeps deps) {
  if (!observer) {
    return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                            "PeerConnectionObserver is null");
  }
  auto pc = webrtc::make_ref_counted<RtciWebRtcPeerConnection>(
      config, observer, std::move(deps));
  webrtc::RTCError init_err = pc->Initialize();
  if (!init_err.ok()) {
    return init_err;
  }
  return webrtc::scoped_refptr<webrtc::PeerConnectionInterface>(std::move(pc));
}

webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    webrtc::Thread* signaling_thread,
    std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer) {
  RtciPeerConnectionDeps deps;
  deps.signaling_thread = signaling_thread;
  deps.tracer = std::move(tracer);
  return CreateRtciPeerConnection(config, observer, std::move(deps));
}

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

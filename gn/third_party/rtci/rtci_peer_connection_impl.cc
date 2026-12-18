// Copyright 2026 Brainwires. All rights reserved.
// Use of this source code is governed by a BSD-style license.

#include "third_party/rtci/rtci_peer_connection_impl.h"

#if BUILDFLAG(USE_RTCI_WEBRTC)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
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
#include "base/values.h"
#include "third_party/abseil-cpp/absl/functional/any_invocable.h"
#include "third_party/rtci/include/rtci_chromium_bridge.h"
#include "third_party/webrtc/api/adaptation/resource.h"
#include "third_party/webrtc/api/data_channel_event_observer_interface.h"
#include "third_party/webrtc/api/data_channel_interface.h"
#include "third_party/webrtc/api/dtls_transport_interface.h"
#include "third_party/webrtc/api/dtmf_sender_interface.h"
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
#include "third_party/webrtc/rtc_base/copy_on_write_buffer.h"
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
    const PeerConnectionInterface::RTCConfiguration& config) {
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

class RtciAudioTrack : public webrtc::AudioTrackInterface {
 public:
  explicit RtciAudioTrack(std::string id) : id_(std::move(id)) {}
  std::string kind() const override { return kAudioKind; }
  std::string id() const override { return id_; }
  bool enabled() const override { return enabled_; }
  bool set_enabled(bool enable) override {
    enabled_ = enable;
    return true;
  }
  TrackState state() const override { return state_; }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  webrtc::AudioSourceInterface* GetSource() const override { return nullptr; }
  void AddSink(webrtc::AudioTrackSinkInterface* /*sink*/) override {}
  void RemoveSink(webrtc::AudioTrackSinkInterface* /*sink*/) override {}

 private:
  std::string id_;
  bool enabled_ = true;
  TrackState state_ = kLive;
};

class RtciVideoTrack : public webrtc::VideoTrackInterface {
 public:
  explicit RtciVideoTrack(std::string id) : id_(std::move(id)) {}
  std::string kind() const override { return kVideoKind; }
  std::string id() const override { return id_; }
  bool enabled() const override { return enabled_; }
  bool set_enabled(bool enable) override {
    enabled_ = enable;
    return true;
  }
  TrackState state() const override { return state_; }
  void RegisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  void UnregisterObserver(webrtc::ObserverInterface* /*observer*/) override {}
  webrtc::VideoTrackSourceInterface* GetSource() const override {
    return nullptr;
  }

 private:
  std::string id_;
  bool enabled_ = true;
  TrackState state_ = kLive;
};

class RtciRtpSender : public webrtc::RtpSenderInterface {
 public:
  RtciRtpSender(
      webrtc::MediaType media_type,
      std::string id,
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track,
      std::vector<std::string> stream_ids,
      std::vector<webrtc::RtpEncodingParameters> init_send_encodings)
      : media_type_(media_type),
        id_(std::move(id)),
        track_(std::move(track)),
        stream_ids_(std::move(stream_ids)),
        init_send_encodings_(std::move(init_send_encodings)) {
    parameters_.encodings = init_send_encodings_;
    if (parameters_.encodings.empty()) {
      parameters_.encodings.emplace_back();
    }
  }

  bool SetTrack(webrtc::MediaStreamTrackInterface* track) override {
    std::lock_guard<std::mutex> lock(mutex_);
    track_ = track;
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
  uint32_t ssrc() const override { return 0; }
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
    return parameters_;
  }
  webrtc::RTCError SetParameters(
      const webrtc::RtpParameters& parameters) override {
    std::lock_guard<std::mutex> lock(mutex_);
    parameters_ = parameters;
    return webrtc::RTCError::OK();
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
  const webrtc::MediaType media_type_;
  const std::string id_;
  mutable std::mutex mutex_;
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track_;
  std::vector<std::string> stream_ids_;
  std::vector<webrtc::RtpEncodingParameters> init_send_encodings_;
  webrtc::RtpParameters parameters_;
};

class RtciRtpReceiver : public webrtc::RtpReceiverInterface {
 public:
  RtciRtpReceiver(
      webrtc::MediaType media_type,
      std::string id,
      webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track)
      : media_type_(media_type), id_(std::move(id)), track_(std::move(track)) {}

  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track()
      const override {
    return track_;
  }
  webrtc::MediaType media_type() const override { return media_type_; }
  std::string id() const override { return id_; }
  webrtc::RtpParameters GetParameters() const override { return {}; }
  void SetObserver(
      webrtc::RtpReceiverObserverInterface* /*observer*/) override {}
  void SetJitterBufferMinimumDelay(
      std::optional<double> /*delay_seconds*/) override {}

 private:
  const webrtc::MediaType media_type_;
  const std::string id_;
  webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track_;
};

class RtciRtpTransceiver : public webrtc::RtpTransceiverInterface {
 public:
  RtciRtpTransceiver(
      uint32_t rtci_transceiver_id,
      webrtc::MediaType media_type,
      webrtc::scoped_refptr<RtciRtpSender> sender,
      webrtc::scoped_refptr<RtciRtpReceiver> receiver,
      webrtc::RtpTransceiverDirection direction)
      : rtci_transceiver_id_(rtci_transceiver_id),
        media_type_(media_type),
        sender_(std::move(sender)),
        receiver_(std::move(receiver)),
        direction_(direction) {}

  uint32_t rtci_id() const { return rtci_transceiver_id_; }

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
    std::lock_guard<std::mutex> lock(mutex_);
    direction_ = new_direction;
    return webrtc::RTCError::OK();
  }
  std::optional<webrtc::RtpTransceiverDirection> current_direction()
      const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_direction_;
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
    std::lock_guard<std::mutex> lock(mutex_);
    codec_preferences_.assign(codecs.begin(), codecs.end());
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
  std::vector<webrtc::RtpCodecCapability> codec_preferences_;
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

  RtciWebRtcPeerConnection(
      const RTCConfiguration& config,
      webrtc::PeerConnectionObserver* observer,
      webrtc::Thread* signaling_thread,
      std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer)
      : config_(config),
        observer_(observer),
        signaling_thread_(signaling_thread),
        tracer_(std::move(tracer)),
        bridge_(std::make_shared<SharedBridgeHandle>()),
        cb_ctx_(std::make_shared<CallbackContext>()) {
    cb_ctx_->pc = this;
    cb_ctx_->signaling_thread = signaling_thread_;
  }

  webrtc::RTCError Initialize() {
    RtciCrFactory* factory = GetGlobalRtciFactory();
    if (!factory) {
      return webrtc::RTCError(webrtc::RTCErrorType::INTERNAL_ERROR,
                              LastBridgeError("rtci_cr_factory_create failed"));
    }

    const std::string config_json = SerializeConfigToJson(config_);
    const RtciCrCallbacks cbs = BuildCallbacks();

    RtciCrPeerConnection* raw_pc = rtci_cr_pc_create(
        factory, config_json.c_str(), &cbs, cb_ctx_.get());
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
    webrtc::RTCError err = ApplyLocalDescription(std::move(desc));
    if (observer) {
      if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
        signaling_thread_->PostTask(
            [observer = std::move(observer), err = std::move(err)]() mutable {
              observer->OnSetLocalDescriptionComplete(std::move(err));
            });
      } else {
        observer->OnSetLocalDescriptionComplete(std::move(err));
      }
    }
  }

  void SetLocalDescription(
      webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface>
          observer) override {
    // Implicit SetLocalDescription(): create offer or answer based on
    // current signaling state per W3C WebRTC 1.0.
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
    webrtc::RTCError err = CreateImplicitLocalDescription(&desc);
    if (err.ok()) {
      err = ApplyLocalDescription(std::move(desc));
    }
    if (observer) {
      if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
        signaling_thread_->PostTask(
            [observer = std::move(observer), err = std::move(err)]() mutable {
              observer->OnSetLocalDescriptionComplete(std::move(err));
            });
      } else {
        observer->OnSetLocalDescriptionComplete(std::move(err));
      }
    }
  }

  void SetLocalDescription(webrtc::SetSessionDescriptionObserver* observer,
                           webrtc::SessionDescriptionInterface* desc) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> owned(desc);
    webrtc::RTCError err = ApplyLocalDescription(std::move(owned));
    if (observer) {
      webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(
          observer);
      PostToSignalingThread([obs = std::move(obs),
                             err = std::move(err)]() mutable {
        if (err.ok()) {
          obs->OnSuccess();
        } else {
          obs->OnFailure(std::move(err));
        }
      });
    }
  }

  void SetLocalDescription(
      webrtc::SetSessionDescriptionObserver* observer) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> desc;
    webrtc::RTCError err = CreateImplicitLocalDescription(&desc);
    if (err.ok()) {
      err = ApplyLocalDescription(std::move(desc));
    }
    if (observer) {
      webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(
          observer);
      PostToSignalingThread([obs = std::move(obs),
                             err = std::move(err)]() mutable {
        if (err.ok()) {
          obs->OnSuccess();
        } else {
          obs->OnFailure(std::move(err));
        }
      });
    }
  }

  void SetRemoteDescription(
      std::unique_ptr<webrtc::SessionDescriptionInterface> desc,
      webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface>
          observer) override {
    webrtc::RTCError err = ApplyRemoteDescription(std::move(desc));
    if (observer) {
      if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
        signaling_thread_->PostTask(
            [observer = std::move(observer), err = std::move(err)]() mutable {
              observer->OnSetRemoteDescriptionComplete(std::move(err));
            });
      } else {
        observer->OnSetRemoteDescriptionComplete(std::move(err));
      }
    }
  }

  void SetRemoteDescription(
      webrtc::SetSessionDescriptionObserver* observer,
      webrtc::SessionDescriptionInterface* desc) override {
    std::unique_ptr<webrtc::SessionDescriptionInterface> owned(desc);
    webrtc::RTCError err = ApplyRemoteDescription(std::move(owned));
    if (observer) {
      webrtc::scoped_refptr<webrtc::SetSessionDescriptionObserver> obs(
          observer);
      PostToSignalingThread([obs = std::move(obs),
                             err = std::move(err)]() mutable {
        if (err.ok()) {
          obs->OnSuccess();
        } else {
          obs->OnFailure(std::move(err));
        }
      });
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
    webrtc::RTCError err = AddIceCandidateInternal(candidate.get());
    if (callback) {
      if (signaling_thread_ && !signaling_thread_->IsCurrent()) {
        signaling_thread_->PostTask(
            [callback = std::move(callback), err = std::move(err)]() mutable {
              callback(std::move(err));
            });
      } else {
        callback(std::move(err));
      }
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

    // 2. Detach raw bridge handle so DataChannels cannot call into freed `pc`,
    //    then destroy the Rust handle outside the lock (blocks until the Tokio
    //    event pump exits so no further C callbacks can touch `cb_ctx_`).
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
        init.stream_ids, init.send_encodings);

    webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> recv_track;
    if (media_type == webrtc::MediaType::AUDIO) {
      recv_track = webrtc::make_ref_counted<RtciAudioTrack>(
          "rtci-remote-audio-" + id_suffix);
    } else {
      recv_track = webrtc::make_ref_counted<RtciVideoTrack>(
          "rtci-remote-video-" + id_suffix);
    }
    auto receiver = webrtc::make_ref_counted<RtciRtpReceiver>(
        media_type, "rtci-receiver-" + id_suffix, std::move(recv_track));

    auto transceiver = webrtc::make_ref_counted<RtciRtpTransceiver>(
        tx_id, media_type, std::move(sender), std::move(receiver),
        init.direction);
    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      transceivers_.push_back(transceiver);
    }
    return webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>(transceiver);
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
    cbs.on_rtp_packet = nullptr;
    return cbs;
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
  std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer_;
  std::unique_ptr<webrtc::DataChannelEventObserverInterface> dc_event_observer_;

  std::shared_ptr<SharedBridgeHandle> bridge_;
  std::shared_ptr<CallbackContext> cb_ctx_;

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

}  // namespace

webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>>
CreateRtciPeerConnection(
    const webrtc::PeerConnectionInterface::RTCConfiguration& config,
    webrtc::PeerConnectionObserver* observer,
    webrtc::Thread* signaling_thread,
    std::unique_ptr<webrtc::PeerConnectionTracerInterface> tracer) {
  if (!observer) {
    return webrtc::RTCError(webrtc::RTCErrorType::INVALID_PARAMETER,
                            "PeerConnectionObserver is null");
  }
  auto pc = webrtc::make_ref_counted<RtciWebRtcPeerConnection>(
      config, observer, signaling_thread, std::move(tracer));
  webrtc::RTCError init_err = pc->Initialize();
  if (!init_err.ok()) {
    return init_err;
  }
  return webrtc::scoped_refptr<webrtc::PeerConnectionInterface>(std::move(pc));
}

}  // namespace rtci_chromium

#endif  // BUILDFLAG(USE_RTCI_WEBRTC)

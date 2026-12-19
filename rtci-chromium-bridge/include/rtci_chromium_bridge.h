/*
 * rtci_chromium_bridge.h — C11 / C++20 ABI for the rtci Rust WebRTC engine
 *
 * Exposes a panic-safe, opaque-handle C ABI backed by `librtci_chromium_bridge.a`
 * (`rtci` + `rtci-stream-driver` + `aws-lc-rs`, DTLS 1.3 + X25519MLKEM768 PQ).
 *
 * Designed to plug behind Chromium's Blink `PeerConnectionDependencyFactory` /
 * `RTCPeerConnectionHandler` seam under `#if BUILDFLAG(USE_RTCI_WEBRTC)`.
 */

#ifndef THIRD_PARTY_RTCI_INCLUDE_RTCI_CHROMIUM_BRIDGE_H_
#define THIRD_PARTY_RTCI_INCLUDE_RTCI_CHROMIUM_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTCI_CR_ABI_VERSION 3u

typedef struct RtciCrFactory RtciCrFactory;
typedef struct RtciCrPeerConnection RtciCrPeerConnection;

typedef enum RtciCrStatus {
  RTCI_CR_OK = 0,
  RTCI_CR_ERR_NULL = 1,
  RTCI_CR_ERR_INVALID_ARG = 2,
  RTCI_CR_ERR_PROTOCOL = 3,
  RTCI_CR_ERR_CLOSED = 4,
  RTCI_CR_ERR_NOT_FOUND = 5,
  RTCI_CR_ERR_INTERNAL = 6,
  RTCI_CR_ERR_PANIC = 7,
} RtciCrStatus;

typedef enum RtciCrSdpType {
  RTCI_CR_SDP_OFFER = 0,
  RTCI_CR_SDP_ANSWER = 1,
  RTCI_CR_SDP_PRANSWER = 2,
  RTCI_CR_SDP_ROLLBACK = 3,
} RtciCrSdpType;

typedef enum RtciCrConnectionState {
  RTCI_CR_CONN_NEW = 0,
  RTCI_CR_CONN_CONNECTING = 1,
  RTCI_CR_CONN_CONNECTED = 2,
  RTCI_CR_CONN_DISCONNECTED = 3,
  RTCI_CR_CONN_FAILED = 4,
  RTCI_CR_CONN_CLOSED = 5,
} RtciCrConnectionState;

typedef enum RtciCrIceConnectionState {
  RTCI_CR_ICE_NEW = 0,
  RTCI_CR_ICE_CHECKING = 1,
  RTCI_CR_ICE_CONNECTED = 2,
  RTCI_CR_ICE_COMPLETED = 3,
  RTCI_CR_ICE_DISCONNECTED = 4,
  RTCI_CR_ICE_FAILED = 5,
  RTCI_CR_ICE_CLOSED = 6,
} RtciCrIceConnectionState;

typedef enum RtciCrIceGatheringState {
  RTCI_CR_ICE_GATHERING_NEW = 0,
  RTCI_CR_ICE_GATHERING_GATHERING = 1,
  RTCI_CR_ICE_GATHERING_COMPLETE = 2,
} RtciCrIceGatheringState;

typedef enum RtciCrSignalingState {
  RTCI_CR_SIGNALING_STABLE = 0,
  RTCI_CR_SIGNALING_HAVE_LOCAL_OFFER = 1,
  RTCI_CR_SIGNALING_HAVE_REMOTE_OFFER = 2,
  RTCI_CR_SIGNALING_HAVE_LOCAL_PRANSWER = 3,
  RTCI_CR_SIGNALING_HAVE_REMOTE_PRANSWER = 4,
  RTCI_CR_SIGNALING_CLOSED = 5,
} RtciCrSignalingState;

typedef enum RtciCrMediaKind {
  RTCI_CR_MEDIA_AUDIO = 0,
  RTCI_CR_MEDIA_VIDEO = 1,
} RtciCrMediaKind;

typedef enum RtciCrTransceiverDirection {
  RTCI_CR_DIR_SENDRECV = 0,
  RTCI_CR_DIR_SENDONLY = 1,
  RTCI_CR_DIR_RECVONLY = 2,
  RTCI_CR_DIR_INACTIVE = 3,
} RtciCrTransceiverDirection;

typedef struct RtciCrCallbacks {
  void (*on_ice_candidate)(void* user_data,
                           const char* candidate,
                           const char* sdp_mid,
                           int32_t sdp_mline_index);
  void (*on_connection_state)(void* user_data, RtciCrConnectionState state);
  void (*on_ice_connection_state)(void* user_data,
                                  RtciCrIceConnectionState state);
  void (*on_ice_gathering_state)(void* user_data,
                                 RtciCrIceGatheringState state);
  void (*on_signaling_state)(void* user_data, RtciCrSignalingState state);
  void (*on_negotiation_needed)(void* user_data);
  void (*on_data_channel)(void* user_data, uint32_t dc_id, const char* label);
  void (*on_data_channel_open)(void* user_data, uint32_t dc_id);
  void (*on_data_channel_close)(void* user_data, uint32_t dc_id);
  void (*on_data_channel_message)(void* user_data,
                                  uint32_t dc_id,
                                  const uint8_t* data,
                                  size_t len,
                                  bool is_binary);
  void (*on_rtp_packet)(void* user_data,
                        uint32_t ssrc,
                        const uint8_t* rtp_bytes,
                        size_t len);
  /* Fired when a remote PLI/FIR or local pacer discard requests a video keyframe. */
  void (*on_keyframe_request)(void* user_data,
                              uint32_t transceiver_id,
                              uint32_t ssrc);
  /* Fired when REMB or GCC/TWCC pacer feedback updates a sender's target bitrate. */
  void (*on_target_bitrate)(void* user_data,
                            uint32_t transceiver_id,
                            uint32_t ssrc,
                            uint64_t bitrate_bps);
} RtciCrCallbacks;

/* Sandbox-brokered socket callbacks (e.g. Chromium P2PSocketManager / Mojo). */
typedef void (*RtciCrUdpRecvCallback)(void* rust_socket_ctx,
                                      const char* src_ip,
                                      uint16_t src_port,
                                      const uint8_t* data,
                                      size_t len,
                                      int8_t ecn);

typedef void (*RtciCrInterfaceCallback)(void* rust_ctx,
                                        const char* name,
                                        const char* ip,
                                        int32_t prefix_len);

typedef void (*RtciCrResolveCallback)(void* rust_ctx,
                                      const char* ip,
                                      uint16_t port);

typedef struct RtciCrSocketOps {
  /* Bind a UDP socket via the embedder's broker.
   * Writes bound IP (NUL-terminated) and port into out_bound_ip/out_bound_port.
   * Returns >= 0 socket_id on success, or < 0 on failure. */
  int64_t (*udp_bind)(void* broker_user_data,
                      const char* local_ip,
                      uint16_t local_port,
                      RtciCrUdpRecvCallback on_recv,
                      void* rust_socket_ctx,
                      char* out_bound_ip,
                      size_t out_bound_ip_cap,
                      uint16_t* out_bound_port);
  /* Send a UDP datagram via the embedder's broker.
   * Returns >= 0 bytes sent, or < 0 on failure. */
  int32_t (*udp_send_to)(void* broker_user_data,
                         int64_t socket_id,
                         const char* dst_ip,
                         uint16_t dst_port,
                         const uint8_t* data,
                         size_t len,
                         uint8_t traffic_class);
  /* Close a UDP socket synchronously so on_recv will never fire again. */
  void (*udp_close)(void* broker_user_data, int64_t socket_id);
  /* Enumerate local network interfaces from the embedder's broker.
   * Returns >= 0 count, or < 0 on error. */
  int32_t (*get_interfaces)(void* broker_user_data,
                            RtciCrInterfaceCallback on_iface,
                            void* rust_ctx);
  /* Optional DNS host resolution via the embedder's broker (may be NULL).
   * Returns >= 0 address count, or < 0 on error. */
  int32_t (*resolve_host)(void* broker_user_data,
                          const char* host,
                          uint16_t port,
                          RtciCrResolveCallback on_addr,
                          void* rust_ctx);
} RtciCrSocketOps;

/* Factory lifecycle (owns one shared multi-thread Tokio runtime). */
RtciCrFactory* rtci_cr_factory_create(void);
void rtci_cr_factory_destroy(RtciCrFactory* factory);

/* PeerConnection lifecycle. */
RtciCrPeerConnection* rtci_cr_pc_create(RtciCrFactory* factory,
                                        const char* config_json,
                                        const RtciCrCallbacks* callbacks,
                                        void* user_data);
RtciCrPeerConnection* rtci_cr_pc_create_ex(RtciCrFactory* factory,
                                           const char* config_json,
                                           const RtciCrCallbacks* callbacks,
                                           void* user_data,
                                           const RtciCrSocketOps* socket_ops,
                                           void* socket_user_data);
RtciCrStatus rtci_cr_pc_close(RtciCrPeerConnection* pc);
void rtci_cr_pc_destroy(RtciCrPeerConnection* pc);

/* JSEP offer/answer and ICE trickling. */
RtciCrStatus rtci_cr_pc_create_offer(RtciCrPeerConnection* pc,
                                     bool ice_restart,
                                     char** out_sdp,
                                     size_t* out_len);
RtciCrStatus rtci_cr_pc_create_answer(RtciCrPeerConnection* pc,
                                      char** out_sdp,
                                      size_t* out_len);
RtciCrStatus rtci_cr_pc_set_local_description(RtciCrPeerConnection* pc,
                                              RtciCrSdpType sdp_type,
                                              const char* sdp);
RtciCrStatus rtci_cr_pc_set_remote_description(RtciCrPeerConnection* pc,
                                               RtciCrSdpType sdp_type,
                                               const char* sdp);
RtciCrStatus rtci_cr_pc_add_ice_candidate(RtciCrPeerConnection* pc,
                                          const char* candidate,
                                          const char* sdp_mid,
                                          int32_t sdp_mline_index);

/* DataChannels (returns >= 0 dc_id on success, or -(RtciCrStatus) on error). */
int64_t rtci_cr_pc_create_data_channel(RtciCrPeerConnection* pc,
                                       const char* label,
                                       bool ordered,
                                       int32_t max_retransmits,
                                       int32_t max_packet_life_time);
RtciCrStatus rtci_cr_dc_send(RtciCrPeerConnection* pc,
                             uint32_t dc_id,
                             const uint8_t* data,
                             size_t len,
                             bool is_binary);
RtciCrStatus rtci_cr_dc_close(RtciCrPeerConnection* pc, uint32_t dc_id);
uint64_t rtci_cr_dc_buffered_amount(RtciCrPeerConnection* pc, uint32_t dc_id);

/* RTP transceivers and packet injection (returns >= 0 transceiver_id or -(RtciCrStatus)). */
int64_t rtci_cr_pc_add_transceiver(RtciCrPeerConnection* pc,
                                   RtciCrMediaKind kind,
                                   RtciCrTransceiverDirection direction);
uint32_t rtci_cr_pc_transceiver_ssrc(RtciCrPeerConnection* pc,
                                     uint32_t transceiver_id);
RtciCrStatus rtci_cr_pc_set_transceiver_direction(
    RtciCrPeerConnection* pc,
    uint32_t transceiver_id,
    RtciCrTransceiverDirection direction);
uint64_t rtci_cr_pc_target_bitrate(RtciCrPeerConnection* pc,
                                   uint32_t transceiver_id);
RtciCrStatus rtci_cr_pc_send_pli(RtciCrPeerConnection* pc, uint32_t media_ssrc);
RtciCrStatus rtci_cr_pc_send_remb(RtciCrPeerConnection* pc,
                                  uint32_t media_ssrc,
                                  uint64_t bitrate_bps);
RtciCrStatus rtci_cr_pc_write_rtp(RtciCrPeerConnection* pc,
                                  uint32_t transceiver_id,
                                  const uint8_t* rtp_bytes,
                                  size_t len);
RtciCrStatus rtci_cr_pc_update_encoder_stats(RtciCrPeerConnection* pc,
                                             uint32_t ssrc,
                                             uint32_t frames_encoded,
                                             uint32_t key_frames_encoded,
                                             uint32_t frame_width,
                                             uint32_t frame_height,
                                             double frames_per_second,
                                             double total_encode_time_sec);
RtciCrStatus rtci_cr_pc_update_decoder_stats(RtciCrPeerConnection* pc,
                                             uint32_t ssrc,
                                             uint32_t frames_received,
                                             uint32_t frames_decoded,
                                             uint32_t key_frames_decoded,
                                             uint32_t frame_width,
                                             uint32_t frame_height,
                                             double frames_per_second,
                                             double total_decode_time_sec);

/* Statistics, strings, diagnostics, and engine metadata. */
RtciCrStatus rtci_cr_pc_get_stats_json(RtciCrPeerConnection* pc,
                                       char** out_json,
                                       size_t* out_len);
void rtci_cr_string_free(char* ptr, size_t len);

const char* rtci_cr_version(void);
const char* rtci_cr_last_error(void);
char* rtci_cr_engine_metrics_json(void);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* THIRD_PARTY_RTCI_INCLUDE_RTCI_CHROMIUM_BRIDGE_H_ */

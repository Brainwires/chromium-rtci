//! C11 / C++20 `staticlib` bridge exposing the [`rtci`] Rust WebRTC engine to
//! Chromium's Blink `PeerConnectionDependencyFactory` / `RTCPeerConnectionHandler` seam.
//!
//! # Architecture
//!
//! - [`RtciCrFactory`] owns a single shared Tokio multi-thread runtime shared by all
//!   [`RtciCrPeerConnection`] instances created from it.
//! - Each [`RtciCrPeerConnection`] drives an [`rtci::peer_connection::RTCPeerConnection`]
//!   using [`rtci_stream_driver::peer::PeerDriver`] and [`rtci_stream_driver::task::PeerTask`],
//!   configured with `BehaviourProfile::Chrome`, DTLS 1.3 + post-quantum hybrid key exchange
//!   (`X25519MLKEM768` / `SecP384r1MLKEM1024`), and `aws-lc-rs` cryptography.
//! - Every `extern "C"` entrypoint wraps its body in `std::panic::catch_unwind` so a Rust
//!   panic can never unwind across the C/C++ ABI boundary into Blink/Chromium.

use bytes::BytesMut;
use rtci::data_channel::{RTCDataChannelId, RTCDataChannelInit};
use rtci::peer_connection::configuration::interceptor_registry::register_default_interceptors;
use rtci::peer_connection::configuration::media_engine::MediaEngine;
use rtci::peer_connection::configuration::setting_engine::SettingEngineBuilder;
use rtci::peer_connection::configuration::{
    BehaviourProfile, RTCBundlePolicy, RTCConfigurationBuilder, RTCIceServer,
    RTCIceTransportPolicy, RTCOfferOptions,
};
use rtci::peer_connection::event::{RTCDataChannelEvent, RTCPeerConnectionEvent};
use rtci::peer_connection::message::RTCMessage;
use rtci::peer_connection::sdp::RTCSessionDescription;
use rtci::peer_connection::state::{
    RTCIceConnectionState, RTCIceGatheringState, RTCPeerConnectionState, RTCSignalingState,
};
use rtci::peer_connection::transport::RTCIceCandidateInit;
use rtci::peer_connection::{RTCPeerConnection, RTCPeerConnectionBuilder};
use rtci::rtp_transceiver::rtp_sender::RtpCodecKind;
use rtci::rtp_transceiver::{RTCRtpTransceiverDirection, RTCRtpTransceiverInit};
use rtci::sansio::Protocol;
use rtci::shared::marshal::{Marshal, Unmarshal};
use rtci::statistics::StatsSelector;
use rtci::statistics::report::{RTCStatsReport, RTCStatsReportEntry};
use rtci_stream_driver::peer::{PeerDriver, PeerDriverConfig};
use rtci_stream_driver::runtime::TokioRuntime;
use rtci_stream_driver::sockets::AddressSelection;
use rtci_stream_driver::task::{PeerHandle, PeerTaskEvent, task as peer_task};
use serde::Deserialize;
use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char, c_void};
use std::net::IpAddr;
use std::panic::{AssertUnwindSafe, catch_unwind};
use std::ptr;
use std::slice;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc;
use std::time::{Duration, Instant};

/// Static NUL-terminated version string returned by [`rtci_cr_version`].
const VERSION_CSTR: &[u8] = concat!("rtci-chromium-bridge/", env!("CARGO_PKG_VERSION"), "\0").as_bytes();

/// Monotonic ABI version for the Chromium bridge header.
pub const RTCI_CR_ABI_VERSION: u32 = 1;

// Global lightweight telemetry counters exposed via `rtci_cr_engine_metrics_json`.
static FACTORIES_ACTIVE: AtomicUsize = AtomicUsize::new(0);
static PCS_CREATED: AtomicU64 = AtomicU64::new(0);
static PCS_ACTIVE: AtomicUsize = AtomicUsize::new(0);
static DCS_CREATED: AtomicU64 = AtomicU64::new(0);
static RTP_PACKETS_WRITTEN: AtomicU64 = AtomicU64::new(0);
static DC_BYTES_SENT: AtomicU64 = AtomicU64::new(0);
static DC_BYTES_RECEIVED: AtomicU64 = AtomicU64::new(0);

thread_local! {
    static LAST_ERROR: RefCell<CString> = RefCell::new(CString::default());
}

fn set_last_error(msg: impl Into<String>) {
    let mut s = msg.into();
    if s.as_bytes().contains(&0) {
        s = s.replace('\0', " ");
    }
    let cstr = CString::new(s).unwrap_or_default();
    LAST_ERROR.with(|slot| *slot.borrow_mut() = cstr);
}

fn clear_last_error() {
    LAST_ERROR.with(|slot| *slot.borrow_mut() = CString::default());
}

fn run_status(f: impl FnOnce() -> RtciCrStatus) -> RtciCrStatus {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(status) => status,
        Err(_) => {
            set_last_error("internal Rust panic caught at FFI boundary");
            RtciCrStatus::ErrPanic
        }
    }
}

fn run_i64(f: impl FnOnce() -> Result<i64, RtciCrStatus>) -> i64 {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(id)) => id,
        Ok(Err(status)) => -(status as i64),
        Err(_) => {
            set_last_error("internal Rust panic caught at FFI boundary");
            -(RtciCrStatus::ErrPanic as i64)
        }
    }
}

/// Allocates a NUL-terminated C string owned by Rust; free with [`rtci_cr_string_free`].
fn alloc_c_string(text: impl Into<String>) -> Result<(*mut c_char, usize), RtciCrStatus> {
    let mut s = text.into();
    if s.as_bytes().contains(&0) {
        s = s.replace('\0', " ");
    }
    let len = s.len();
    let cstr = CString::new(s).map_err(|e| {
        set_last_error(format!("failed to allocate C string: {e}"));
        RtciCrStatus::ErrInternal
    })?;
    Ok((cstr.into_raw(), len))
}

/// Writes an allocated C string into `(out_ptr, out_len)`.
///
/// # Safety
/// `out_ptr` must be a valid writable pointer. `out_len` may be null; if non-null, it must be writable.
unsafe fn write_out_string(
    text: String,
    out_ptr: *mut *mut c_char,
    out_len: *mut usize,
) -> RtciCrStatus {
    if out_ptr.is_null() {
        set_last_error("null pointer for output string");
        return RtciCrStatus::ErrNull;
    }
    match alloc_c_string(text) {
        Ok((ptr, len)) => {
            // SAFETY: Caller verified `out_ptr` is non-null and writable.
            unsafe { *out_ptr = ptr };
            if !out_len.is_null() {
                // SAFETY: Caller guarantees `out_len` is writable when non-null.
                unsafe { *out_len = len };
            }
            RtciCrStatus::Ok
        }
        Err(status) => status,
    }
}

/// Reads a required NUL-terminated UTF-8 C string.
///
/// # Safety
/// If non-null, `ptr` must point to a valid NUL-terminated string live for this call.
unsafe fn read_required_str<'a>(ptr: *const c_char, name: &str) -> Result<&'a str, RtciCrStatus> {
    if ptr.is_null() {
        set_last_error(format!("null pointer for `{name}`"));
        return Err(RtciCrStatus::ErrNull);
    }
    // SAFETY: Caller guarantees `ptr` is a valid NUL-terminated C string.
    let cstr = unsafe { CStr::from_ptr(ptr) };
    cstr.to_str().map_err(|e| {
        set_last_error(format!("invalid UTF-8 in `{name}`: {e}"));
        RtciCrStatus::ErrInvalidArg
    })
}

/// Reads an optional NUL-terminated UTF-8 C string (`NULL` => `Ok(None)`).
///
/// # Safety
/// If non-null, `ptr` must point to a valid NUL-terminated string live for this call.
unsafe fn read_optional_str<'a>(
    ptr: *const c_char,
    name: &str,
) -> Result<Option<&'a str>, RtciCrStatus> {
    if ptr.is_null() {
        return Ok(None);
    }
    // SAFETY: Caller guarantees `ptr` is a valid NUL-terminated C string when non-null.
    let cstr = unsafe { CStr::from_ptr(ptr) };
    cstr.to_str().map(Some).map_err(|e| {
        set_last_error(format!("invalid UTF-8 in `{name}`: {e}"));
        RtciCrStatus::ErrInvalidArg
    })
}

/// Runs a blocking closure on a [`PeerHandle`], safely cooperating with Tokio if called
/// re-entrantly from within a Tokio worker thread (e.g. inside an event callback).
fn call_on_peer<R: Send + 'static>(
    handle: &PeerHandle,
    f: impl FnOnce(&mut PeerDriver) -> R + Send + 'static,
) -> Result<R, RtciCrStatus> {
    let result = if tokio::runtime::Handle::try_current().is_ok() {
        tokio::task::block_in_place(|| handle.call_blocking(f))
    } else {
        handle.call_blocking(f)
    };
    result.map_err(|_| {
        set_last_error("peer connection task has ended");
        RtciCrStatus::ErrClosed
    })
}

/// Status code returned by `rtci_cr_*` functions.
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrStatus {
    /// Operation succeeded.
    Ok = 0,
    /// A required pointer argument was `NULL`.
    ErrNull = 1,
    /// An argument value was invalid (UTF-8, JSON, enum, range, etc.).
    ErrInvalidArg = 2,
    /// An underlying WebRTC / ICE / DTLS / SCTP / SDP protocol error occurred.
    ErrProtocol = 3,
    /// The peer connection or data channel is closed or has already shut down.
    ErrClosed = 4,
    /// The requested entity (data channel or transceiver ID) was not found.
    ErrNotFound = 5,
    /// An internal runtime or allocation error occurred.
    ErrInternal = 6,
    /// A Rust panic was caught at the FFI boundary (never unwound into C/C++).
    ErrPanic = 7,
}

/// SDP session description type.
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrSdpType {
    /// Initial or renegotiation SDP offer.
    Offer = 0,
    /// Final SDP answer.
    Answer = 1,
    /// Provisional SDP answer.
    Pranswer = 2,
    /// Rollback to previous stable signaling state.
    Rollback = 3,
}

/// Overall peer connection state (W3C `RTCPeerConnectionState`).
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrConnectionState {
    New = 0,
    Connecting = 1,
    Connected = 2,
    Disconnected = 3,
    Failed = 4,
    Closed = 5,
}

impl From<RTCPeerConnectionState> for RtciCrConnectionState {
    fn from(value: RTCPeerConnectionState) -> Self {
        match value {
            RTCPeerConnectionState::New => Self::New,
            RTCPeerConnectionState::Connecting => Self::Connecting,
            RTCPeerConnectionState::Connected => Self::Connected,
            RTCPeerConnectionState::Disconnected => Self::Disconnected,
            RTCPeerConnectionState::Failed => Self::Failed,
            RTCPeerConnectionState::Closed => Self::Closed,
            _ => Self::New,
        }
    }
}

/// ICE connection state (W3C `RTCIceConnectionState`).
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrIceConnectionState {
    New = 0,
    Checking = 1,
    Connected = 2,
    Completed = 3,
    Disconnected = 4,
    Failed = 5,
    Closed = 6,
}

impl From<RTCIceConnectionState> for RtciCrIceConnectionState {
    fn from(value: RTCIceConnectionState) -> Self {
        match value {
            RTCIceConnectionState::New => Self::New,
            RTCIceConnectionState::Checking => Self::Checking,
            RTCIceConnectionState::Connected => Self::Connected,
            RTCIceConnectionState::Completed => Self::Completed,
            RTCIceConnectionState::Disconnected => Self::Disconnected,
            RTCIceConnectionState::Failed => Self::Failed,
            RTCIceConnectionState::Closed => Self::Closed,
            _ => Self::New,
        }
    }
}

/// ICE gathering state (W3C `RTCIceGatheringState`).
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrIceGatheringState {
    New = 0,
    Gathering = 1,
    Complete = 2,
}

impl From<RTCIceGatheringState> for RtciCrIceGatheringState {
    fn from(value: RTCIceGatheringState) -> Self {
        match value {
            RTCIceGatheringState::New => Self::New,
            RTCIceGatheringState::Gathering => Self::Gathering,
            RTCIceGatheringState::Complete => Self::Complete,
            _ => Self::New,
        }
    }
}

/// JSEP signaling state (W3C `RTCSignalingState`).
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrSignalingState {
    Stable = 0,
    HaveLocalOffer = 1,
    HaveRemoteOffer = 2,
    HaveLocalPranswer = 3,
    HaveRemotePranswer = 4,
    Closed = 5,
}

impl From<RTCSignalingState> for RtciCrSignalingState {
    fn from(value: RTCSignalingState) -> Self {
        match value {
            RTCSignalingState::Stable => Self::Stable,
            RTCSignalingState::HaveLocalOffer => Self::HaveLocalOffer,
            RTCSignalingState::HaveRemoteOffer => Self::HaveRemoteOffer,
            RTCSignalingState::HaveLocalPranswer => Self::HaveLocalPranswer,
            RTCSignalingState::HaveRemotePranswer => Self::HaveRemotePranswer,
            RTCSignalingState::Closed => Self::Closed,
            _ => Self::Stable,
        }
    }
}

/// Media kind for [`rtci_cr_pc_add_transceiver`].
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrMediaKind {
    Audio = 0,
    Video = 1,
}

/// Transceiver direction for [`rtci_cr_pc_add_transceiver`].
#[repr(C)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum RtciCrTransceiverDirection {
    SendRecv = 0,
    SendOnly = 1,
    RecvOnly = 2,
    Inactive = 3,
}

/// C callback table registered with [`rtci_cr_pc_create`].
///
/// Any function pointer may be `NULL` if the embedder does not need that notification.
/// Callbacks are invoked from the factory's shared Tokio runtime threads; the embedder
/// (e.g., Blink `RTCPeerConnectionHandler`) should post tasks to its main/signaling sequence.
#[repr(C)]
#[derive(Copy, Clone, Default)]
pub struct RtciCrCallbacks {
    /// Fired when a local ICE candidate (or end-of-candidates with empty `candidate`) is gathered.
    pub on_ice_candidate: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            candidate: *const c_char,
            sdp_mid: *const c_char,
            sdp_mline_index: i32,
        ),
    >,
    /// Fired when the aggregate peer connection state changes.
    pub on_connection_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, state: RtciCrConnectionState)>,
    /// Fired when the ICE connection state changes.
    pub on_ice_connection_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, state: RtciCrIceConnectionState)>,
    /// Fired when the ICE gathering state changes.
    pub on_ice_gathering_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, state: RtciCrIceGatheringState)>,
    /// Fired when the JSEP signaling state changes.
    pub on_signaling_state:
        Option<unsafe extern "C" fn(user_data: *mut c_void, state: RtciCrSignalingState)>,
    /// Fired when renegotiation is needed (`negotiationneeded`).
    pub on_negotiation_needed: Option<unsafe extern "C" fn(user_data: *mut c_void)>,
    /// Fired when a remote peer opens a data channel in-band via DCEP.
    pub on_data_channel: Option<
        unsafe extern "C" fn(user_data: *mut c_void, dc_id: u32, label: *const c_char),
    >,
    /// Fired when a data channel transitions to `open`.
    pub on_data_channel_open: Option<unsafe extern "C" fn(user_data: *mut c_void, dc_id: u32)>,
    /// Fired when a data channel transitions to `closed`.
    pub on_data_channel_close: Option<unsafe extern "C" fn(user_data: *mut c_void, dc_id: u32)>,
    /// Fired when a data channel message arrives.
    pub on_data_channel_message: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            dc_id: u32,
            data: *const u8,
            len: usize,
            is_binary: bool,
        ),
    >,
    /// Fired when a decrypted inbound RTP packet arrives.
    pub on_rtp_packet: Option<
        unsafe extern "C" fn(
            user_data: *mut c_void,
            ssrc: u32,
            rtp_bytes: *const u8,
            len: usize,
        ),
    >,
}

/// Wrapper making the raw C `user_data` pointer `Send` into the event pump task.
/// Safety: the embedder guarantees `user_data` outlives [`rtci_cr_pc_destroy`], and
/// [`rtci_cr_pc_destroy`] joins the event pump task before returning.
#[derive(Copy, Clone)]
struct SendUserData(*mut c_void);
// SAFETY: `user_data` is an opaque embedder token; callbacks are synchronized by shutdown join.
unsafe impl Send for SendUserData {}
// SAFETY: `user_data` is only passed back to embedder C callbacks.
unsafe impl Sync for SendUserData {}

/// Opaque factory owning the shared multi-thread Tokio runtime for all Chromium peer connections.
pub struct RtciCrFactory {
    runtime: tokio::runtime::Runtime,
    rtci_runtime: Arc<TokioRuntime>,
}

/// Opaque peer connection handle backed by `rtci` + `rtci_stream_driver::PeerDriver`.
pub struct RtciCrPeerConnection {
    handle: PeerHandle,
    callbacks_active: Arc<AtomicBool>,
    task_join: Option<Box<dyn rtci_stream_driver::runtime::JoinHandle>>,
    event_pump_done: Option<mpsc::Receiver<()>>,
}

/// JSON configuration accepted by [`rtci_cr_pc_create`].
#[derive(Debug, Default, Deserialize)]
#[serde(rename_all = "camelCase", default)]
struct BridgeConfigJson {
    ice_servers: Vec<IceServerJson>,
    ice_transport_policy: Option<String>,
    bundle_policy: Option<String>,
    /// Optional explicit local bind addresses (e.g. `["127.0.0.1"]` for loopback tests).
    bind_addresses: Vec<String>,
    /// Whether to allow mDNS sockets (defaults to `false` when explicit loopback addresses are given).
    mdns_sockets: Option<bool>,
    /// Behaviour profile: `"chrome"` (default), `"rfc"`, `"performance"`, or `"strict_rfc"`.
    profile: Option<String>,
    /// Prefer ML-KEM-1024 (`SecP384r1MLKEM1024`) over `X25519MLKEM768` in DTLS 1.3.
    prefer_post_quantum_1024: Option<bool>,
}

#[derive(Debug, Default, Deserialize)]
#[serde(rename_all = "camelCase", default)]
struct IceServerJson {
    #[serde(default)]
    urls: IceServerUrls,
    username: Option<String>,
    credential: Option<String>,
}

#[derive(Debug, Deserialize)]
#[serde(untagged)]
enum IceServerUrls {
    One(String),
    Many(Vec<String>),
}

impl Default for IceServerUrls {
    fn default() -> Self {
        Self::Many(Vec::new())
    }
}

fn build_peer_connection(cfg: &BridgeConfigJson) -> Result<(RTCPeerConnection, PeerDriverConfig), String> {
    let profile = match cfg.profile.as_deref().unwrap_or("chrome") {
        "chrome" => BehaviourProfile::Chrome,
        "rfc" => BehaviourProfile::Rfc,
        "performance" => BehaviourProfile::Performance,
        "strict_rfc" => BehaviourProfile::StrictRfc,
        other => return Err(format!("unknown behaviour profile: {other}")),
    };

    let mut setting_builder = SettingEngineBuilder::new().with_behaviour_profile(profile);
    if let Some(prefer_1024) = cfg.prefer_post_quantum_1024 {
        setting_builder = setting_builder.dtls(|d| d.with_prefer_post_quantum_1024(prefer_1024));
    }
    let setting_engine = setting_builder.build();

    let mut media_engine = MediaEngine::for_profile(profile);
    media_engine
        .register_default_codecs()
        .map_err(|e| format!("register_default_codecs failed: {e}"))?;

    let registry = register_default_interceptors(rtci::interceptor::Registry::new(), &mut media_engine)
        .map_err(|e| format!("register_default_interceptors failed: {e}"))?;

    let mut rtc_cfg = RTCConfigurationBuilder::new();
    if !cfg.ice_servers.is_empty() {
        let mut servers = Vec::with_capacity(cfg.ice_servers.len());
        for s in &cfg.ice_servers {
            let urls = match &s.urls {
                IceServerUrls::One(u) => vec![u.clone()],
                IceServerUrls::Many(v) => v.clone(),
            };
            servers.push(RTCIceServer {
                urls,
                username: s.username.clone().unwrap_or_default(),
                credential: s.credential.clone().unwrap_or_default(),
            });
        }
        rtc_cfg = rtc_cfg.with_ice_servers(servers);
    }

    if let Some(policy) = cfg.ice_transport_policy.as_deref() {
        let mapped = match policy {
            "relay" => RTCIceTransportPolicy::Relay,
            "all" => RTCIceTransportPolicy::All,
            other => return Err(format!("invalid iceTransportPolicy: {other}")),
        };
        rtc_cfg = rtc_cfg.with_ice_transport_policy(mapped);
    }

    if let Some(bundle) = cfg.bundle_policy.as_deref() {
        let mapped = match bundle {
            "balanced" => RTCBundlePolicy::Balanced,
            "max-compat" => RTCBundlePolicy::MaxCompat,
            "max-bundle" => RTCBundlePolicy::MaxBundle,
            other => return Err(format!("invalid bundlePolicy: {other}")),
        };
        rtc_cfg = rtc_cfg.with_bundle_policy(mapped);
    }

    let pc = RTCPeerConnectionBuilder::new()
        .with_configuration(rtc_cfg.build())
        .with_setting_engine(setting_engine)
        .with_media_engine(media_engine)
        .with_interceptor_registry(registry)
        .build(Instant::now())
        .map_err(|e| format!("RTCPeerConnectionBuilder::build failed: {e}"))?;

    let driver_cfg = if !cfg.bind_addresses.is_empty() {
        let mut addrs = Vec::with_capacity(cfg.bind_addresses.len());
        for raw in &cfg.bind_addresses {
            let ip: IpAddr = raw
                .parse()
                .map_err(|e| format!("invalid bind address `{raw}`: {e}"))?;
            addrs.push(ip);
        }
        let all_loopback = addrs.iter().all(IpAddr::is_loopback);
        let mdns = cfg.mdns_sockets.unwrap_or(!all_loopback);
        PeerDriverConfig::on(addrs).with_mdns_sockets(mdns)
    } else {
        let mut dc = PeerDriverConfig::on_interfaces(
            AddressSelection::default().with_loopback_when_alone(true),
        );
        if let Some(mdns) = cfg.mdns_sockets {
            dc = dc.with_mdns_sockets(mdns);
        }
        dc
    };

    Ok((pc, driver_cfg))
}

fn serialize_stats_report(report: &RTCStatsReport) -> Result<String, serde_json::Error> {
    let mut map = serde_json::Map::with_capacity(report.len());
    for entry in report.iter() {
        let id = entry.id().to_string();
        let mut val = match entry {
            RTCStatsReportEntry::PeerConnection(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::Transport(s) => {
                let mut v = serde_json::to_value(s)?;
                if let Some(group) = report.tls_group(&id)
                    && let Some(obj) = v.as_object_mut()
                {
                    obj.insert("tlsGroup".to_string(), serde_json::Value::String(group.to_string()));
                }
                v
            }
            RTCStatsReportEntry::IceCandidatePair(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::LocalCandidate(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::RemoteCandidate(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::Certificate(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::Codec(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::DataChannel(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::InboundRtp(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::OutboundRtp(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::RemoteInboundRtp(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::RemoteOutboundRtp(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::AudioSource(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::VideoSource(s) => serde_json::to_value(s)?,
            RTCStatsReportEntry::AudioPlayout(s) => serde_json::to_value(s)?,
            _ => continue,
        };
        if let Some(obj) = val.as_object_mut() {
            obj.entry("id".to_string())
                .or_insert_with(|| serde_json::Value::String(id.clone()));
        }
        map.insert(id, val);
    }
    serde_json::to_string(&serde_json::Value::Object(map))
}

fn dispatch_event(
    event: PeerTaskEvent,
    callbacks: &RtciCrCallbacks,
    user_data: SendUserData,
    handle: &PeerHandle,
) {
    match event {
        PeerTaskEvent::Connection(ev) => match *ev {
            RTCPeerConnectionEvent::OnIceCandidateEvent(ice_ev) => {
                if let Some(cb) = callbacks.on_ice_candidate {
                    let (cand_str, mid_opt, mline_idx) = match ice_ev.candidate {
                        Some(c) if !c.end_of_candidates => match c.to_json() {
                            Ok(init) => (
                                init.candidate,
                                init.sdp_mid,
                                init.sdp_mline_index.map_or(-1, i32::from),
                            ),
                            Err(_) => return,
                        },
                        _ => (String::new(), None, -1),
                    };
                    let Ok(c_cand) = CString::new(cand_str) else {
                        return;
                    };
                    let c_mid = mid_opt.and_then(|m| CString::new(m).ok());
                    let mid_ptr = c_mid.as_ref().map_or(ptr::null(), |s| s.as_ptr());
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, c_cand.as_ptr(), mid_ptr, mline_idx) };
                }
            }
            RTCPeerConnectionEvent::OnConnectionStateChangeEvent(state) => {
                if let Some(cb) = callbacks.on_connection_state {
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, state.into()) };
                }
            }
            RTCPeerConnectionEvent::OnIceConnectionStateChangeEvent(state) => {
                if let Some(cb) = callbacks.on_ice_connection_state {
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, state.into()) };
                }
            }
            RTCPeerConnectionEvent::OnIceGatheringStateChangeEvent(state) => {
                if let Some(cb) = callbacks.on_ice_gathering_state {
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, state.into()) };
                }
            }
            RTCPeerConnectionEvent::OnSignalingStateChangeEvent(state) => {
                if let Some(cb) = callbacks.on_signaling_state {
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, state.into()) };
                }
            }
            RTCPeerConnectionEvent::OnNegotiationNeededEvent => {
                if let Some(cb) = callbacks.on_negotiation_needed {
                    // SAFETY: Callback and `user_data` are guaranteed valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0) };
                }
            }
            RTCPeerConnectionEvent::OnDataChannel(dc_ev) => match dc_ev {
                RTCDataChannelEvent::OnDataChannel(dc_id) => {
                    if let Some(cb) = callbacks.on_data_channel {
                        let label = call_on_peer(handle, move |d| {
                            d.pc_mut()
                                .data_channel(dc_id)
                                .map(|dc| dc.label().to_string())
                                .unwrap_or_default()
                        })
                        .unwrap_or_default();
                        let c_label = CString::new(label).unwrap_or_default();
                        // SAFETY: Callback and `user_data` are valid while `callbacks_active` is true.
                        unsafe { cb(user_data.0, dc_id as u32, c_label.as_ptr()) };
                    }
                }
                RTCDataChannelEvent::OnOpen(dc_id) => {
                    if let Some(cb) = callbacks.on_data_channel_open {
                        // SAFETY: Callback and `user_data` are valid while `callbacks_active` is true.
                        unsafe { cb(user_data.0, dc_id as u32) };
                    }
                }
                RTCDataChannelEvent::OnClose(dc_id) => {
                    if let Some(cb) = callbacks.on_data_channel_close {
                        // SAFETY: Callback and `user_data` are valid while `callbacks_active` is true.
                        unsafe { cb(user_data.0, dc_id as u32) };
                    }
                }
                _ => {}
            },
            _ => {}
        },
        PeerTaskEvent::Message(tagged) => match tagged.message {
            RTCMessage::DataChannelMessage(dc_id, msg) => {
                DC_BYTES_RECEIVED.fetch_add(msg.data.len() as u64, Ordering::Relaxed);
                if let Some(cb) = callbacks.on_data_channel_message {
                    let is_binary = !msg.is_string;
                    // SAFETY: Callback and `user_data` are valid while `callbacks_active` is true.
                    unsafe {
                        cb(
                            user_data.0,
                            dc_id as u32,
                            msg.data.as_ptr(),
                            msg.data.len(),
                            is_binary,
                        )
                    };
                }
            }
            RTCMessage::RtpPacket(_track_id, pkt) => {
                if let Some(cb) = callbacks.on_rtp_packet
                    && let Ok(bytes) = pkt.marshal()
                {
                    // SAFETY: Callback and `user_data` are valid while `callbacks_active` is true.
                    unsafe { cb(user_data.0, pkt.header.ssrc, bytes.as_ptr(), bytes.len()) };
                }
            }
            _ => {}
        },
        _ => {}
    }
}

// ============================================================================
// Extern "C" ABI
// ============================================================================

/// Creates a shared [`RtciCrFactory`] owning a single multi-thread Tokio runtime.
///
/// Returns `NULL` on failure (check [`rtci_cr_last_error`]). Free with [`rtci_cr_factory_destroy`].
#[unsafe(no_mangle)]
pub extern "C" fn rtci_cr_factory_create() -> *mut RtciCrFactory {
    clear_last_error();
    let res = catch_unwind(AssertUnwindSafe(|| {
        let worker_threads = std::thread::available_parallelism()
            .map(|n| n.get().clamp(2, 8))
            .unwrap_or(2);
        let runtime = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(worker_threads)
            .thread_name("rtci-cr-worker")
            .enable_all()
            .build()
            .map_err(|e| format!("failed to build Tokio runtime: {e}"))?;
        let rtci_runtime = Arc::new(TokioRuntime::with_handle(runtime.handle().clone()));
        FACTORIES_ACTIVE.fetch_add(1, Ordering::Relaxed);
        Ok::<_, String>(Box::into_raw(Box::new(RtciCrFactory {
            runtime,
            rtci_runtime,
        })))
    }));

    match res {
        Ok(Ok(ptr)) => ptr,
        Ok(Err(msg)) => {
            set_last_error(msg);
            ptr::null_mut()
        }
        Err(_) => {
            set_last_error("internal Rust panic caught in rtci_cr_factory_create");
            ptr::null_mut()
        }
    }
}

/// Destroys a factory created by [`rtci_cr_factory_create`].
///
/// All peer connections created from `factory` must be destroyed first. `NULL` is a no-op.
///
/// # Safety
/// `factory` must be `NULL` or a pointer returned by [`rtci_cr_factory_create`] not yet destroyed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_factory_destroy(factory: *mut RtciCrFactory) {
    if factory.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller guarantees `factory` is a valid owned pointer from `rtci_cr_factory_create`.
        let boxed = unsafe { Box::from_raw(factory) };
        FACTORIES_ACTIVE.fetch_sub(1, Ordering::Relaxed);
        boxed.runtime.shutdown_timeout(Duration::from_secs(2));
    }));
}

/// Creates a new peer connection backed by `rtci` on `factory`'s shared Tokio runtime.
///
/// `config_json` may be `NULL` or empty for default Chrome-profile settings.
/// `callbacks` may be `NULL` if no callbacks are required.
/// Returns `NULL` on error (check [`rtci_cr_last_error`]).
///
/// # Safety
/// - `factory` must be a valid pointer from [`rtci_cr_factory_create`].
/// - `config_json`, if non-null, must be a valid NUL-terminated UTF-8 string.
/// - `callbacks`, if non-null, must point to a valid [`RtciCrCallbacks`] struct.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_create(
    factory: *mut RtciCrFactory,
    config_json: *const c_char,
    callbacks: *const RtciCrCallbacks,
    user_data: *mut c_void,
) -> *mut RtciCrPeerConnection {
    clear_last_error();
    let res = catch_unwind(AssertUnwindSafe(|| {
        if factory.is_null() {
            set_last_error("null pointer for `factory`");
            return ptr::null_mut();
        }
        // SAFETY: Caller guarantees `factory` is valid for the duration of this call.
        let factory_ref = unsafe { &*factory };

        // SAFETY: Caller guarantees `config_json` is a valid C string if non-null.
        let cfg_str = match unsafe { read_optional_str(config_json, "config_json") } {
            Ok(s) => s,
            Err(_) => return ptr::null_mut(),
        };

        let cfg: BridgeConfigJson = match cfg_str {
            Some(s) if !s.trim().is_empty() => match serde_json::from_str(s) {
                Ok(parsed) => parsed,
                Err(e) => {
                    set_last_error(format!("invalid config_json: {e}"));
                    return ptr::null_mut();
                }
            },
            _ => BridgeConfigJson::default(),
        };

        let cbs = if callbacks.is_null() {
            RtciCrCallbacks::default()
        } else {
            // SAFETY: Caller guarantees `callbacks` is readable when non-null.
            unsafe { *callbacks }
        };

        let (pc, driver_cfg) = match build_peer_connection(&cfg) {
            Ok(pair) => pair,
            Err(e) => {
                set_last_error(e);
                return ptr::null_mut();
            }
        };

        let driver = PeerDriver::with_runtime(factory_ref.rtci_runtime.clone(), pc, driver_cfg);
        let (task, handle, events) = peer_task(driver);
        let task_join = task.spawn();

        let callbacks_active = Arc::new(AtomicBool::new(true));
        let active_flag = callbacks_active.clone();
        let pump_handle = handle.clone();
        let send_ud = SendUserData(user_data);
        let (done_tx, done_rx) = mpsc::channel();

        factory_ref.runtime.spawn(async move {
            while let Some(ev) = events.recv().await {
                if matches!(ev, PeerTaskEvent::Ended) {
                    break;
                }
                if !active_flag.load(Ordering::Acquire) {
                    continue;
                }
                dispatch_event(ev, &cbs, send_ud, &pump_handle);
            }
            let _ = done_tx.send(());
        });

        PCS_CREATED.fetch_add(1, Ordering::Relaxed);
        PCS_ACTIVE.fetch_add(1, Ordering::Relaxed);

        Box::into_raw(Box::new(RtciCrPeerConnection {
            handle,
            callbacks_active,
            task_join: Some(task_join),
            event_pump_done: Some(done_rx),
        }))
    }));

    match res {
        Ok(ptr) => ptr,
        Err(_) => {
            set_last_error("internal Rust panic caught in rtci_cr_pc_create");
            ptr::null_mut()
        }
    }
}

/// Closes the peer connection without freeing the handle (stats may still be queried before destroy).
///
/// # Safety
/// `pc` must be a valid pointer from [`rtci_cr_pc_create`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_close(pc: *mut RtciCrPeerConnection) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        match call_on_peer(&pc_ref.handle, |d| d.pc_mut().close()) {
            Ok(Ok(())) => RtciCrStatus::Ok,
            Ok(Err(e)) => {
                set_last_error(format!("close failed: {e}"));
                RtciCrStatus::ErrProtocol
            }
            Err(status) => status,
        }
    })
}

/// Shuts down the peer connection task, waits for event callbacks to drain, and frees `pc`.
///
/// Guaranteed no further C callbacks will be invoked after this function returns. `NULL` is a no-op.
///
/// # Safety
/// `pc` must be `NULL` or a valid owned pointer from [`rtci_cr_pc_create`] not yet destroyed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_destroy(pc: *mut RtciCrPeerConnection) {
    if pc.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller guarantees `pc` is a valid owned pointer from `rtci_cr_pc_create`.
        let mut boxed = unsafe { Box::from_raw(pc) };
        boxed.callbacks_active.store(false, Ordering::Release);
        let _ = if tokio::runtime::Handle::try_current().is_ok() {
            tokio::task::block_in_place(|| {
                boxed.handle.shutdown_blocking(Duration::from_millis(250))
            })
        } else {
            boxed.handle.shutdown_blocking(Duration::from_millis(250))
        };
        if let Some(join) = boxed.task_join.take() {
            join.abort();
        }
        if let Some(done_rx) = boxed.event_pump_done.take() {
            let _ = done_rx.recv_timeout(Duration::from_secs(2));
        }
        PCS_ACTIVE.fetch_sub(1, Ordering::Relaxed);
    }));
}

/// Creates an SDP offer. Allocates `*out_sdp` (free with [`rtci_cr_string_free`]).
///
/// # Safety
/// `pc` must be valid, `out_sdp` must be writable, and `out_len` must be writable if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_create_offer(
    pc: *mut RtciCrPeerConnection,
    ice_restart: bool,
    out_sdp: *mut *mut c_char,
    out_len: *mut usize,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() || out_sdp.is_null() {
            set_last_error("null pointer argument to rtci_cr_pc_create_offer");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        let options = if ice_restart {
            let mut o = RTCOfferOptions::new();
            o.ice_restart = true;
            Some(o)
        } else {
            None
        };
        let sdp = match call_on_peer(&pc_ref.handle, move |d| d.pc_mut().create_offer(options)) {
            Ok(Ok(desc)) => desc.sdp,
            Ok(Err(e)) => {
                set_last_error(format!("create_offer failed: {e}"));
                return RtciCrStatus::ErrProtocol;
            }
            Err(status) => return status,
        };
        // SAFETY: Caller guarantees `out_sdp` and `out_len` are writable.
        unsafe { write_out_string(sdp, out_sdp, out_len) }
    })
}

/// Creates an SDP answer. Allocates `*out_sdp` (free with [`rtci_cr_string_free`]).
///
/// # Safety
/// `pc` must be valid, `out_sdp` must be writable, and `out_len` must be writable if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_create_answer(
    pc: *mut RtciCrPeerConnection,
    out_sdp: *mut *mut c_char,
    out_len: *mut usize,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() || out_sdp.is_null() {
            set_last_error("null pointer argument to rtci_cr_pc_create_answer");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        let sdp = match call_on_peer(&pc_ref.handle, |d| d.pc_mut().create_answer(None)) {
            Ok(Ok(desc)) => desc.sdp,
            Ok(Err(e)) => {
                set_last_error(format!("create_answer failed: {e}"));
                return RtciCrStatus::ErrProtocol;
            }
            Err(status) => return status,
        };
        // SAFETY: Caller guarantees `out_sdp` and `out_len` are writable.
        unsafe { write_out_string(sdp, out_sdp, out_len) }
    })
}

fn parse_sdp(sdp_type: RtciCrSdpType, sdp: Option<&str>) -> Result<RTCSessionDescription, RtciCrStatus> {
    let parsed = match sdp_type {
        RtciCrSdpType::Offer => {
            let text = sdp.ok_or_else(|| {
                set_last_error("null SDP for offer");
                RtciCrStatus::ErrNull
            })?;
            RTCSessionDescription::offer(text.to_string())
        }
        RtciCrSdpType::Answer => {
            let text = sdp.ok_or_else(|| {
                set_last_error("null SDP for answer");
                RtciCrStatus::ErrNull
            })?;
            RTCSessionDescription::answer(text.to_string())
        }
        RtciCrSdpType::Pranswer => {
            let text = sdp.ok_or_else(|| {
                set_last_error("null SDP for pranswer");
                RtciCrStatus::ErrNull
            })?;
            RTCSessionDescription::pranswer(text.to_string())
        }
        RtciCrSdpType::Rollback => {
            let opt = sdp.filter(|s| !s.is_empty()).map(str::to_string);
            RTCSessionDescription::rollback(opt)
        }
    };
    parsed.map_err(|e| {
        set_last_error(format!("failed to parse SDP: {e}"));
        RtciCrStatus::ErrProtocol
    })
}

/// Applies a local session description and triggers ICE candidate gathering.
///
/// # Safety
/// `pc` must be valid, and `sdp` (when non-null) must be a valid NUL-terminated UTF-8 string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_set_local_description(
    pc: *mut RtciCrPeerConnection,
    sdp_type: RtciCrSdpType,
    sdp: *const c_char,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        // SAFETY: Caller guarantees `sdp` is a valid C string if non-null.
        let sdp_opt = match unsafe { read_optional_str(sdp, "sdp") } {
            Ok(v) => v,
            Err(status) => return status,
        };
        let desc = match parse_sdp(sdp_type, sdp_opt) {
            Ok(d) => d,
            Err(status) => return status,
        };
        match call_on_peer(&pc_ref.handle, move |d| {
            let now = d.runtime().now();
            d.pc_mut().set_local_description(now, desc)
        }) {
            Ok(Ok(())) => RtciCrStatus::Ok,
            Ok(Err(e)) => {
                set_last_error(format!("set_local_description failed: {e}"));
                RtciCrStatus::ErrProtocol
            }
            Err(status) => status,
        }
    })
}

/// Applies a remote session description.
///
/// # Safety
/// `pc` must be valid, and `sdp` (when non-null) must be a valid NUL-terminated UTF-8 string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_set_remote_description(
    pc: *mut RtciCrPeerConnection,
    sdp_type: RtciCrSdpType,
    sdp: *const c_char,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        // SAFETY: Caller guarantees `sdp` is a valid C string if non-null.
        let sdp_opt = match unsafe { read_optional_str(sdp, "sdp") } {
            Ok(v) => v,
            Err(status) => return status,
        };
        let desc = match parse_sdp(sdp_type, sdp_opt) {
            Ok(d) => d,
            Err(status) => return status,
        };
        match call_on_peer(&pc_ref.handle, move |d| {
            let now = d.runtime().now();
            d.pc_mut().set_remote_description(now, desc)
        }) {
            Ok(Ok(())) => RtciCrStatus::Ok,
            Ok(Err(e)) => {
                set_last_error(format!("set_remote_description failed: {e}"));
                RtciCrStatus::ErrProtocol
            }
            Err(status) => status,
        }
    })
}

/// Adds a remote trickled ICE candidate (or end-of-candidates when `candidate` is `NULL` or `""`).
///
/// Pass `sdp_mline_index < 0` when `sdpMLineIndex` is absent.
///
/// # Safety
/// `pc` must be valid; `candidate` and `sdp_mid`, if non-null, must be valid NUL-terminated UTF-8.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_add_ice_candidate(
    pc: *mut RtciCrPeerConnection,
    candidate: *const c_char,
    sdp_mid: *const c_char,
    sdp_mline_index: i32,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        // SAFETY: Caller guarantees valid C strings if non-null.
        let cand_str = match unsafe { read_optional_str(candidate, "candidate") } {
            Ok(v) => v.unwrap_or_default().to_string(),
            Err(status) => return status,
        };
        // SAFETY: Caller guarantees valid C strings if non-null.
        let mid_opt = match unsafe { read_optional_str(sdp_mid, "sdp_mid") } {
            Ok(v) => v.map(str::to_string),
            Err(status) => return status,
        };
        let mline_opt = if sdp_mline_index < 0 {
            None
        } else if sdp_mline_index <= i32::from(u16::MAX) {
            Some(sdp_mline_index as u16)
        } else {
            set_last_error(format!("sdp_mline_index out of range: {sdp_mline_index}"));
            return RtciCrStatus::ErrInvalidArg;
        };

        let init = RTCIceCandidateInit {
            candidate: cand_str,
            sdp_mid: mid_opt,
            sdp_mline_index: mline_opt,
            ..Default::default()
        };

        match call_on_peer(&pc_ref.handle, move |d| d.pc_mut().add_remote_candidate(init)) {
            Ok(Ok(())) => RtciCrStatus::Ok,
            Ok(Err(e)) => {
                set_last_error(format!("add_remote_candidate failed: {e}"));
                RtciCrStatus::ErrProtocol
            }
            Err(status) => status,
        }
    })
}

/// Creates a WebRTC data channel and returns its non-negative ID (`>= 0`), or `-status` on error.
///
/// Pass `-1` for `max_retransmits` or `max_packet_life_time` to leave them unset.
///
/// # Safety
/// `pc` must be valid, and `label` must be a valid NUL-terminated UTF-8 string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_create_data_channel(
    pc: *mut RtciCrPeerConnection,
    label: *const c_char,
    ordered: bool,
    max_retransmits: i32,
    max_packet_life_time: i32,
) -> i64 {
    clear_last_error();
    run_i64(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return Err(RtciCrStatus::ErrNull);
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        // SAFETY: Caller guarantees `label` is a valid C string.
        let label_str = unsafe { read_required_str(label, "label") }?.to_string();

        if max_retransmits >= 0 && max_packet_life_time >= 0 {
            set_last_error("cannot set both max_retransmits and max_packet_life_time");
            return Err(RtciCrStatus::ErrInvalidArg);
        }

        let mut init = RTCDataChannelInit::default();
        init.ordered = ordered;
        if max_retransmits >= 0 {
            if max_retransmits > i32::from(u16::MAX) {
                set_last_error(format!("max_retransmits out of range: {max_retransmits}"));
                return Err(RtciCrStatus::ErrInvalidArg);
            }
            init.max_retransmits = Some(max_retransmits as u16);
        }
        if max_packet_life_time >= 0 {
            if max_packet_life_time > i32::from(u16::MAX) {
                set_last_error(format!(
                    "max_packet_life_time out of range: {max_packet_life_time}"
                ));
                return Err(RtciCrStatus::ErrInvalidArg);
            }
            init.max_packet_life_time = Some(max_packet_life_time as u16);
        }

        let dc_id = call_on_peer(&pc_ref.handle, move |d| {
            d.pc_mut()
                .create_data_channel(&label_str, Some(init))
                .map(|dc| dc.id())
        })?
        .map_err(|e| {
            set_last_error(format!("create_data_channel failed: {e}"));
            RtciCrStatus::ErrProtocol
        })?;

        DCS_CREATED.fetch_add(1, Ordering::Relaxed);
        Ok(dc_id as i64)
    })
}

/// Sends a text or binary message over data channel `dc_id`.
///
/// # Safety
/// `pc` must be valid. If `len > 0`, `data` must point to `len` readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_dc_send(
    pc: *mut RtciCrPeerConnection,
    dc_id: u32,
    data: *const u8,
    len: usize,
    is_binary: bool,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        if len > 0 && data.is_null() {
            set_last_error("null pointer for `data` with non-zero `len`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        let payload = if len == 0 {
            Vec::new()
        } else {
            // SAFETY: Caller guarantees `data` points to `len` readable bytes.
            unsafe { slice::from_raw_parts(data, len) }.to_vec()
        };

        if !is_binary {
            let text = match String::from_utf8(payload) {
                Ok(s) => s,
                Err(e) => {
                    set_last_error(format!("invalid UTF-8 for text data channel message: {e}"));
                    return RtciCrStatus::ErrInvalidArg;
                }
            };
            let byte_len = text.len() as u64;
            let res = call_on_peer(&pc_ref.handle, move |d| {
                let now = d.runtime().now();
                let Some(mut dc) = d.pc_mut().data_channel(dc_id as RTCDataChannelId) else {
                    return Err(RtciCrStatus::ErrNotFound);
                };
                dc.send_text(now, text).map_err(|e| {
                    set_last_error(format!("dc.send_text failed: {e}"));
                    RtciCrStatus::ErrProtocol
                })
            });
            match res {
                Ok(Ok(())) => {
                    DC_BYTES_SENT.fetch_add(byte_len, Ordering::Relaxed);
                    RtciCrStatus::Ok
                }
                Ok(Err(status)) => status,
                Err(status) => status,
            }
        } else {
            let byte_len = payload.len() as u64;
            let res = call_on_peer(&pc_ref.handle, move |d| {
                let now = d.runtime().now();
                let Some(mut dc) = d.pc_mut().data_channel(dc_id as RTCDataChannelId) else {
                    return Err(RtciCrStatus::ErrNotFound);
                };
                dc.send(now, BytesMut::from(&payload[..])).map_err(|e| {
                    set_last_error(format!("dc.send failed: {e}"));
                    RtciCrStatus::ErrProtocol
                })
            });
            match res {
                Ok(Ok(())) => {
                    DC_BYTES_SENT.fetch_add(byte_len, Ordering::Relaxed);
                    RtciCrStatus::Ok
                }
                Ok(Err(status)) => status,
                Err(status) => status,
            }
        }
    })
}

/// Closes data channel `dc_id`.
///
/// # Safety
/// `pc` must be a valid pointer from [`rtci_cr_pc_create`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_dc_close(
    pc: *mut RtciCrPeerConnection,
    dc_id: u32,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        let res = call_on_peer(&pc_ref.handle, move |d| {
            let Some(mut dc) = d.pc_mut().data_channel(dc_id as RTCDataChannelId) else {
                return Err(RtciCrStatus::ErrNotFound);
            };
            dc.close().map_err(|e| {
                set_last_error(format!("dc.close failed: {e}"));
                RtciCrStatus::ErrProtocol
            })
        });
        match res {
            Ok(Ok(())) => RtciCrStatus::Ok,
            Ok(Err(status)) => status,
            Err(status) => status,
        }
    })
}

/// Returns the number of queued outbound bytes on data channel `dc_id` (0 if closed/not found).
///
/// # Safety
/// `pc` must be a valid pointer from [`rtci_cr_pc_create`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_dc_buffered_amount(
    pc: *mut RtciCrPeerConnection,
    dc_id: u32,
) -> u64 {
    clear_last_error();
    let res = catch_unwind(AssertUnwindSafe(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return 0u64;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        call_on_peer(&pc_ref.handle, move |d| {
            d.pc_mut()
                .data_channel(dc_id as RTCDataChannelId)
                .map_or(0, |dc| dc.buffered_amount())
        })
        .unwrap_or(0)
    }));
    res.unwrap_or(0)
}

/// Adds an audio or video RTP transceiver and returns its non-negative ID (`>= 0`), or `-status` on error.
///
/// # Safety
/// `pc` must be a valid pointer from [`rtci_cr_pc_create`].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_add_transceiver(
    pc: *mut RtciCrPeerConnection,
    kind: RtciCrMediaKind,
    direction: RtciCrTransceiverDirection,
) -> i64 {
    clear_last_error();
    run_i64(|| {
        if pc.is_null() {
            set_last_error("null pointer for `pc`");
            return Err(RtciCrStatus::ErrNull);
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };

        let codec_kind = match kind {
            RtciCrMediaKind::Audio => RtpCodecKind::Audio,
            RtciCrMediaKind::Video => RtpCodecKind::Video,
        };
        let dir = match direction {
            RtciCrTransceiverDirection::SendRecv => RTCRtpTransceiverDirection::Sendrecv,
            RtciCrTransceiverDirection::SendOnly => RTCRtpTransceiverDirection::Sendonly,
            RtciCrTransceiverDirection::RecvOnly => RTCRtpTransceiverDirection::Recvonly,
            RtciCrTransceiverDirection::Inactive => RTCRtpTransceiverDirection::Inactive,
        };
        let init = RTCRtpTransceiverInit::with_direction(dir);

        let tx_id = call_on_peer(&pc_ref.handle, move |d| {
            d.pc_mut().add_transceiver_from_kind(codec_kind, Some(init))
        })?
        .map_err(|e| {
            set_last_error(format!("add_transceiver_from_kind failed: {e}"));
            RtciCrStatus::ErrProtocol
        })?;

        Ok(tx_id as i64)
    })
}

/// Writes a marshaled RTP packet to the sender of `transceiver_id`.
///
/// # Safety
/// `pc` must be valid, and `rtp_bytes` must point to `len` readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_write_rtp(
    pc: *mut RtciCrPeerConnection,
    transceiver_id: u32,
    rtp_bytes: *const u8,
    len: usize,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() || rtp_bytes.is_null() {
            set_last_error("null pointer argument to rtci_cr_pc_write_rtp");
            return RtciCrStatus::ErrNull;
        }
        if len < 12 {
            set_last_error(format!("RTP packet too short: {len} bytes"));
            return RtciCrStatus::ErrInvalidArg;
        }
        // SAFETY: Caller guarantees `pc` is valid and `rtp_bytes` has `len` readable bytes.
        let pc_ref = unsafe { &*pc };
        let raw = unsafe { slice::from_raw_parts(rtp_bytes, len) };
        let mut cursor = raw;
        let packet = match rtci::rtp::Packet::unmarshal(&mut cursor) {
            Ok(p) => p,
            Err(e) => {
                set_last_error(format!("invalid RTP packet: {e}"));
                return RtciCrStatus::ErrInvalidArg;
            }
        };

        let res = call_on_peer(&pc_ref.handle, move |d| {
            let now = d.runtime().now();
            let Some(sender_id) = d
                .pc_mut()
                .rtp_transceiver(transceiver_id as usize)
                .and_then(|t| t.sender())
            else {
                return Err(RtciCrStatus::ErrNotFound);
            };
            let Some(mut sender) = d.pc_mut().rtp_sender(sender_id) else {
                return Err(RtciCrStatus::ErrNotFound);
            };
            sender.write_rtp(now, packet).map_err(|e| {
                set_last_error(format!("write_rtp failed: {e}"));
                RtciCrStatus::ErrProtocol
            })
        });
        match res {
            Ok(Ok(())) => {
                RTP_PACKETS_WRITTEN.fetch_add(1, Ordering::Relaxed);
                RtciCrStatus::Ok
            }
            Ok(Err(status)) => status,
            Err(status) => status,
        }
    })
}

/// Captures a W3C `RTCStatsReport` snapshot serialized as a JSON object keyed by stat ID.
///
/// Transport entries are enriched with `tlsGroup` (e.g. `"X25519MLKEM768"`).
/// Allocates `*out_json` (free with [`rtci_cr_string_free`]).
///
/// # Safety
/// `pc` must be valid, `out_json` must be writable, and `out_len` must be writable if non-null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_pc_get_stats_json(
    pc: *mut RtciCrPeerConnection,
    out_json: *mut *mut c_char,
    out_len: *mut usize,
) -> RtciCrStatus {
    clear_last_error();
    run_status(|| {
        if pc.is_null() || out_json.is_null() {
            set_last_error("null pointer argument to rtci_cr_pc_get_stats_json");
            return RtciCrStatus::ErrNull;
        }
        // SAFETY: Caller guarantees `pc` is valid.
        let pc_ref = unsafe { &*pc };
        let json = match call_on_peer(&pc_ref.handle, |d| {
            let now = d.runtime().now();
            let report = d.pc_mut().get_stats(now, StatsSelector::None);
            serialize_stats_report(&report)
        }) {
            Ok(Ok(s)) => s,
            Ok(Err(e)) => {
                set_last_error(format!("failed to serialize stats report: {e}"));
                return RtciCrStatus::ErrInternal;
            }
            Err(status) => return status,
        };
        // SAFETY: Caller guarantees `out_json` and `out_len` are writable.
        unsafe { write_out_string(json, out_json, out_len) }
    })
}

/// Frees a NUL-terminated string allocated by `rtci_cr_*`. `NULL` is a no-op.
///
/// # Safety
/// `ptr` must be `NULL` or a pointer allocated by `rtci_cr_*` and not yet freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rtci_cr_string_free(ptr: *mut c_char, _len: usize) {
    if ptr.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        // SAFETY: Caller guarantees `ptr` was created via `CString::into_raw` by this crate.
        let _ = unsafe { CString::from_raw(ptr) };
    }));
}

/// Returns the static NUL-terminated bridge version string. Do NOT free.
#[unsafe(no_mangle)]
pub extern "C" fn rtci_cr_version() -> *const c_char {
    VERSION_CSTR.as_ptr().cast::<c_char>()
}

/// Returns the thread-local last error message (NUL-terminated, empty if none). Do NOT free.
#[unsafe(no_mangle)]
pub extern "C" fn rtci_cr_last_error() -> *const c_char {
    LAST_ERROR.with(|slot| slot.borrow().as_ptr())
}

/// Returns a newly allocated JSON string with engine version, DTLS 1.3 + post-quantum
/// capabilities, RFC compliance metadata, and live bridge counters.
///
/// Free the returned pointer with [`rtci_cr_string_free`].
#[unsafe(no_mangle)]
pub extern "C" fn rtci_cr_engine_metrics_json() -> *mut c_char {
    clear_last_error();
    let res = catch_unwind(AssertUnwindSafe(|| {
        let payload = serde_json::json!({
            "engine": "rtci",
            "bridgeVersion": env!("CARGO_PKG_VERSION"),
            "abiVersion": RTCI_CR_ABI_VERSION,
            "cryptoProvider": "aws-lc-rs",
            "behaviourProfileDefault": "chrome",
            "dtls": {
                "versions": ["1.3", "1.2"],
                "defaultVersion": "1.3",
                "postQuantumKeyExchange": true,
                "supportedGroups": ["X25519MLKEM768", "SecP384r1MLKEM1024", "x25519", "secp256r1", "secp384r1"]
            },
            "rfcCompliance": {
                "jsep": "RFC 9429",
                "ice": "RFC 8445",
                "iceTcp": "RFC 6544",
                "dtls13": "RFC 9147",
                "pqHybridTls": "RFC 10024",
                "bundle": "RFC 9143",
                "dataChannels": ["RFC 8831", "RFC 8832"],
                "sctp": "RFC 9260",
                "srtp": ["RFC 3711", "RFC 7714"],
                "twcc": "draft-holmer-rmcat-transport-wide-cc-extensions-01",
                "ccfb": "RFC 8888"
            },
            "counters": {
                "factoriesActive": FACTORIES_ACTIVE.load(Ordering::Relaxed),
                "peerConnectionsCreated": PCS_CREATED.load(Ordering::Relaxed),
                "peerConnectionsActive": PCS_ACTIVE.load(Ordering::Relaxed),
                "dataChannelsCreated": DCS_CREATED.load(Ordering::Relaxed),
                "rtpPacketsWritten": RTP_PACKETS_WRITTEN.load(Ordering::Relaxed),
                "dataChannelBytesSent": DC_BYTES_SENT.load(Ordering::Relaxed),
                "dataChannelBytesReceived": DC_BYTES_RECEIVED.load(Ordering::Relaxed)
            }
        });
        alloc_c_string(payload.to_string()).map(|(ptr, _)| ptr)
    }));

    match res {
        Ok(Ok(ptr)) => ptr,
        Ok(Err(_)) => ptr::null_mut(),
        Err(_) => {
            set_last_error("internal Rust panic caught in rtci_cr_engine_metrics_json");
            ptr::null_mut()
        }
    }
}

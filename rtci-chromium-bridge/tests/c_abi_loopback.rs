//! End-to-end integration test exercising the actual `extern "C"` ABI of
//! `rtci-chromium-bridge` across two `RtciCrPeerConnection` handles over loopback.

use rtci_chromium_bridge::{
    RtciCrCallbacks, RtciCrConnectionState, RtciCrMediaKind, RtciCrPeerConnection, RtciCrSdpType,
    RtciCrStatus, RtciCrTransceiverDirection, rtci_cr_dc_close, rtci_cr_dc_send,
    rtci_cr_engine_metrics_json, rtci_cr_factory_create, rtci_cr_factory_destroy,
    rtci_cr_last_error, rtci_cr_pc_add_ice_candidate, rtci_cr_pc_add_transceiver, rtci_cr_pc_close,
    rtci_cr_pc_create, rtci_cr_pc_create_answer, rtci_cr_pc_create_data_channel,
    rtci_cr_pc_create_offer, rtci_cr_pc_destroy, rtci_cr_pc_get_stats_json,
    rtci_cr_pc_set_local_description, rtci_cr_pc_set_remote_description, rtci_cr_string_free,
    rtci_cr_version,
};
use std::ffi::{CStr, CString, c_char, c_void};
use std::ptr;
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

#[derive(Debug, Clone)]
struct TrickledCandidate {
    candidate: String,
    sdp_mid: Option<String>,
    sdp_mline_index: i32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct ReceivedDcMsg {
    dc_id: u32,
    data: Vec<u8>,
    is_binary: bool,
}

#[derive(Default)]
struct PeerState {
    connection_state: Option<RtciCrConnectionState>,
    candidates: Vec<TrickledCandidate>,
    announced_dcs: Vec<(u32, String)>,
    open_dcs: Vec<u32>,
    closed_dcs: Vec<u32>,
    messages: Vec<ReceivedDcMsg>,
}

struct PeerShared {
    mu: Mutex<PeerState>,
    cv: Condvar,
}

impl PeerShared {
    fn new() -> Arc<Self> {
        Arc::new(Self {
            mu: Mutex::new(PeerState::default()),
            cv: Condvar::new(),
        })
    }

    fn wait_until(&self, timeout: Duration, pred: impl Fn(&PeerState) -> bool) -> bool {
        let deadline = Instant::now() + timeout;
        let mut guard = self.mu.lock().expect("mutex poisoned");
        while !pred(&guard) {
            let Some(rem) = deadline.checked_duration_since(Instant::now()) else {
                return false;
            };
            let (g, res) = self.cv.wait_timeout(guard, rem).expect("mutex poisoned");
            guard = g;
            if res.timed_out() && !pred(&guard) {
                return false;
            }
        }
        true
    }
}

unsafe extern "C" fn on_ice_candidate(
    user_data: *mut c_void,
    candidate: *const c_char,
    sdp_mid: *const c_char,
    sdp_mline_index: i32,
) {
    // SAFETY: `user_data` points to `PeerShared` owned by the test until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let cand_str = if candidate.is_null() {
        String::new()
    } else {
        // SAFETY: Bridge passes valid NUL-terminated UTF-8 strings.
        unsafe { CStr::from_ptr(candidate) }
            .to_string_lossy()
            .into_owned()
    };
    let mid_opt = if sdp_mid.is_null() {
        None
    } else {
        // SAFETY: Bridge passes valid NUL-terminated UTF-8 strings.
        Some(
            unsafe { CStr::from_ptr(sdp_mid) }
                .to_string_lossy()
                .into_owned(),
        )
    };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.candidates.push(TrickledCandidate {
        candidate: cand_str,
        sdp_mid: mid_opt,
        sdp_mline_index,
    });
    shared.cv.notify_all();
}

unsafe extern "C" fn on_connection_state(user_data: *mut c_void, state: RtciCrConnectionState) {
    // SAFETY: `user_data` points to `PeerShared` live until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.connection_state = Some(state);
    shared.cv.notify_all();
}

unsafe extern "C" fn on_data_channel(user_data: *mut c_void, dc_id: u32, label: *const c_char) {
    // SAFETY: `user_data` points to `PeerShared` live until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let label_str = if label.is_null() {
        String::new()
    } else {
        // SAFETY: Bridge passes valid NUL-terminated UTF-8 strings.
        unsafe { CStr::from_ptr(label) }
            .to_string_lossy()
            .into_owned()
    };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.announced_dcs.push((dc_id, label_str));
    shared.cv.notify_all();
}

unsafe extern "C" fn on_data_channel_open(user_data: *mut c_void, dc_id: u32) {
    // SAFETY: `user_data` points to `PeerShared` live until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.open_dcs.push(dc_id);
    shared.cv.notify_all();
}

unsafe extern "C" fn on_data_channel_close(user_data: *mut c_void, dc_id: u32) {
    // SAFETY: `user_data` points to `PeerShared` live until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.closed_dcs.push(dc_id);
    shared.cv.notify_all();
}

unsafe extern "C" fn on_data_channel_message(
    user_data: *mut c_void,
    dc_id: u32,
    data: *const u8,
    len: usize,
    is_binary: bool,
) {
    // SAFETY: `user_data` points to `PeerShared` live until after `rtci_cr_pc_destroy`.
    let shared = unsafe { &*(user_data as *const PeerShared) };
    let bytes = if len == 0 || data.is_null() {
        Vec::new()
    } else {
        // SAFETY: Bridge passes valid byte slice of length `len`.
        unsafe { std::slice::from_raw_parts(data, len) }.to_vec()
    };
    let mut guard = shared.mu.lock().expect("mutex poisoned");
    guard.messages.push(ReceivedDcMsg {
        dc_id,
        data: bytes,
        is_binary,
    });
    shared.cv.notify_all();
}

fn drain_and_forward_candidates(src: &PeerShared, dst_pc: *mut RtciCrPeerConnection) {
    let pending: Vec<TrickledCandidate> = {
        let mut guard = src.mu.lock().expect("mutex poisoned");
        std::mem::take(&mut guard.candidates)
    };
    for c in pending {
        let c_cand = CString::new(c.candidate).expect("valid cstr");
        let c_mid = c.sdp_mid.map(|m| CString::new(m).expect("valid cstr"));
        let mid_ptr = c_mid.as_ref().map_or(ptr::null(), |s| s.as_ptr());
        let st = unsafe {
            rtci_cr_pc_add_ice_candidate(dst_pc, c_cand.as_ptr(), mid_ptr, c.sdp_mline_index)
        };
        assert_eq!(st, RtciCrStatus::Ok, "add_ice_candidate failed");
    }
}

fn last_error_string() -> String {
    let ptr = rtci_cr_last_error();
    if ptr.is_null() {
        return String::new();
    }
    // SAFETY: `rtci_cr_last_error` returns a valid NUL-terminated C string.
    unsafe { CStr::from_ptr(ptr) }
        .to_string_lossy()
        .into_owned()
}

#[test]
fn c_abi_end_to_end_dtls13_datachannel_and_stats_loopback() {
    // 1. Version & engine metadata checks.
    let ver = unsafe { CStr::from_ptr(rtci_cr_version()) }
        .to_str()
        .expect("utf8 version");
    assert!(ver.starts_with("rtci-chromium-bridge/"), "version={ver}");

    let metrics_ptr = rtci_cr_engine_metrics_json();
    assert!(!metrics_ptr.is_null());
    let metrics_str = unsafe { CStr::from_ptr(metrics_ptr) }
        .to_str()
        .expect("utf8 metrics")
        .to_string();
    unsafe { rtci_cr_string_free(metrics_ptr, metrics_str.len()) };
    let metrics_val: serde_json::Value =
        serde_json::from_str(&metrics_str).expect("valid metrics JSON");
    assert_eq!(metrics_val["engine"], "rtci");
    assert_eq!(metrics_val["dtls"]["defaultVersion"], "1.3");
    assert_eq!(metrics_val["dtls"]["postQuantumKeyExchange"], true);

    // 2. Null-safety sanity checks (must never panic).
    assert_eq!(unsafe { rtci_cr_pc_close(ptr::null_mut()) }, RtciCrStatus::ErrNull);
    assert!(!last_error_string().is_empty());

    // 3. Create shared factory + two PeerConnections bound to 127.0.0.1.
    let factory = rtci_cr_factory_create();
    assert!(!factory.is_null(), "factory create failed: {}", last_error_string());

    let offerer_state = PeerShared::new();
    let answerer_state = PeerShared::new();

    let callbacks = RtciCrCallbacks {
        on_ice_candidate: Some(on_ice_candidate),
        on_connection_state: Some(on_connection_state),
        on_ice_connection_state: None,
        on_ice_gathering_state: None,
        on_signaling_state: None,
        on_negotiation_needed: None,
        on_data_channel: Some(on_data_channel),
        on_data_channel_open: Some(on_data_channel_open),
        on_data_channel_close: Some(on_data_channel_close),
        on_data_channel_message: Some(on_data_channel_message),
        on_rtp_packet: None,
    };

    let config = CString::new(r#"{"bindAddresses":["127.0.0.1"],"mdnsSockets":false,"profile":"chrome"}"#)
        .expect("config cstr");

    let offerer = unsafe {
        rtci_cr_pc_create(
            factory,
            config.as_ptr(),
            &callbacks,
            Arc::as_ptr(&offerer_state) as *mut c_void,
        )
    };
    let answerer = unsafe {
        rtci_cr_pc_create(
            factory,
            config.as_ptr(),
            &callbacks,
            Arc::as_ptr(&answerer_state) as *mut c_void,
        )
    };
    assert!(!offerer.is_null(), "offerer create failed: {}", last_error_string());
    assert!(!answerer.is_null(), "answerer create failed: {}", last_error_string());

    // 4. Add a video transceiver (verifies RTP transceiver seam) + create a DataChannel.
    let tx_id = unsafe {
        rtci_cr_pc_add_transceiver(
            offerer,
            RtciCrMediaKind::Video,
            RtciCrTransceiverDirection::SendRecv,
        )
    };
    assert!(tx_id >= 0, "add_transceiver failed: {}", last_error_string());

    let label = CString::new("chromium-bench").expect("label");
    let dc_id = unsafe { rtci_cr_pc_create_data_channel(offerer, label.as_ptr(), true, -1, -1) };
    assert!(dc_id >= 0, "create_data_channel failed: {}", last_error_string());
    let dc_id = dc_id as u32;

    // 5. Offer / Answer JSEP exchange.
    let mut offer_ptr: *mut c_char = ptr::null_mut();
    let mut offer_len: usize = 0;
    assert_eq!(
        unsafe { rtci_cr_pc_create_offer(offerer, false, &mut offer_ptr, &mut offer_len) },
        RtciCrStatus::Ok,
        "create_offer failed: {}",
        last_error_string()
    );
    assert!(!offer_ptr.is_null() && offer_len > 0);
    assert_eq!(
        unsafe { rtci_cr_pc_set_local_description(offerer, RtciCrSdpType::Offer, offer_ptr) },
        RtciCrStatus::Ok,
        "offerer set_local_description failed: {}",
        last_error_string()
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_remote_description(answerer, RtciCrSdpType::Offer, offer_ptr) },
        RtciCrStatus::Ok,
        "answerer set_remote_description failed: {}",
        last_error_string()
    );
    unsafe { rtci_cr_string_free(offer_ptr, offer_len) };

    let mut answer_ptr: *mut c_char = ptr::null_mut();
    let mut answer_len: usize = 0;
    assert_eq!(
        unsafe { rtci_cr_pc_create_answer(answerer, &mut answer_ptr, &mut answer_len) },
        RtciCrStatus::Ok,
        "create_answer failed: {}",
        last_error_string()
    );
    assert!(!answer_ptr.is_null() && answer_len > 0);
    assert_eq!(
        unsafe { rtci_cr_pc_set_local_description(answerer, RtciCrSdpType::Answer, answer_ptr) },
        RtciCrStatus::Ok,
        "answerer set_local_description failed: {}",
        last_error_string()
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_remote_description(offerer, RtciCrSdpType::Answer, answer_ptr) },
        RtciCrStatus::Ok,
        "offerer set_remote_description failed: {}",
        last_error_string()
    );
    unsafe { rtci_cr_string_free(answer_ptr, answer_len) };

    // 6. Pump trickled ICE candidates until DTLS 1.3 connects and DataChannel opens on both peers.
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        drain_and_forward_candidates(&offerer_state, answerer);
        drain_and_forward_candidates(&answerer_state, offerer);

        let offerer_ready = {
            let g = offerer_state.mu.lock().expect("lock");
            g.connection_state == Some(RtciCrConnectionState::Connected)
                && g.open_dcs.contains(&dc_id)
        };
        let answerer_ready = {
            let g = answerer_state.mu.lock().expect("lock");
            g.connection_state == Some(RtciCrConnectionState::Connected) && !g.open_dcs.is_empty()
        };
        if offerer_ready && answerer_ready {
            break;
        }
        assert!(
            Instant::now() < deadline,
            "timed out waiting for DTLS 1.3 connection + DataChannel open"
        );
        std::thread::sleep(Duration::from_millis(10));
    }

    // Verify answerer received DCEP channel announcement with exact label.
    let answerer_dc_id = {
        let g = answerer_state.mu.lock().expect("lock");
        assert!(
            g.announced_dcs.iter().any(|(_, l)| l == "chromium-bench"),
            "expected remote channel label `chromium-bench`, got {:?}",
            g.announced_dcs
        );
        g.open_dcs[0]
    };

    // 7. DataChannel text & binary roundtrip.
    let text_msg = b"hello-from-chromium-rtci-dtls13-pq";
    assert_eq!(
        unsafe { rtci_cr_dc_send(offerer, dc_id, text_msg.as_ptr(), text_msg.len(), false) },
        RtciCrStatus::Ok,
        "text send failed: {}",
        last_error_string()
    );

    let bin_msg: Vec<u8> = (0..4096u32).map(|i| (i % 251) as u8).collect();
    assert_eq!(
        unsafe { rtci_cr_dc_send(offerer, dc_id, bin_msg.as_ptr(), bin_msg.len(), true) },
        RtciCrStatus::Ok,
        "binary send failed: {}",
        last_error_string()
    );

    assert!(
        answerer_state.wait_until(Duration::from_secs(5), |s| s.messages.len() >= 2),
        "answerer did not receive both text and binary messages"
    );
    {
        let g = answerer_state.mu.lock().expect("lock");
        assert_eq!(g.messages[0].data, text_msg);
        assert!(!g.messages[0].is_binary);
        assert_eq!(g.messages[1].data, bin_msg);
        assert!(g.messages[1].is_binary);
    }

    // Echo reply from answerer back to offerer.
    let pong = b"pong-verified";
    assert_eq!(
        unsafe { rtci_cr_dc_send(answerer, answerer_dc_id, pong.as_ptr(), pong.len(), false) },
        RtciCrStatus::Ok
    );
    assert!(
        offerer_state.wait_until(Duration::from_secs(5), |s| !s.messages.is_empty()),
        "offerer did not receive pong"
    );
    {
        let g = offerer_state.mu.lock().expect("lock");
        assert_eq!(g.messages[0].data, pong);
        assert!(!g.messages[0].is_binary);
    }

    // 8. Query W3C stats JSON and verify DTLS 1.3 + Post-Quantum hybrid group!
    let mut stats_ptr: *mut c_char = ptr::null_mut();
    let mut stats_len: usize = 0;
    assert_eq!(
        unsafe { rtci_cr_pc_get_stats_json(offerer, &mut stats_ptr, &mut stats_len) },
        RtciCrStatus::Ok,
        "get_stats_json failed: {}",
        last_error_string()
    );
    assert!(!stats_ptr.is_null() && stats_len > 0);
    let stats_str = unsafe { CStr::from_ptr(stats_ptr) }
        .to_str()
        .expect("utf8 stats")
        .to_string();
    unsafe { rtci_cr_string_free(stats_ptr, stats_len) };

    let stats_map: serde_json::Map<String, serde_json::Value> =
        serde_json::from_str(&stats_str).expect("valid stats JSON object");
    assert!(!stats_map.is_empty(), "stats report should not be empty");

    let transport = stats_map
        .values()
        .find(|v| v.get("type").and_then(|t| t.as_str()) == Some("transport"))
        .expect("transport stats entry present");
    let tls_version = transport
        .get("tlsVersion")
        .and_then(|v| v.as_str())
        .unwrap_or("");
    assert!(
        tls_version.eq_ignore_ascii_case("FEFC") || tls_version.contains("1.3"),
        "expected DTLS 1.3 tlsVersion (FEFC), got `{tls_version}` in {transport}"
    );
    let tls_group = transport
        .get("tlsGroup")
        .and_then(|v| v.as_str())
        .unwrap_or("");
    assert!(
        tls_group.contains("MLKEM"),
        "expected post-quantum MLKEM tlsGroup, got `{tls_group}` in {transport}"
    );

    // 9. Clean teardown & leak-free counter verification.
    assert_eq!(unsafe { rtci_cr_dc_close(offerer, dc_id) }, RtciCrStatus::Ok);
    assert_eq!(unsafe { rtci_cr_pc_close(offerer) }, RtciCrStatus::Ok);
    assert_eq!(unsafe { rtci_cr_pc_close(answerer) }, RtciCrStatus::Ok);
    unsafe {
        rtci_cr_pc_destroy(offerer);
        rtci_cr_pc_destroy(answerer);
        rtci_cr_factory_destroy(factory);
    }

    let post_ptr = rtci_cr_engine_metrics_json();
    let post_str = unsafe { CStr::from_ptr(post_ptr) }
        .to_str()
        .expect("utf8")
        .to_string();
    unsafe { rtci_cr_string_free(post_ptr, post_str.len()) };
    let post_val: serde_json::Value = serde_json::from_str(&post_str).expect("json");
    assert_eq!(post_val["counters"]["peerConnectionsActive"], 0);
    assert_eq!(post_val["counters"]["factoriesActive"], 0);
    assert!(post_val["counters"]["dataChannelBytesSent"].as_u64().unwrap_or(0) >= 4096);
    assert!(post_val["counters"]["dataChannelBytesReceived"].as_u64().unwrap_or(0) >= 4096);
}

//! End-to-end integration test exercising the actual `extern "C"` ABI of
//! `rtci-chromium-bridge` across two `RtciCrPeerConnection` handles over loopback.

use rtci_chromium_bridge::{
    RtciCrCallbacks, RtciCrConnectionState, RtciCrMediaKind, RtciCrPeerConnection, RtciCrSdpType,
    RtciCrStatus, RtciCrTransceiverDirection, rtci_cr_dc_close, rtci_cr_dc_send,
    rtci_cr_engine_metrics_json, rtci_cr_factory_create, rtci_cr_factory_destroy,
    rtci_cr_last_error, rtci_cr_pc_add_ice_candidate, rtci_cr_pc_add_transceiver, rtci_cr_pc_close,
    rtci_cr_pc_create, rtci_cr_pc_create_answer, rtci_cr_pc_create_data_channel,
    rtci_cr_pc_create_offer, rtci_cr_pc_destroy, rtci_cr_pc_get_stats_json, rtci_cr_pc_send_pli,
    rtci_cr_pc_send_remb, rtci_cr_pc_set_local_description, rtci_cr_pc_set_remote_description,
    rtci_cr_pc_set_transceiver_direction, rtci_cr_pc_target_bitrate, rtci_cr_string_free, rtci_cr_version,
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

static TEST_SERIAL: Mutex<()> = Mutex::new(());

#[test]
fn c_abi_end_to_end_dtls13_datachannel_and_stats_loopback() {
    let _guard = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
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
        on_keyframe_request: None,
        on_target_bitrate: None,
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

#[test]
fn c_abi_socket_broker_and_video_rtp_stats_loopback() {
    let _guard = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    use rtci_chromium_bridge::{
        RtciCrInterfaceCallback, RtciCrSocketOps, RtciCrUdpRecvCallback, rtci_cr_pc_create_ex,
        rtci_cr_pc_transceiver_ssrc, rtci_cr_pc_update_decoder_stats,
        rtci_cr_pc_update_encoder_stats, rtci_cr_pc_write_rtp,
    };
    use std::collections::HashMap;
    use std::net::SocketAddr;
    use std::sync::Mutex;

    // In-memory mock P2PSocketManager switch (zero OS sockets).
    struct MockSocket {
        addr: SocketAddr,
        on_recv: RtciCrUdpRecvCallback,
        rust_ctx: usize,
    }
    struct MockBroker {
        next_id: i64,
        next_port: u16,
        sockets: HashMap<i64, MockSocket>,
        by_addr: HashMap<SocketAddr, i64>,
    }

    unsafe extern "C" fn mock_udp_bind(
        broker_ud: *mut c_void,
        local_ip: *const c_char,
        local_port: u16,
        on_recv: RtciCrUdpRecvCallback,
        rust_socket_ctx: *mut c_void,
        out_bound_ip: *mut c_char,
        out_bound_ip_cap: usize,
        out_bound_port: *mut u16,
    ) -> i64 {
        let mu = unsafe { &*(broker_ud as *const Mutex<MockBroker>) };
        let ip_str = unsafe { CStr::from_ptr(local_ip) }.to_str().unwrap_or("127.0.0.1");
        let ip: std::net::IpAddr = ip_str.parse().unwrap_or(std::net::Ipv4Addr::LOCALHOST.into());
        let mut g = mu.lock().unwrap();
        let id = g.next_id;
        g.next_id += 1;
        let port = if local_port == 0 {
            let p = g.next_port;
            g.next_port += 1;
            p
        } else {
            local_port
        };
        let addr = SocketAddr::new(ip, port);
        g.sockets.insert(
            id,
            MockSocket {
                addr,
                on_recv,
                rust_ctx: rust_socket_ctx as usize,
            },
        );
        g.by_addr.insert(addr, id);
        let ip_bytes = addr.ip().to_string();
        let copy_len = ip_bytes.len().min(out_bound_ip_cap.saturating_sub(1));
        unsafe {
            ptr::copy_nonoverlapping(ip_bytes.as_ptr().cast::<c_char>(), out_bound_ip, copy_len);
            *out_bound_ip.add(copy_len) = 0;
            *out_bound_port = port;
        }
        id
    }

    unsafe extern "C" fn mock_udp_send_to(
        broker_ud: *mut c_void,
        socket_id: i64,
        dst_ip: *const c_char,
        dst_port: u16,
        data: *const u8,
        len: usize,
        _traffic_class: u8,
    ) -> i32 {
        let mu = unsafe { &*(broker_ud as *const Mutex<MockBroker>) };
        let dst_ip_str = unsafe { CStr::from_ptr(dst_ip) }.to_str().unwrap_or("127.0.0.1");
        let Ok(ip) = dst_ip_str.parse::<std::net::IpAddr>() else {
            return -1;
        };
        let dst_addr = SocketAddr::new(ip, dst_port);
        let payload = unsafe { std::slice::from_raw_parts(data, len) }.to_vec();
        let delivery = {
            let g = mu.lock().unwrap();
            let Some(src_sock) = g.sockets.get(&socket_id) else {
                return -1;
            };
            let src_addr = src_sock.addr;
            g.by_addr.get(&dst_addr).and_then(|dst_id| {
                g.sockets
                    .get(dst_id)
                    .map(|dst| (src_addr, dst.on_recv, dst.rust_ctx))
            })
        };
        if let Some((src_addr, on_recv, rust_ctx)) = delivery {
            let c_src = CString::new(src_addr.ip().to_string()).unwrap();
            unsafe {
                on_recv(
                    rust_ctx as *mut c_void,
                    c_src.as_ptr(),
                    src_addr.port(),
                    payload.as_ptr(),
                    payload.len(),
                    -1,
                );
            }
        }
        len as i32
    }

    unsafe extern "C" fn mock_udp_close(broker_ud: *mut c_void, socket_id: i64) {
        let mu = unsafe { &*(broker_ud as *const Mutex<MockBroker>) };
        let mut g = mu.lock().unwrap();
        if let Some(s) = g.sockets.remove(&socket_id) {
            g.by_addr.remove(&s.addr);
        }
    }

    unsafe extern "C" fn mock_get_interfaces(
        _broker_ud: *mut c_void,
        on_iface: RtciCrInterfaceCallback,
        rust_ctx: *mut c_void,
    ) -> i32 {
        let name = CString::new("lo0").unwrap();
        let ip = CString::new("127.0.0.1").unwrap();
        unsafe { on_iface(rust_ctx, name.as_ptr(), ip.as_ptr(), 8) };
        1
    }

    let broker = Box::new(Mutex::new(MockBroker {
        next_id: 1,
        next_port: 41000,
        sockets: HashMap::new(),
        by_addr: HashMap::new(),
    }));
    let broker_ptr = (&*broker as *const Mutex<MockBroker>) as *mut c_void;

    let socket_ops = RtciCrSocketOps {
        udp_bind: Some(mock_udp_bind),
        udp_send_to: Some(mock_udp_send_to),
        udp_close: Some(mock_udp_close),
        get_interfaces: Some(mock_get_interfaces),
        resolve_host: None,
    };

    static RTP_RECV_COUNT: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
    static RTP_RECV_SSRC: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
    RTP_RECV_COUNT.store(0, std::sync::atomic::Ordering::SeqCst);
    RTP_RECV_SSRC.store(0, std::sync::atomic::Ordering::SeqCst);

    unsafe extern "C" fn on_rtp_pkt(
        _ud: *mut c_void,
        ssrc: u32,
        _bytes: *const u8,
        len: usize,
    ) {
        if len >= 12 {
            RTP_RECV_SSRC.store(ssrc, std::sync::atomic::Ordering::SeqCst);
            RTP_RECV_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
        }
    }

    let factory = rtci_cr_factory_create();
    assert!(!factory.is_null());

    static KEYFRAME_REQ_COUNT: std::sync::atomic::AtomicUsize =
        std::sync::atomic::AtomicUsize::new(0);
    static KEYFRAME_REQ_SSRC: std::sync::atomic::AtomicU32 =
        std::sync::atomic::AtomicU32::new(0);
    static REMB_BPS_RECEIVED: std::sync::atomic::AtomicU64 =
        std::sync::atomic::AtomicU64::new(0);

    unsafe extern "C" fn on_kf_req(_ud: *mut c_void, _tx_id: u32, ssrc: u32) {
        KEYFRAME_REQ_SSRC.store(ssrc, std::sync::atomic::Ordering::SeqCst);
        KEYFRAME_REQ_COUNT.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    }

    unsafe extern "C" fn on_bitrate(_ud: *mut c_void, _tx_id: u32, _ssrc: u32, bps: u64) {
        REMB_BPS_RECEIVED.store(bps, std::sync::atomic::Ordering::SeqCst);
    }

    let offerer_state = PeerShared::new();
    let answerer_state = PeerShared::new();
    let callbacks = RtciCrCallbacks {
        on_ice_candidate: Some(on_ice_candidate),
        on_connection_state: Some(on_connection_state),
        on_rtp_packet: Some(on_rtp_pkt),
        on_keyframe_request: Some(on_kf_req),
        on_target_bitrate: Some(on_bitrate),
        ..Default::default()
    };

    let config = CString::new(r#"{"profile":"chrome"}"#).unwrap();
    let offerer = unsafe {
        rtci_cr_pc_create_ex(
            factory,
            config.as_ptr(),
            &callbacks,
            Arc::as_ptr(&offerer_state) as *mut c_void,
            &socket_ops,
            broker_ptr,
        )
    };
    let answerer = unsafe {
        rtci_cr_pc_create_ex(
            factory,
            config.as_ptr(),
            &callbacks,
            Arc::as_ptr(&answerer_state) as *mut c_void,
            &socket_ops,
            broker_ptr,
        )
    };
    assert!(!offerer.is_null() && !answerer.is_null());

    let tx_id = unsafe {
        rtci_cr_pc_add_transceiver(
            offerer,
            RtciCrMediaKind::Video,
            RtciCrTransceiverDirection::SendRecv,
        )
    };
    assert!(tx_id >= 0);
    let tx_u32 = tx_id as u32;
    let ssrc = unsafe { rtci_cr_pc_transceiver_ssrc(offerer, tx_u32) };
    assert_ne!(ssrc, 0, "expected non-zero assigned video SSRC");

    // Offer / answer exchange.
    let (mut offer_ptr, mut offer_len) = (ptr::null_mut(), 0usize);
    assert_eq!(
        unsafe { rtci_cr_pc_create_offer(offerer, false, &mut offer_ptr, &mut offer_len) },
        RtciCrStatus::Ok
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_local_description(offerer, RtciCrSdpType::Offer, offer_ptr) },
        RtciCrStatus::Ok
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_remote_description(answerer, RtciCrSdpType::Offer, offer_ptr) },
        RtciCrStatus::Ok
    );
    unsafe { rtci_cr_string_free(offer_ptr, offer_len) };

    let (mut answer_ptr, mut answer_len) = (ptr::null_mut(), 0usize);
    assert_eq!(
        unsafe { rtci_cr_pc_create_answer(answerer, &mut answer_ptr, &mut answer_len) },
        RtciCrStatus::Ok
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_local_description(answerer, RtciCrSdpType::Answer, answer_ptr) },
        RtciCrStatus::Ok
    );
    assert_eq!(
        unsafe { rtci_cr_pc_set_remote_description(offerer, RtciCrSdpType::Answer, answer_ptr) },
        RtciCrStatus::Ok
    );
    unsafe { rtci_cr_string_free(answer_ptr, answer_len) };

    // Pump ICE until connected over our mock P2PSocketManager (zero OS sockets!).
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        drain_and_forward_candidates(&offerer_state, answerer);
        drain_and_forward_candidates(&answerer_state, offerer);
        let o_ok = offerer_state.mu.lock().unwrap().connection_state
            == Some(RtciCrConnectionState::Connected);
        let a_ok = answerer_state.mu.lock().unwrap().connection_state
            == Some(RtciCrConnectionState::Connected);
        if o_ok && a_ok {
            break;
        }
        assert!(Instant::now() < deadline, "mock P2PSocketManager ICE+DTLS timed out");
        std::thread::sleep(Duration::from_millis(10));
    }

    // Send 5 VP8 RTP packets (PT=96, SSRC=0 -> auto-filled by bridge!).
    for seq in 1u16..=5u16 {
        let ts: u32 = u32::from(seq) * 3000;
        let mut pkt = [0u8; 32];
        pkt[0] = 0x80; // V=2
        pkt[1] = 0x80 | 96; // Marker=1, PT=96 (VP8)
        pkt[2..4].copy_from_slice(&seq.to_be_bytes());
        pkt[4..8].copy_from_slice(&ts.to_be_bytes());
        pkt[8..12].copy_from_slice(&0u32.to_be_bytes()); // auto-filled!
        pkt[12] = 0x10; // VP8 S=1 start of partition
        assert_eq!(
            unsafe { rtci_cr_pc_write_rtp(offerer, tx_u32, pkt.as_ptr(), pkt.len()) },
            RtciCrStatus::Ok,
            "write_rtp failed: {}",
            last_error_string()
        );
    }

    // Wait for decrypted RTP packets to arrive on answerer.
    let rtp_deadline = Instant::now() + Duration::from_secs(5);
    while RTP_RECV_COUNT.load(std::sync::atomic::Ordering::SeqCst) < 5 {
        assert!(
            Instant::now() < rtp_deadline,
            "expected 5 inbound RTP packets, got {}",
            RTP_RECV_COUNT.load(std::sync::atomic::Ordering::SeqCst)
        );
        std::thread::sleep(Duration::from_millis(10));
    }
    let rx_ssrc = RTP_RECV_SSRC.load(std::sync::atomic::Ordering::SeqCst);
    assert_eq!(rx_ssrc, ssrc);

    // Phase 5: verify RTCP PLI -> on_keyframe_request, RTCP REMB send, GCC target bitrate
    // query, and transceiver direction updates!
    assert_eq!(
        unsafe { rtci_cr_pc_send_pli(answerer, rx_ssrc) },
        RtciCrStatus::Ok,
        "send_pli failed: {}",
        last_error_string()
    );
    let pli_deadline = Instant::now() + Duration::from_secs(5);
    while KEYFRAME_REQ_COUNT.load(std::sync::atomic::Ordering::SeqCst) == 0 {
        assert!(
            Instant::now() < pli_deadline,
            "timed out waiting for PLI -> on_keyframe_request on offerer"
        );
        std::thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(KEYFRAME_REQ_SSRC.load(std::sync::atomic::Ordering::SeqCst), ssrc);

    assert_eq!(
        unsafe { rtci_cr_pc_send_remb(answerer, rx_ssrc, 1_500_000) },
        RtciCrStatus::Ok,
        "send_remb failed: {}",
        last_error_string()
    );
    let gcc_bps = unsafe { rtci_cr_pc_target_bitrate(offerer, tx_u32) };
    let _remb_seen = REMB_BPS_RECEIVED.load(std::sync::atomic::Ordering::SeqCst);
    eprintln!("Phase 5 loopback: PLI keyframe_req=1 (ssrc={ssrc}), gcc_bps={gcc_bps}");

    assert_eq!(
        unsafe {
            rtci_cr_pc_set_transceiver_direction(
                offerer,
                tx_u32,
                RtciCrTransceiverDirection::SendOnly,
            )
        },
        RtciCrStatus::Ok
    );

    // Feed encoder/decoder stats and verify W3C getStats() exposes them!
    assert_eq!(
        unsafe { rtci_cr_pc_update_encoder_stats(offerer, ssrc, 5, 1, 320, 180, 30.0, 0.015) },
        RtciCrStatus::Ok
    );
    assert_eq!(
        unsafe { rtci_cr_pc_update_decoder_stats(answerer, rx_ssrc, 5, 5, 1, 320, 180, 30.0, 0.01) },
        RtciCrStatus::Ok
    );

    let (mut sp1, mut sl1) = (ptr::null_mut(), 0usize);
    assert_eq!(unsafe { rtci_cr_pc_get_stats_json(offerer, &mut sp1, &mut sl1) }, RtciCrStatus::Ok);
    let s1_str = unsafe { CStr::from_ptr(sp1) }.to_str().unwrap().to_string();
    unsafe { rtci_cr_string_free(sp1, sl1) };
    let s1_map: serde_json::Map<String, serde_json::Value> = serde_json::from_str(&s1_str).unwrap();
    let outbound = s1_map
        .values()
        .find(|v| v.get("type").and_then(|t| t.as_str()) == Some("outbound-rtp"))
        .expect("outbound-rtp stats present");
    assert_eq!(outbound.get("framesEncoded").and_then(|v| v.as_u64()), Some(5));

    let (mut sp2, mut sl2) = (ptr::null_mut(), 0usize);
    assert_eq!(unsafe { rtci_cr_pc_get_stats_json(answerer, &mut sp2, &mut sl2) }, RtciCrStatus::Ok);
    let s2_str = unsafe { CStr::from_ptr(sp2) }.to_str().unwrap().to_string();
    unsafe { rtci_cr_string_free(sp2, sl2) };
    let s2_map: serde_json::Map<String, serde_json::Value> = serde_json::from_str(&s2_str).unwrap();
    let inbound = s2_map
        .values()
        .find(|v| v.get("type").and_then(|t| t.as_str()) == Some("inbound-rtp"))
        .expect("inbound-rtp stats present");
    assert_eq!(inbound.get("framesDecoded").and_then(|v| v.as_u64()), Some(5));

    unsafe {
        rtci_cr_pc_close(offerer);
        rtci_cr_pc_close(answerer);
        rtci_cr_pc_destroy(offerer);
        rtci_cr_pc_destroy(answerer);
        rtci_cr_factory_destroy(factory);
    }
    drop(broker);
}

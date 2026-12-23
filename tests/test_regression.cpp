
// Serving Observatory — regression tests: source registration authority, the
// coordinator epoch, and idle source connections.
// Copyright 2026 Summon Software Labs. Apache-2.0.

#include "framework.hpp"

#include "servingobs/core/identity.hpp"
#include "servingobs/core/binary_codec.hpp"
#include "servingobs/replay/compare.hpp"
#include "servingobs/replay/counterfactual.hpp"
#include "servingobs/replay/replay.hpp"
#include "servingobs/store/persistence.hpp"
#include "servingobs/trace/analysis.hpp"
#include "servingobs/model/observation.hpp"
#include "servingobs/model/source_authority.hpp"
#include "servingobs/store/coordinator.hpp"
#include "servingobs/store/source.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <thread>

using namespace servingobs;

namespace {

Observation authority_obs(const SourceId& s, const WorkerId& w, const WorkerBootId& b, u64 gen,
                          CoordinatorEpoch epoch, SeqNum seq) {
    Observation o;
    o.type = ObsType::REQUEST;
    o.source = s; o.worker = w; o.boot = b;
    o.src_gen = gen; o.obs_gen = gen; o.epoch = epoch;
    o.clock_domain = "test_mono";
    o.seq = seq;
    o.provenance = Provenance::MEASURED;
    o.id = derive_observation_id(s.raw(), w.raw(), b.raw(), seq, o.type);
    return o;
}

HelloPayload hello(const SourceId& s, const WorkerId& w, const WorkerBootId& b, u64 gen, CoordinatorEpoch epoch) {
    HelloPayload h;
    h.source = s; h.worker = w; h.boot = b;
    h.src_gen = gen; h.obs_gen = gen; h.epoch = epoch;
    h.clock_domain = "test_mono";
    return h;
}

} // namespace

TEST(regression_stale_registration_does_not_replace_current_boot) {
    SourceRegistry reg;
    const SourceId s(Id128::from_u64(41));
    const WorkerId w(Id128::from_u64(42));
    const WorkerBootId b1(Id128::make(1, 1)), b2(Id128::make(2, 2)), b3(Id128::make(3, 3));
    CHECK(reg.register_source(authority_obs(s, w, b1, 1, 1, 0), 1).ok());
    // The restart: a fresh boot with strictly higher generations.
    CHECK(reg.register_source(authority_obs(s, w, b2, 2, 1, 0), 1).ok());
    // A replay of the old boot's registration does not take authority back.
    CHECK(!reg.register_source(authority_obs(s, w, b1, 1, 1, 0), 1).ok());
    // Nor does another boot without higher generations.
    CHECK(!reg.register_source(authority_obs(s, w, b3, 2, 1, 0), 1).ok());
    CHECK(reg.get(s, w).boot == b2);
    string reason;
    CHECK(reg.validate(authority_obs(s, w, b2, 2, 1, 1), reason) == AuthorityDecision::ACCEPTED);
    CHECK(reg.validate(authority_obs(s, w, b1, 1, 1, 2), reason) != AuthorityDecision::ACCEPTED);
}

TEST(regression_coordinator_epoch_is_enforced) {
    Coordinator coord;
    coord.set_epoch(5);
    const SourceId s(Id128::from_u64(51));
    const WorkerId w(Id128::from_u64(52));
    const WorkerBootId b(Id128::make(5, 5));
    // A registration carrying an older coordinator epoch is stale.
    CHECK(!coord.register_hello(hello(s, w, b, 1, 1)).ok());
    CHECK(coord.register_hello(hello(s, w, b, 1, 5)).ok());
    CHECK(coord.ingest(authority_obs(s, w, b, 1, 5, 1)).accepted);
    // Once the coordinator moves to a new epoch, an observation from the old one
    // no longer changes current state.
    coord.set_epoch(6);
    CHECK(!coord.ingest(authority_obs(s, w, b, 1, 5, 2)).accepted);
    CHECK_EQ(coord.accepted_count(), 1u);
}

TEST(regression_idle_source_keeps_its_connection) {
    Coordinator coord;
    coord.set_epoch(1);
    // Accepted connections inherit the listener's 100 ms receive timeout.
    CoordinatorServer server(coord, "127.0.0.1", 0, 100);
    CHECK(server.start());
    SourceConfig cfg;
    cfg.source = SourceId(Id128::from_u64(61));
    cfg.worker = WorkerId(Id128::from_u64(62));
    cfg.boot = WorkerBootId(Id128::make(6, 6));
    Source src(cfg);
    CHECK(src.connect("127.0.0.1", server.port()));
    CHECK(src.send_hello());
    // Stay idle across several of the server's receive timeouts.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto ack = src.send_observation(src.make_observation(ObsType::REQUEST));
    CHECK(ack.ok() && ack.value().payload.accepted);
    src.disconnect();
    server.stop();
    CHECK_EQ(coord.accepted_count(), 1u);
}

// ------------------------------------------------------------------ connections
namespace {

SourceConfig config(u64 id) {
    SourceConfig cfg;
    cfg.source = SourceId(Id128::from_u64(id));
    cfg.worker = WorkerId(Id128::from_u64(id + 1));
    cfg.boot = WorkerBootId(Id128::make(id, 7));
    return cfg;
}

Observation next(Source& src, ObsType type = ObsType::REQUEST) {
    Observation o = src.make_observation(type);
    src.next_seq();
    return o;
}

} // namespace

TEST(regression_server_stops_with_a_busy_source) {
    Coordinator coord;
    CoordinatorServer server(coord, "127.0.0.1", 0, 2000);
    CHECK(server.start());
    Source src(config(100));
    CHECK(src.connect("127.0.0.1", server.port()) && src.send_hello());
    std::thread sender([&] { while (src.send_observation(next(src)).ok()) {} });
    while (coord.accepted_total() < 20) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    server.stop();
    const u32 at_stop = coord.accepted_total();
    sender.join();
    CHECK_EQ(coord.accepted_total(), at_stop);
}

TEST(regression_port_has_one_listener) {
    auto first = TcpListener::bind("127.0.0.1", 0);
    CHECK(first.ok());
    CHECK(!TcpListener::bind("127.0.0.1", first.value().port()).ok());
}

TEST(regression_malformed_payload_ends_the_connection) {
    Coordinator coord;
    CoordinatorServer server(coord, "127.0.0.1", 0, 300);
    CHECK(server.start());
    for (MsgType type : { MsgType::HELLO, MsgType::OBS }) {
        auto s = TcpStream::connect("127.0.0.1", server.port(), 1500);
        CHECK(s.ok());
        CHECK(s.value().send_all(Frame::encode(type, make_bytes("junk", 4))).ok());
        CHECK(!s.value().recv_frame().ok());  // closed, not silent
    }
    server.stop();
}

TEST(regression_refused_registration_is_not_reported_accepted) {
    Coordinator coord;
    coord.set_epoch(5);
    CoordinatorServer server(coord, "127.0.0.1", 0, 300);
    CHECK(server.start());
    auto s = TcpStream::connect("127.0.0.1", server.port(), 3000);
    CHECK(s.ok());
    const HelloPayload h = hello(SourceId(Id128::from_u64(1)), WorkerId(Id128::from_u64(2)), WorkerBootId(Id128::from_u64(3)), 1, 1);
    CHECK(s.value().send_all(Frame::encode(MsgType::HELLO, encode_hello(h))).ok());
    auto fr = s.value().recv_frame();
    CHECK(fr.ok() && fr.value());
    auto ack = decode_obs_ack(Frame::decode(*fr.value()).value().payload);
    CHECK(ack.ok() && !ack.value().accepted);
    CHECK_EQ(int(ack.value().decision), int(AuthorityDecision::STALE_EPOCH));
    server.stop();
}

TEST(regression_late_ack_is_not_the_next_one) {
    auto l = TcpListener::bind("127.0.0.1", 0);
    CHECK(l.ok());
    std::thread coordinator([&] {
        auto c = l.value().accept();
        if (!c.ok() || !c.value().recv_frame().ok()) return;
        c.value().send_all(Frame::encode(MsgType::HELLO_ACK, encode_obs_ack(true, 0, 0, "")));
        if (!c.value().recv_frame().ok()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(700));  // later than the source waits
        c.value().send_all(Frame::encode(MsgType::OBS_ACK, encode_obs_ack(true, 0, 1, "of the first")));
        c.value().recv_frame();
    });
    Source src(config(110));
    CHECK(src.connect("127.0.0.1", l.value().port(), 300) && src.send_hello());
    CHECK(!src.send_observation(next(src)).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(!src.send_observation(next(src)).ok());
    src.disconnect();
    coordinator.join();
}

TEST(regression_fired_observations_keep_their_acks) {
    Coordinator coord;
    CoordinatorServer server(coord, "127.0.0.1", 0, 500);
    CHECK(server.start());
    Source src(config(120));
    CHECK(src.connect("127.0.0.1", server.port()) && src.send_hello());
    const Observation first = next(src);
    CHECK(src.send_observation_fire(first));
    for (int i = 0; i < 1000; ++i) CHECK(src.send_observation_fire(next(src)));
    auto ack = src.send_observation(first);  // a duplicate
    CHECK(ack.ok() && !ack.value().payload.accepted);
    src.disconnect();
    server.stop();
    CHECK_EQ(coord.accepted_total(), 1001u);
}

TEST(regression_restarted_boot_is_unique_and_unregistered) {
    Coordinator coord;
    CoordinatorServer server(coord, "127.0.0.1", 0, 300);
    CHECK(server.start());
    Source a(config(130)), b(config(140));
    CHECK(a.connect("127.0.0.1", server.port()) && a.send_hello());
    const WorkerBootId boot = a.restart_boot();
    CHECK(boot != b.restart_boot());
    CHECK(!a.registered());
    CHECK(!a.send_observation(next(a)).ok());
    CHECK(a.send_hello());
    auto ack = a.send_observation(next(a));
    CHECK(ack.ok() && ack.value().payload.accepted);
    a.disconnect();
    server.stop();
}

// ------------------------------------------------------------------ authority
TEST(regression_epoch_ahead_of_the_coordinator) {
    Coordinator coord;
    coord.set_epoch(5);
    const SourceId s(Id128::from_u64(1)); const WorkerId w(Id128::from_u64(2)); const WorkerBootId b(Id128::from_u64(3));
    CHECK(!coord.register_hello(hello(s, w, b, 1, 9)).ok());
    CHECK(coord.register_hello(hello(s, w, b, 1, 5)).ok());
    CHECK(!coord.ingest(authority_obs(s, w, b, 1, 9, 1)).accepted);
    CHECK(coord.ingest(authority_obs(s, w, b, 1, 5, 1)).accepted);
    coord.set_epoch(3);
    CHECK_EQ(coord.epoch(), 5u);
}

TEST(regression_sequence_zero_is_refused) {
    Coordinator coord;
    const SourceId s(Id128::from_u64(1)); const WorkerId w(Id128::from_u64(2)); const WorkerBootId b(Id128::from_u64(3));
    CHECK(coord.register_hello(hello(s, w, b, 1, 1)).ok());
    CHECK(!coord.ingest(authority_obs(s, w, b, 1, 1, 0)).accepted);
}

TEST(regression_sources_do_not_share_an_authority) {
    SourceRegistry reg;
    // Two sources whose combined 64-bit keys are equal.
    const SourceId s1(Id128(0, 1)), s2(Id128(0x9e3779b97f4a7c15ULL, 0));
    const WorkerId w(Id128::from_u64(2));
    const WorkerBootId b1(Id128::from_u64(3)), b2(Id128::from_u64(4));
    CHECK(reg.register_source(authority_obs(s1, w, b1, 1, 1, 0), 1).ok());
    CHECK(reg.register_source(authority_obs(s2, w, b2, 1, 1, 0), 1).ok());
    CHECK_EQ(reg.count(), 2u);
    CHECK(reg.get(s1, w).boot == b1 && reg.get(s2, w).boot == b2);
    string reason;
    CHECK(reg.validate(authority_obs(s1, w, b1, 1, 1, 1), reason) == AuthorityDecision::ACCEPTED);
    CHECK(reg.validate(authority_obs(s2, w, b2, 1, 1, 1), reason) == AuthorityDecision::ACCEPTED);
}

TEST(regression_null_identities_are_refused) {
    Coordinator coord;
    const SourceId s(Id128::from_u64(1)); const WorkerId w(Id128::from_u64(2)); const WorkerBootId b(Id128::from_u64(3));
    CHECK(!coord.register_hello(hello(SourceId(), w, b, 1, 1)).ok());
    CHECK(!coord.register_hello(hello(s, w, WorkerBootId(), 1, 1)).ok());
    CHECK(coord.register_hello(hello(s, w, b, 1, 1)).ok());
    Observation o = authority_obs(s, w, b, 1, 1, 1);
    o.id = ObservationId();
    CHECK(!coord.ingest(o).accepted);
}

// ------------------------------------------------------------------ codec and archive
namespace {

const SourceId kS(Id128::from_u64(1));
const WorkerId kW(Id128::from_u64(2));
const WorkerBootId kB(Id128::from_u64(3));

// The archive layout, so a test can write what the coordinator would not.
void write_archive(const string& path, const std::vector<SourceAuthority>& registry, const std::vector<Observation>& accepted,
                   u16 version, bool true_digests) {
    BinaryWriter body;
    body.write_u32(kArchiveMagic); body.write_u16(version); body.write_u8(0); body.write_u64(1); body.write_u64(0);
    body.write_count(registry.size());
    for (const auto& a : registry) write_authority(body, a);
    body.write_count(accepted.size());
    for (const auto& o : accepted) body.write_bytes(encode_observation_payload(o));
    body.write_count(0);
    const ReplayResult rp = replay(accepted);
    bytes digests;
    auto put = [&](const Digest& d) { for (u8 x : d) digests.push_back(static_cast<servingobs::byte>(x)); };
    put(rp.evidence_digest);
    put(true_digests ? rp.trace_digest : Digest{});
    put(true_digests ? rp.explanation_digest : Digest{});
    put(true_digests ? rp.aggregate_digest : Digest{});
    body.write_bytes(digests);
    BinaryWriter file;
    file.write_bytes(body.data());
    const Digest sum = Sha256::hash(body.data());
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(file.data().data()), static_cast<std::streamsize>(file.size()));
    f.write(reinterpret_cast<const char*>(sum.data()), 32);
}

std::vector<SourceAuthority> registry_of(SeqNum last_seq) {
    SourceAuthority a;
    a.source = kS; a.worker = kW; a.boot = kB; a.epoch = 1; a.src_gen = 1; a.obs_gen = 1; a.last_seq = last_seq; a.registered = true;
    return { a };
}

Observation with_time(ObsType type, SeqNum seq, u64 obs_ts, u64 recv_ts = 0) {
    Observation o = authority_obs(kS, kW, kB, 1, 1, seq);
    o.type = type;
    o.id = derive_observation_id(kS.raw(), kW.raw(), kB.raw(), seq, type);
    if (obs_ts) { o.has_obs_ts = true; o.obs_ts = obs_ts; }
    if (recv_ts) { o.has_recv_ts = true; o.recv_ts = recv_ts; }
    o.set_id(FieldKeys::RequestId, Id128::from_u64(77));
    return o;
}
RequestTrace trace_of(const std::vector<Observation>& obs) { return reconstruct_trace(obs, RequestId(Id128::from_u64(77))); }

} // namespace

TEST(regression_what_is_ingested_can_be_loaded) {
    Coordinator coord;
    CHECK(coord.register_hello(hello(kS, kW, kB, 1, 1)).ok());
    CHECK(coord.ingest(with_time(ObsType::REQUEST, 1, 10)).accepted);
    Observation nan = with_time(ObsType::PREFILL_END, 2, 20);
    nan.set_f64(FieldKeys::GpuMs, std::numeric_limits<double>::quiet_NaN());
    CHECK(!coord.ingest(nan).accepted);
    const string path = "out/reg_loadable.sobs";
    CHECK(save_archive(coord, path).ok());
    auto a = load_archive(path);
    CHECK(a.ok() && a.value().accepted.size() == 1);
}

TEST(regression_codec_refuses_invalid_values) {
    // Codec layout up to the field count, with one value changed at a time.
    auto encoded = [](u8 pres, u64 ts, u8 health, float confidence, u8 provenance, const std::function<void(BinaryWriter&)>& fields) {
        BinaryWriter w;
        w.write_id(Id128::from_u64(9)); w.write_u16(1);
        w.write_id(kS.raw()); w.write_id(kW.raw()); w.write_id(kB.raw());
        for (int i = 0; i < 4; ++i) w.write_u64(1);
        w.write_str("t");
        w.write_u8(pres);
        w.write_u64(ts); w.write_u8(health); w.write_f32(confidence); w.write_u8(provenance);
        fields(w);
        return w.data();
    };
    auto none = [](BinaryWriter& w) { w.write_count(0); };
    auto two = [](const char* a, const char* b, u8 flag) {
        return [=](BinaryWriter& w) { w.write_count(2); for (const char* k : { a, b }) { w.write_str(k); w.write_u8(1); w.write_u8(flag); } };
    };
    const u8 p = 1u | 4u | 8u;  // source time, health, confidence
    CHECK(read_observation_payload(encoded(p, 5, 1, 0.5f, 1, none)).ok());
    CHECK(read_observation_payload(encoded(p, 5, 1, 0.5f, 1, two("a", "b", 1))).ok());
    CHECK(!read_observation_payload(encoded(p | 16u, 5, 1, 0.5f, 1, none)).ok());
    CHECK(!read_observation_payload(encoded(p, 0, 1, 0.5f, 1, none)).ok());
    CHECK(!read_observation_payload(encoded(p, 5, 99, 0.5f, 1, none)).ok());
    CHECK(!read_observation_payload(encoded(p, 5, 1, std::numeric_limits<float>::infinity(), 1, none)).ok());
    CHECK(!read_observation_payload(encoded(p, 5, 1, 0.5f, 99, none)).ok());
    CHECK(!read_observation_payload(encoded(p, 5, 1, 0.5f, 1, two("a", "a", 1))).ok());
    CHECK(!read_observation_payload(encoded(p, 5, 1, 0.5f, 1, two("a", "b", 7))).ok());
}

TEST(regression_archive_with_impossible_orderings) {
    const string path = "out/reg_orderings.sobs";
    const Observation a = with_time(ObsType::REQUEST, 1, 10), b = with_time(ObsType::ADMISSION, 1, 20), c = with_time(ObsType::ADMISSION, 2, 20);
    write_archive(path, registry_of(2), { a, c }, kArchiveVersion, true);
    CHECK(load_archive(path).ok());
    write_archive(path, registry_of(2), { a, b }, kArchiveVersion, true);  // one sequence, two observations
    CHECK(!load_archive(path).ok());
    write_archive(path, registry_of(1), { a, c }, kArchiveVersion, true);  // beyond the last accepted sequence
    CHECK(!load_archive(path).ok());
    write_archive(path, {}, { a, c }, kArchiveVersion, true);              // nobody registered
    CHECK(!load_archive(path).ok());
    auto ahead = registry_of(2);
    ahead[0].src_gen = 0;
    write_archive(path, ahead, { a, c }, kArchiveVersion, true);
    CHECK(!load_archive(path).ok());
}

TEST(regression_version_1_archives_still_load) {
    const string path = "out/reg_version1.sobs";
    const Observation a = with_time(ObsType::REQUEST, 1, 10);
    write_archive(path, registry_of(1), { a }, 1, false);  // digests of the earlier rules
    auto v1 = load_archive(path);
    CHECK(v1.ok() && v1.value().replay_match && v1.value().accepted.size() == 1);
    write_archive(path, registry_of(1), { a }, 2, false);
    CHECK(!load_archive(path).ok());
}

TEST(regression_archive_is_replaced_whole) {
    Coordinator coord;
    CHECK(coord.register_hello(hello(kS, kW, kB, 1, 1)).ok());
    for (u64 i = 1; i <= 300; ++i) CHECK(coord.ingest(with_time(ObsType::REQUEST, i, i)).accepted);
    const string path = "out/reg_atomic.sobs";
    CHECK(save_archive(coord, path).ok());
    // Every save writes the same bytes, so any other size is a part of a file.
    const auto whole = std::filesystem::file_size(path);
    std::atomic<bool> stop{false};
    int broken = 0, reads = 0;
    std::thread reader([&] {
        while (!stop) {
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            if (!ec && size != whole) ++broken;
            ++reads;
        }
    });
    int failed = 0;
    for (int i = 0; i < 40; ++i) if (!save_archive(coord, path).ok()) ++failed;
    stop = true;
    reader.join();
    CHECK(reads > 0);
    CHECK_EQ(broken, 0);
    CHECK_EQ(failed, 0);
    int left = 0;
    for (const auto& e : std::filesystem::directory_iterator("out"))
        if (e.path().filename().string().rfind("reg_atomic.sobs.", 0) == 0) ++left;
    CHECK_EQ(left, 0);
}

// ------------------------------------------------------------------ reconstruction
TEST(regression_first_token_is_the_first) {
    const RequestTrace t = trace_of({
        with_time(ObsType::REQUEST, 1, 1000), with_time(ObsType::PREFILL_START, 2, 2000), with_time(ObsType::PREFILL_END, 3, 3000),
        with_time(ObsType::DECODE_STEP_START, 4, 3100), with_time(ObsType::DECODE_STEP_END, 5, 3500),
        with_time(ObsType::DECODE_STEP_START, 6, 3600), with_time(ObsType::DECODE_STEP_END, 7, 9000),
        with_time(ObsType::COMPLETION, 8, 9100) });
    CHECK_EQ(attribute_resources(t).first_token_latency, 500u);
    CHECK_EQ(attribute_resources(t).decode_time, 5900u);
}

TEST(regression_one_clock_domain_per_trace) {
    // One observation also has a receive time from another clock.
    const RequestTrace t = trace_of({ with_time(ObsType::REQUEST, 1, 1000, 5000000), with_time(ObsType::QUEUE_ENTER, 2, 1100),
                                      with_time(ObsType::QUEUE_LEAVE, 3, 1400), with_time(ObsType::COMPLETION, 4, 2000) });
    CHECK_EQ(attribute_resources(t).total_latency, 1000u);
    CHECK_EQ(attribute_resources(t).queue_time, 300u);
}

TEST(regression_missing_metrics_stay_missing) {
    Observation est = with_time(ObsType::PREFILL_END, 2, 20);
    est.provenance = Provenance::ESTIMATED;
    est.set_u64(FieldKeys::BytesD2H, 0);
    const ResourceAttribution a = attribute_resources(trace_of({ with_time(ObsType::REQUEST, 1, 10), est }));
    CHECK(!a.has("bytes_h2d"));
    CHECK(a.prov("bytes_h2d") == Provenance::UNKNOWN);
    CHECK(a.has("bytes_d2h"));
    CHECK(a.prov("bytes_d2h") == Provenance::ESTIMATED);
}

TEST(regression_two_workers_are_no_restart) {
    Observation other = with_time(ObsType::COMPLETION, 1, 50);
    other.worker = WorkerId(Id128::from_u64(20)); other.boot = WorkerBootId(Id128::from_u64(30));
    const RequestTrace t = trace_of({ with_time(ObsType::REQUEST, 1, 10), other });
    for (const auto& s : explain_request(t).statements) CHECK(s.claim.find("restart") == string::npos);
    CHECK(!compare_traces(t, t).worker_restart_a);
    other.worker = kW;
    CHECK(compare_traces(trace_of({ with_time(ObsType::REQUEST, 1, 10), other }), t).worker_restart_a);
}

TEST(regression_no_latency_is_not_a_fast_request) {
    std::vector<RequestTrace> traces{ trace_of({ with_time(ObsType::REQUEST, 1, 0) }) };
    for (u64 i = 0; i < 3; ++i) traces.push_back(trace_of({ with_time(ObsType::REQUEST, 1, 1000), with_time(ObsType::COMPLETION, 2, 1500) }));
    const auto tails = explain_tail(traces, 10.0);
    CHECK_EQ(tails.size(), 3u);
    CHECK(!tails.empty() && tails[0].metrics.count == 3 && tails[0].metrics.min_ns == 500);
    const auto groups = correlate_by(traces, [](const RequestTrace&) { return string("all"); });
    CHECK_NEAR(groups[0].mean_latency_ns, 500.0, 0.01);
}

TEST(regression_comparison_reports_amounts) {
    Observation hit = with_time(ObsType::KV_HIT, 2, 20), spec = with_time(ObsType::SPECULATION_VERIFY, 3, 30);
    hit.set_u64(FieldKeys::Count, 8);
    spec.set_u64(FieldKeys::AcceptedTokens, 5);
    const RequestTrace t = trace_of({ with_time(ObsType::REQUEST, 1, 10), hit, spec });
    const TraceComparison c = compare_traces(t, t);
    CHECK_EQ(c.kv_hits_a, 8u);
    CHECK_EQ(c.spec_accepted_a, 5u);
}

TEST(regression_retry_without_a_duration_is_not_removed) {
    const RequestTrace t = trace_of({ with_time(ObsType::REQUEST, 1, 10), with_time(ObsType::RETRY, 2, 20), with_time(ObsType::COMPLETION, 3, 30) });
    const auto cf = counterfactual(t, CounterfactualRule::REMOVE_RETRY);
    CHECK(!cf.derived_differences.empty() && cf.derived_differences[0].find("removed") == string::npos);
}

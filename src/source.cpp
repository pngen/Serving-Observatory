
// Serving Observatory — source/worker mode engine.
// Copyright 2026 Summon Software Labs. Apache-2.0.

#include "servingobs/store/source.hpp"

#include <string>

namespace servingobs {

Source::Source(SourceConfig cfg) : cfg_(std::move(cfg)) {}

bool Source::connect(const string& host, u16 port, int timeout_ms) {
    auto s = TcpStream::connect(host, port, timeout_ms);
    if (!s.ok()) return false;
    stream_ = std::move(s.value());
    registered_ = false;
    unread_acks_ = 0;
    session_ = SessionStatus::SOBS_CONNECTED;
    return true;
}

bool Source::send_hello() {
    HelloPayload h;
    h.source = cfg_.source;
    h.worker = cfg_.worker;
    h.boot = cfg_.boot;
    h.src_gen = cfg_.src_gen;
    h.obs_gen = cfg_.obs_gen;
    h.epoch = cfg_.epoch;
    h.clock_domain = cfg_.clock_domain;
    h.role = cfg_.role;
    auto frame = Frame::encode(MsgType::HELLO, encode_hello(h));
    auto send = stream_.send_all(frame);
    if (!send.ok()) return false;
    // Wait for the ack.
    auto fr = stream_.recv_frame();
    if (!fr.ok() || !fr.value()) return false;
    auto decoded = Frame::decode(fr.value().value());
    if (!decoded.ok() || decoded.value().type != MsgType::HELLO_ACK) return false;
    auto ack = decode_obs_ack(decoded.value().payload);
    if (!ack.ok()) return false;
    if (!ack.value().accepted) return false;
    registered_ = true;
    session_ = SessionStatus::SOBS_REGISTERED;
    return true;
}

Result<SourceAck> Source::send_observation(const Observation& o) {
    SourceAck a;
    if (session_ != SessionStatus::SOBS_REGISTERED) { a.ok = false; return Result<SourceAck>::Err("not registered"); }
    bytes buf = encode_observation_payload(o);
    auto frame = Frame::encode(MsgType::OBS, buf);
    auto send = stream_.send_all(frame);
    if (!send.ok()) { drop(); return Result<SourceAck>::Err("send failed: " + send.error()); }
    // The acks of fired observations come first.
    ++unread_acks_;
    Result<ObsAckPayload> ar = recv_ack();
    while (ar.ok() && unread_acks_ > 0) ar = recv_ack();
    if (!ar.ok()) return Result<SourceAck>::Err("ack recv failed: " + ar.error());
    a.ok = true;
    a.payload = ar.value();
    return Result<SourceAck>::Ok(std::move(a));
}

bool Source::send_observation_fire(const Observation& o) {
    if (session_ != SessionStatus::SOBS_REGISTERED) return false;
    bytes buf = encode_observation_payload(o);
    auto frame = Frame::encode(MsgType::OBS, buf);
    // Read acks before they fill the connection: the coordinator would stop
    // reading, and both sides would wait for each other.
    while (unread_acks_ >= 256) if (!recv_ack().ok()) return false;
    if (!stream_.send_all(frame).ok()) { drop(); return false; }
    ++unread_acks_;
    return true;
}

Result<ObsAckPayload> Source::recv_ack() {
    auto fr = stream_.recv_frame();
    // Without this ack every later one would be taken for that of another
    // observation, so the connection ends here.
    if (!fr.ok() || !fr.value()) { drop(); return Result<ObsAckPayload>::Err("no ack frame"); }
    auto decoded = Frame::decode(fr.value().value());
    if (!decoded.ok() || decoded.value().type != MsgType::OBS_ACK) { drop(); return Result<ObsAckPayload>::Err("ack decode failed"); }
    if (unread_acks_ > 0) --unread_acks_;
    return decode_obs_ack(decoded.value().payload);
}

void Source::drop() {
    stream_.close();
    registered_ = false;
    unread_acks_ = 0;
    session_ = SessionStatus::SOBS_DISCONNECTED;
}

void Source::disconnect() {
    auto frame = Frame::encode(MsgType::BYE, {});
    stream_.send_all(frame);
    stream_.shutdown_send();
    drop();
}

WorkerBootId Source::restart_boot() {
    // Deterministic fresh boot, so the proof and tests are reproducible: derived
    // from the source, the boot it replaces and that boot's generation, so no
    // other source or restart gets the same one.
    BinaryWriter w;
    w.write_id(cfg_.source.raw());
    w.write_id(cfg_.worker.raw());
    w.write_id(cfg_.boot.raw());
    w.write_u64(cfg_.src_gen);
    w.write_u64(serial_);
    WorkerBootId nb = WorkerBootId::derive(0x424F4F54, w.data().data(), w.size());
    cfg_.boot = nb;
    cfg_.src_gen += 1;
    cfg_.obs_gen += 1;
    cfg_.epoch += 0;
    serial_ += 1;
    // The new boot has no authority until it says hello.
    registered_ = false;
    if (session_ == SessionStatus::SOBS_REGISTERED) session_ = SessionStatus::SOBS_CONNECTED;
    return nb;
}

Observation Source::make_observation(ObsType type) const {
    Observation o;
    o.type = type;
    o.source = cfg_.source;
    o.worker = cfg_.worker;
    o.boot = cfg_.boot;
    o.src_gen = cfg_.src_gen;
    o.obs_gen = cfg_.obs_gen;
    o.epoch = cfg_.epoch;
    o.seq = seq_ + 1;
    o.clock_domain = cfg_.clock_domain;
    o.provenance = Provenance::MEASURED;
    o.id = derive_observation_id(o.source.raw(), o.worker.raw(), o.boot.raw(), o.seq, type);
    return o;
}

Observation Source::make_observation(ObsType type, RequestId req, TimestampNs obs_ts) const {
    Observation o = make_observation(type);
    if (!req.is_null()) o.set_id(FieldKeys::RequestId, req.raw());
    if (obs_ts != 0) { o.has_obs_ts = true; o.obs_ts = obs_ts; }
    return o;
}

} // namespace servingobs

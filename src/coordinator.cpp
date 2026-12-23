
// Serving Observatory — coordinator: real-time ingestion + server.
// Copyright 2026 Summon Software Labs. Apache-2.0.

#include "servingobs/store/coordinator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace servingobs {

// ------------------------------------------------------------------ coordinator
void Coordinator::set_epoch(CoordinatorEpoch e) {
    std::lock_guard<std::mutex> lk(mu_);
    if (e > epoch_) epoch_ = e;  // an epoch never comes back
}

Result<SourceAuthority> Coordinator::register_hello(const HelloPayload& h) {
    std::lock_guard<std::mutex> lk(mu_);
    // A registration from an older coordinator epoch is stale.
    if (h.epoch < epoch_) {
        return Result<SourceAuthority>::Err("stale epoch " + std::to_string(h.epoch) + " < coordinator epoch " +
                                            std::to_string(epoch_));
    }
    if (h.epoch > epoch_) {
        return Result<SourceAuthority>::Err("epoch " + std::to_string(h.epoch) + " is ahead of coordinator epoch " +
                                            std::to_string(epoch_));
    }
    if (h.source.is_null() || h.worker.is_null() || h.boot.is_null()) {
        return Result<SourceAuthority>::Err("null source, worker or boot id");
    }
    Observation o;
    o.type = ObsType::REQUEST;
    o.source = h.source;
    o.worker = h.worker;
    o.boot = h.boot;
    o.src_gen = h.src_gen;
    o.obs_gen = h.obs_gen;
    o.epoch = h.epoch;
    o.clock_domain = h.clock_domain;
    // Avoid advancing last_seq; registration is a separate authority step.
    return registry_.register_source(o, h.epoch);
}

IngestResult Coordinator::ingest(const Observation& o) {
    IngestResult r;
    // What the codec refuses can be neither evidence nor history: an archive
    // that holds it could not be loaded again.
    string defect = o.id.is_null() ? "null observation id" : observation_defect(o);
    std::lock_guard<std::mutex> lk(mu_);
    if (!defect.empty()) {
        r.decision = static_cast<u8>(RejectKind::AUTHORITY);
        r.reason = std::move(defect);
        ++stale_total_;
        r.accepted_total = accepted_total_;
        r.rejected_total = stale_total_;
        return r;
    }
    // Dedup by id.
    if (accepted_.count(o.id)) {
        r.accepted = false;
        r.decision = static_cast<u8>(RejectKind::DUPLICATE_ID);
        r.reason = "duplicate observation id " + o.id.to_hex();
        ++duplicate_total_;
        r.accepted_total = accepted_total_;
        r.rejected_total = stale_total_;
        // Retain as historical (non-mutating for current state).
        stale_.push_back({ o, r.reason });
        return r;
    }
    // Authority validation. An observation from an older coordinator epoch
    // never mutates current state, whatever epoch its source registered under.
    string reason;
    AuthorityDecision d = AuthorityDecision::ACCEPTED;
    if (o.epoch < epoch_) {
        d = AuthorityDecision::STALE_EPOCH;
        reason = "stale epoch " + std::to_string(o.epoch) + " < coordinator epoch " + std::to_string(epoch_);
    } else if (o.epoch > epoch_) {
        d = AuthorityDecision::STALE_EPOCH;
        reason = "epoch " + std::to_string(o.epoch) + " is ahead of coordinator epoch " + std::to_string(epoch_);
    } else {
        d = registry_.validate(o, reason);
    }
    if (d != AuthorityDecision::ACCEPTED) {
        r.accepted = false;
        r.decision = static_cast<u8>(d);
        r.reason = reason;
        ++stale_total_;
        r.accepted_total = accepted_total_;
        r.rejected_total = stale_total_;
        // Retain as historical evidence only — never mutates current state.
        stale_.push_back({ o, reason });
        return r;
    }
    // Accepted -> mutate current state.
    accepted_[o.id] = o;
    RequestId rid = o.request_id();
    if (!rid.is_null()) by_request_[rid].push_back(o);
    ++accepted_total_;
    r.accepted = true;
    r.decision = static_cast<u8>(AuthorityDecision::ACCEPTED);
    r.accepted_total = accepted_total_;
    r.rejected_total = stale_total_;
    return r;
}

size_t Coordinator::accepted_count() const { std::lock_guard<std::mutex> lk(mu_); return accepted_.size(); }
size_t Coordinator::stale_count() const { std::lock_guard<std::mutex> lk(mu_); return stale_.size(); }
size_t Coordinator::source_count() const { std::lock_guard<std::mutex> lk(mu_); return registry_.count(); }

std::vector<Observation> Coordinator::all_accepted() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Observation> out;
    out.reserve(accepted_.size());
    for (const auto& [k, v] : accepted_) out.push_back(v);
    return out;
}
std::map<RequestId, std::vector<Observation>> Coordinator::by_request() const {
    std::lock_guard<std::mutex> lk(mu_);
    return by_request_;
}
std::vector<std::pair<Observation, string>> Coordinator::stale_history() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stale_;
}
std::vector<SourceAuthority> Coordinator::registry_snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<SourceAuthority> out;
    for (const auto& [k, v] : registry_.all()) out.push_back(v);
    return out;
}
CoordinatorSnapshot Coordinator::snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    CoordinatorSnapshot s;
    s.epoch = epoch_;
    for (const auto& [k, v] : registry_.all()) s.registry.push_back(v);
    s.accepted.reserve(accepted_.size());
    for (const auto& [k, v] : accepted_) s.accepted.push_back(v);
    s.stale = stale_;
    return s;
}
void Coordinator::reset() {
    std::lock_guard<std::mutex> lk(mu_);
    accepted_.clear();
    by_request_.clear();
    stale_.clear();
    accepted_total_ = stale_total_ = duplicate_total_ = 0;
    registry_ = SourceRegistry{};
}

// ------------------------------------------------------------------ server
CoordinatorServer::CoordinatorServer(Coordinator& coord, const string& host, u16 port, int accept_timeout_ms)
    : coord_(coord), host_(host), port_(port), accept_timeout_ms_(accept_timeout_ms) {}
CoordinatorServer::~CoordinatorServer() { stop(); }

bool CoordinatorServer::start() {
    auto l = TcpListener::bind(host_, port_);
    if (!l.ok()) { std::fprintf(stderr, "coordinator: bind failed: %s\n", l.error().c_str()); return false; }
    listener_ = std::move(l.value());
    port_ = listener_.port();
    running_ = true;
    stop_requested_ = false;
    accept_thread_ = std::thread([this] { accept_loop(); });
    return true;
}

void CoordinatorServer::stop() {
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false)) return;
    stop_requested_ = true;
    listener_.close();  // wakes accept with an error
    if (accept_thread_.joinable()) accept_thread_.join();
    std::list<Client> clients;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        // Wake the handlers, busy or blocked: no connection outlasts the server.
        for (SOCKET s : open_) {
            ::shutdown(s, SD_BOTH);
            ::CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
        }
        clients.swap(clients_);
    }
    for (auto& c : clients) if (c.thread.joinable()) c.thread.join();
}

void CoordinatorServer::accept_loop() {
    while (running_) {
        auto c = listener_.accept(accept_timeout_ms_);
        if (!c.ok()) {  // timeout or closed; check stop
            if (stop_requested_.load() || !running_.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        TcpStream s = std::move(c.value());
        // A peer that does not read its acks must not block its handler for good.
        if (accept_timeout_ms_ > 0) s.set_timeout(accept_timeout_ms_);
        std::lock_guard<std::mutex> lk(clients_mu_);
        clients_.remove_if([](Client& x) { if (!*x.done) return false; x.thread.join(); return true; });
        const SOCKET native = s.native();
        open_.insert(native);
        auto done = std::make_shared<std::atomic<bool>>(false);
        clients_.push_back({ std::thread([this, native, done, s = std::move(s)]() mutable {
            handle_client(s);
            {
                // Closed under the lock: the number may be given to a new socket at once.
                std::lock_guard<std::mutex> lock(clients_mu_);
                open_.erase(native);
                s.close();
            }
            *done = true;
        }), done });
    }
}

void CoordinatorServer::handle_client(TcpStream& stream) {
    // The connection's read loop performs network I/O (recv), decodes a frame,
    // then hands the decoded payload to the coordinator under its lock, and
    // finally performs network I/O (send) again — never while holding the lock.
    while (!stop_requested_.load()) {
        auto fr = stream.recv_frame();
        if (!fr.ok()) { break; }  // peer closed, error, or a frame cut short
        if (!fr.value()) {
            // Idle: no frame started within the receive timeout (accepted
            // sockets inherit the listener's). Keep the connection unless the
            // server is stopping; never read bytes outside the framing.
            continue;
        }
        auto frame = Frame::decode(fr.value().value());
        if (!frame.ok()) {
            // A malformed frame is a protocol error; drop the connection.
            break;
        }
        const Frame& f = frame.value();
        switch (f.type) {
            case MsgType::HELLO: {
                auto hp = decode_hello(f.payload);
                if (!hp.ok()) return;  // a protocol error, like a malformed frame
                auto auth = coord_.register_hello(hp.value());
                const AuthorityDecision why = auth.ok() ? AuthorityDecision::ACCEPTED
                    : hp.value().epoch != coord_.epoch() ? AuthorityDecision::STALE_EPOCH : AuthorityDecision::STALE_BOOT;
                bytes ack = encode_obs_ack(auth.ok(), static_cast<u8>(why),
                                           auth.ok() ? coord_.accepted_total() : 0, auth.ok() ? "" : auth.error());
                auto enc = Frame::encode(MsgType::HELLO_ACK, ack);
                if (!stream.send_all(enc).ok()) return;
                break;
            }
            case MsgType::OBS: {
                auto op = read_observation_payload(f.payload);
                if (!op.ok()) return;
                IngestResult ir = coord_.ingest(op.value());
                bytes ack = encode_obs_ack(ir.accepted, ir.decision, ir.accepted_total, ir.reason);
                auto enc = Frame::encode(MsgType::OBS_ACK, ack);
                if (!stream.send_all(enc).ok()) return;
                break;
            }
            case MsgType::STATUS: {
                StatusPayload sp;
                sp.health = "healthy";
                sp.online_sources = static_cast<u32>(coord_.source_count());
                sp.observations_total = coord_.accepted_total();
                sp.dropped_stale = coord_.stale_total();
                sp.epoch = coord_.epoch();
                auto enc = Frame::encode(MsgType::STATUS, encode_status(sp));
                if (!stream.send_all(enc).ok()) return;
                break;
            }
            case MsgType::PING: {
                auto enc = Frame::encode(MsgType::PONG, {});
                if (!stream.send_all(enc).ok()) return;
                break;
            }
            case MsgType::BYE: {
                stream.shutdown_send();
                return;
            }
            default: break;
        }
    }
}

} // namespace servingobs

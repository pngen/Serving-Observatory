// Serving Observatory — per-request resource attribution.
// Copyright 2026 Summon Software Labs. Apache-2.0.

#include "servingobs/trace/attribution.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <string>

namespace servingobs {

namespace {
void mark(ResourceAttribution& a, string metric, Provenance p, bool available) {
    a.metric_provenance[metric] = p;
    a.metric_available[metric] = available;
}
// Phase interval derived from request trace.
TimestampNs dur(const RequestTrace& t, Phase p) {
    const PhaseInterval& pi = t.get_phase(p);
    return pi.exists && pi.end >= pi.start ? pi.end - pi.start : 0;
}
TimestampNs ms_to_ns(f64 ms) {
    const f64 ns = ms * 1e6;
    if (!(ns > 0)) return 0;
    return ns >= 1.8e19 ? std::numeric_limits<TimestampNs>::max() : static_cast<TimestampNs>(ns);
}
// The evidence behind one metric: available when something reported it, with
// the weakest provenance among what did.
struct Backing {
    bool any = false;
    Provenance provenance = Provenance::UNKNOWN;
    void add(Provenance p) {
        if (!any) provenance = p;
        else if (provenance == Provenance::UNKNOWN || p == Provenance::UNKNOWN) provenance = Provenance::UNKNOWN;
        else provenance = std::max(provenance, p);
        any = true;
    }
};
}

ResourceAttribution attribute_resources(const RequestTrace& t) {
    ResourceAttribution a;

    // Times from phases.
    a.queue_time = dur(t, Phase::QUEUE);
    a.batch_wait = dur(t, Phase::BATCH_WAIT);
    a.dispatch_delay = dur(t, Phase::DISPATCH);
    a.transfer_time = dur(t, Phase::TRANSFER);
    a.prefill_time = dur(t, Phase::PREFILL);
    a.first_token_latency = dur(t, Phase::FIRST_TOKEN);
    a.decode_time = dur(t, Phase::DECODE);
    a.retry_time = dur(t, Phase::RETRY);
    a.recovery_time = dur(t, Phase::RECOVERY);
    a.total_latency = dur(t, Phase::TOTAL);

    const PhaseInterval& q = t.get_phase(Phase::QUEUE);
    const PhaseInterval& bw = t.get_phase(Phase::BATCH_WAIT);
    const PhaseInterval& dp = t.get_phase(Phase::DISPATCH);
    const PhaseInterval& tr = t.get_phase(Phase::TRANSFER);
    const PhaseInterval& pf = t.get_phase(Phase::PREFILL);
    const PhaseInterval& ft = t.get_phase(Phase::FIRST_TOKEN);
    const PhaseInterval& dc = t.get_phase(Phase::DECODE);
    const PhaseInterval& rt = t.get_phase(Phase::RETRY);
    const PhaseInterval& rv = t.get_phase(Phase::RECOVERY);
    const PhaseInterval& tot = t.get_phase(Phase::TOTAL);

    auto rec = [&](const char* k, TimestampNs v, bool has, Provenance p) {
        (void)v;
        mark(a, k, p, has);
    };
    rec("queue", q.exists ? a.queue_time : 0, q.exists, q.provenance);
    rec("batch_wait", bw.exists ? a.batch_wait : 0, bw.exists, bw.provenance);
    rec("dispatch", dp.exists ? a.dispatch_delay : 0, dp.exists, dp.provenance);
    rec("transfer", tr.exists ? a.transfer_time : 0, tr.exists, tr.provenance);
    rec("prefill", pf.exists ? a.prefill_time : 0, pf.exists, pf.provenance);
    rec("first_token", ft.exists ? a.first_token_latency : 0, ft.exists, ft.provenance);
    rec("decode", dc.exists ? a.decode_time : 0, dc.exists, dc.provenance);
    rec("retry", rt.exists ? a.retry_time : 0, rt.exists, rt.provenance);
    rec("recovery", rv.exists ? a.recovery_time : 0, rv.exists, rv.provenance);
    rec("total", tot.exists ? a.total_latency : 0, tot.exists, tot.provenance);

    auto put = [&](const char* metric, const Backing& b) { mark(a, metric, b.provenance, b.any); };

    // Execute time from GpuMs / CpuMs fields.
    f64 gpu_ms = 0.0, cpu_ms = 0.0;
    Backing gpu, cpu;
    for (const auto& o : t.evidence) {
        if (o.fields.count(FieldKeys::GpuMs)) { gpu_ms += o.f64_field(FieldKeys::GpuMs); gpu.add(o.provenance); }
        if (o.fields.count(FieldKeys::CpuMs)) { cpu_ms += o.f64_field(FieldKeys::CpuMs); cpu.add(o.provenance); }
    }
    a.gpu_exec_time = ms_to_ns(gpu_ms);
    a.cpu_exec_time = ms_to_ns(cpu_ms);
    put("gpu_exec", gpu);
    put("cpu_exec", cpu);

    // Byte counts.
    auto sum_field = [&](const char* metric, const char* key) {
        u64 s = 0; Backing b;
        for (const auto& o : t.evidence) if (o.fields.count(key)) { s += o.u64_field(key); b.add(o.provenance); }
        put(metric, b);
        return s;
    };
    a.bytes_h2d = sum_field("bytes_h2d", FieldKeys::BytesH2D);
    a.bytes_d2h = sum_field("bytes_d2h", FieldKeys::BytesD2H);
    a.bytes_inter_node = sum_field("bytes_inter_node", FieldKeys::BytesInterNode);
    a.bytes_kv = sum_field("bytes_kv", FieldKeys::BytesKV);
    a.bytes_tensor = sum_field("bytes_tensor", FieldKeys::BytesTensor);
    a.bytes_workspace = sum_field("bytes_workspace", FieldKeys::BytesWorkspace);

    // Cache / reuse.
    auto sum_events = [&](const char* metric, ObsType type) {
        u64 s = 0; Backing b;
        for (const auto& o : t.evidence) if (o.type == type) { s += o.u64_field(FieldKeys::Count, 1); b.add(o.provenance); }
        put(metric, b);
        return s;
    };
    a.kernel_hits = sum_events("kernel_hits", ObsType::KERNEL_HIT);
    a.kernel_misses = sum_events("kernel_misses", ObsType::KERNEL_MISS);
    a.graph_hits = sum_events("graph_hits", ObsType::GRAPH_HIT);
    a.graph_misses = sum_events("graph_misses", ObsType::GRAPH_MISS);
    a.kv_lookups = sum_events("kv_lookups", ObsType::KV_LOOKUP);
    a.kv_hits = sum_events("kv_hits", ObsType::KV_HIT);
    a.kv_misses = sum_events("kv_misses", ObsType::KV_MISS);
    a.model_residency_refs = sum_events("model_residency_refs", ObsType::MODEL_RESIDENCY);
    a.adapter_residency_refs = sum_events("adapter_residency_refs", ObsType::ADAPTER_RESIDENCY);

    // Speculation, tokens, steps.
    Backing proposed, verified, steps, input, output;
    for (const auto& o : t.evidence) {
        if (o.type == ObsType::SPECULATION_START) { a.spec_proposed += o.u64_field(FieldKeys::SpecTokens, 1); proposed.add(o.provenance); }
        else if (o.type == ObsType::SPECULATION_VERIFY) {
            a.spec_accepted += o.u64_field(FieldKeys::AcceptedTokens, 0);
            a.spec_rejected += o.u64_field(FieldKeys::RejectedTokens, 0);
            verified.add(o.provenance);
        } else if (o.type == ObsType::DECODE_STEP_START) {
            ++a.decode_steps;
            steps.add(o.provenance);
            if (o.fields.count(FieldKeys::OutputTokens)) { a.output_tokens = std::max(a.output_tokens, o.u64_field(FieldKeys::OutputTokens)); output.add(o.provenance); }
        }
        if ((o.type == ObsType::REQUEST || o.type == ObsType::PREFILL_START) && o.fields.count(FieldKeys::InputTokens)) {
            a.input_tokens = std::max(a.input_tokens, o.u64_field(FieldKeys::InputTokens));
            input.add(o.provenance);
        }
    }
    put("spec_proposed", proposed);
    put("spec_accepted", verified);
    put("spec_rejected", verified);
    put("decode_steps", steps);
    put("input_tokens", input);
    put("output_tokens", output);

    if (a.decode_steps > 0 && a.decode_time > 0) {
        // inter-token interval in ms
        a.inter_token_latency_avg_ms = (static_cast<double>(a.decode_time) / static_cast<double>(a.decode_steps)) / 1e6;
        mark(a, "inter_token_ms", Provenance::DERIVED, true);
    } else {
        mark(a, "inter_token_ms", Provenance::UNKNOWN, false);
    }
    return a;
}

Json ResourceAttribution::to_json() const {
    Json j = Json::object();
    auto pub = [&](const char* k, u64 v) { j.set(k, v); };
    pub("queue_ns", queue_time); pub("batch_wait_ns", batch_wait);
    pub("dispatch_ns", dispatch_delay); pub("transfer_ns", transfer_time);
    pub("prefill_ns", prefill_time); pub("first_token_ns", first_token_latency);
    pub("decode_ns", decode_time);
    j.set("inter_token_avg_ms", inter_token_latency_avg_ms);
    pub("retry_ns", retry_time); pub("recovery_ns", recovery_time);
    pub("total_ns", total_latency); pub("gpu_exec_ns", gpu_exec_time);
    pub("cpu_exec_ns", cpu_exec_time);
    pub("bytes_h2d", bytes_h2d); pub("bytes_d2h", bytes_d2h); pub("bytes_inter_node", bytes_inter_node);
    pub("bytes_kv", bytes_kv); pub("bytes_tensor", bytes_tensor); pub("bytes_workspace", bytes_workspace);
    pub("kernel_hits", kernel_hits); pub("kernel_misses", kernel_misses);
    pub("graph_hits", graph_hits); pub("graph_misses", graph_misses);
    pub("kv_hits", kv_hits); pub("kv_misses", kv_misses);
    pub("spec_proposed", spec_proposed); pub("spec_accepted", spec_accepted); pub("spec_rejected", spec_rejected);
    pub("decode_steps", decode_steps); pub("input_tokens", input_tokens); pub("output_tokens", output_tokens);

    // provenance map
    Json prov = Json::object();
    for (const auto& [k, p] : metric_provenance) prov.set(k, string(provenance_name(p)));
    j.set("provenance", std::move(prov));
    Json avail = Json::object();
    for (const auto& [k, v] : metric_available) avail.set(k, v);
    j.set("available", std::move(avail));
    return j;
}

string attribution_text(const ResourceAttribution& a) {
    char buf[256];
    string out;
    out += "  queue_ns=" + std::to_string(a.queue_time) +
           " batch_ns=" + std::to_string(a.batch_wait) +
           " dispatch_ns=" + std::to_string(a.dispatch_delay) + "\n";
    out += "  transfer_ns=" + std::to_string(a.transfer_time) +
           " prefill_ns=" + std::to_string(a.prefill_time) +
           " first_tok_ns=" + std::to_string(a.first_token_latency) + "\n";
    out += "  decode_ns=" + std::to_string(a.decode_time) +
           " itl_ms=";
    std::snprintf(buf, sizeof buf, "%.3f", a.inter_token_latency_avg_ms);
    out += buf;
    out += " total_ns=" + std::to_string(a.total_latency) + "\n";
    out += "  gpu_ns=" + std::to_string(a.gpu_exec_time) +
           " cpu_ns=" + std::to_string(a.cpu_exec_time) + "\n";
    out += "  bytes h2d=" + std::to_string(a.bytes_h2d) + " d2h=" + std::to_string(a.bytes_d2h) +
           " kv=" + std::to_string(a.bytes_kv) + " tensor=" + std::to_string(a.bytes_tensor) + "\n";
    out += "  kv hit=" + std::to_string(a.kv_hits) + " miss=" + std::to_string(a.kv_misses) +
           " kernel h=" + std::to_string(a.kernel_hits) + " m=" + std::to_string(a.kernel_misses) +
           " spec p=" + std::to_string(a.spec_proposed) + " a=" + std::to_string(a.spec_accepted) +
           " r=" + std::to_string(a.spec_rejected) + "\n";
    return out;
}

} // namespace servingobs

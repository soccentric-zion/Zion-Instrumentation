// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file daemons/telemetry/src/domain.cpp
 * @brief telemetry domain implementation (REQ §7.8): metric registry, aggregation, batch shaping, bounded retention with drop policy, and per-device health scoring.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/telemetry/domain.h"

#include <algorithm>
#include <cmath>

namespace instr
{
/// @brief Telemetry daemon: aggregation, health score and northbound batches (§7.8).
namespace telemetry
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief Register a metric definition; duplicates and invalid defs are loud.
/// @param name Metric name.
/// @param unit Unit string.
/// @param type gauge or counter.
/// @param app Registering application.
/// @return The registration outcome.
MetricRegistry::Reg MetricRegistry::register_metric(const std::string& name, const std::string& unit, const std::string& type, const std::string& app)
{
    if (name.empty() || (type != "gauge" && type != "counter")) return Reg::Invalid;
    if (metrics_.count(name))
    {
        // Conflicting re-registration is an alarm-visible event, not a silent
        // overwrite (tlm_registration_conflict).
        return Reg::Duplicate;
    }
    MetricDef d;
    d.name = name;
    d.unit = unit;
    d.type = type;
    d.app = app;
    metrics_[name] = d;
    return Reg::Ok;
}

/// @brief Look up a metric definition.
/// @param name Metric name to look up.
/// @return Pointer to the definition, or nullptr.
const MetricDef* MetricRegistry::find(const std::string& name) const
{
    auto it = metrics_.find(name);
    return it == metrics_.end() ? nullptr : &it->second;
}

/// @brief Ingest one raw sample into the open window.
/// @param metric Metric name.
/// @param value Sample value.
/// @param mono_ns Sample time.
/// @param tags Dimension tags.
void Aggregator::add(const std::string& metric, double value, uint64_t mono_ns, const std::map<std::string, std::string>& tags)
{
    auto& q = current_[metric];
    if (q.empty()) window_start_ns_ = mono_ns;
    q.push_back(Sample{value, mono_ns, tags});
    if (window_start_ns_ == 0) window_start_ns_ = mono_ns;
}

/// @brief Close the window and aggregate per metric×function.
/// @param window_end_mono_ns Window close time.
/// @return Records for each metric×function.
std::vector<AggWindow> Aggregator::close(uint64_t window_end_mono_ns)
{
    std::vector<AggWindow> out;
    for (auto& kv : current_)
    {
        const auto& samples = kv.second;
        if (samples.empty()) continue;
        double mn = samples.front().v, mx = samples.front().v, sum = 0;
        for (const auto& s : samples)
        {
            mn = std::min(mn, s.v);
            mx = std::max(mx, s.v);
            sum += s.v;
        }
        double mean = sum / double(samples.size());
        double last = samples.back().v;
        for (const auto& fn : functions_)
        {
            AggWindow w;
            w.metric = kv.first;
            w.window_start_mono_ns = window_start_ns_;
            w.window_end_mono_ns = window_end_mono_ns;
            w.tags = samples.front().tags;
            w.count = uint32_t(samples.size());
            if (fn == "min")
            {
                w.fn = "min";
                w.value = mn;
            }
            else if (fn == "max")
            {
                w.fn = "max";
                w.value = mx;
            }
            else if (fn == "mean")
            {
                w.fn = "mean";
                w.value = mean;
            }
            else if (fn == "count")
            {
                w.fn = "count";
                w.value = double(samples.size());
            }
            else if (fn == "last")
            {
                w.fn = "last";
                w.value = last;
            }
            out.push_back(w);
        }
    }
    current_.clear(); // names too: a metric that is gone must not stay behind
    window_start_ns_ = 0;
    return out;
}

/// @brief Approximate heap use of a batch.
/// @param b Batch to weigh.
static size_t batch_bytes(const MetricBatch& b)
{
    constexpr size_t kNode = 48; // map node overhead next to its two strings
    size_t n = sizeof(MetricBatch);
    for (const auto& r : b.records)
    {
        n += sizeof(MetricRecord) + r.metric.capacity() + r.unit.capacity() + r.agg_fn.capacity();
        for (const auto& t : r.tags) n += kNode + 2 * sizeof(std::string) + t.first.capacity() + t.second.capacity();
    }
    return n;
}

/// @brief Enqueue a batch, dropping oldest telemetry when full.
/// @param b Batch to enqueue.
/// @param cls Droppable or protected.
void RetentionBuffer::push(const MetricBatch& b, Class cls)
{
    const size_t n = batch_bytes(b);
    buf_.push_back(Item{b, cls, n});
    bytes_ += n;
    trim();
}

/// @brief Drop policy: oldest first, never protected classes (§7.8/§11).
///
/// Protected batches may exceed the bounds temporarily: they are small and
/// acked by HQ quickly; telemetry is what the bounds exist to shed.
void RetentionBuffer::trim()
{
    for (auto it = buf_.begin(); it != buf_.end() && (buf_.size() > max_records_ || bytes_ > max_bytes_);)
    {
        if (it->cls != Class::Telemetry)
        {
            ++it;
            continue;
        }
        bytes_ -= it->bytes;
        it = buf_.erase(it);
        ++dropped_;
    }
}

/// @brief Remove and return all retained batches.
/// @return All retained batches, oldest first.
std::vector<MetricBatch> RetentionBuffer::drain()
{
    std::vector<MetricBatch> out;
    for (auto& i : buf_) out.push_back(std::move(i.batch));
    buf_.clear();
    bytes_ = 0;
    return out;
}

/// @brief Compute the composite health score with per-factor contributions.
/// @param in Health inputs from the other daemons.
/// @return The composite score with per-factor contributions.
HealthScoreValue compute_health_score(const HealthInputs& in)
{
    // Starts at 100; each factor subtracts its penalty, floored at 0.
    HealthScoreValue h;
    double cpu_pen = std::max(0.0, (in.cpu_util_pct - 80.0)) * 1.5; // saturating above 80%
    double mem_pen = std::max(0.0, (in.mem_used_pct - 85.0)) * 2.0;
    double thermal_pen = std::max(0.0, (in.max_thermal_c - 75.0)) * 3.0;
    double wear_pen = in.storage_wear_pct >= 0 ? std::max(0.0, (in.storage_wear_pct - 70.0)) * 2.0 : 0;
    double storage_pen = std::max(0.0, (90.0 - in.storage_free_pct)) * 1.0;
    double hw_pen = double(in.hardware_fails) * 15.0;
    double fault_pen = std::min(40.0, in.fault_rate_per_hour * 4.0);
    double alarm_pen = double(in.alarms_critical) * 25.0 + double(in.alarms_major) * 10.0 + double(in.alarms_minor) * 3.0;
    double total = cpu_pen + mem_pen + thermal_pen + wear_pen + storage_pen + hw_pen + fault_pen + alarm_pen;
    h.score = std::max(0.0, 100.0 - std::min(100.0, total));
    h.factors["cpu"] = cpu_pen;
    h.factors["memory"] = mem_pen;
    h.factors["thermal"] = thermal_pen;
    h.factors["storage_wear"] = wear_pen;
    h.factors["storage_free"] = storage_pen;
    h.factors["hardware"] = hw_pen;
    h.factors["faults"] = fault_pen;
    h.factors["alarms"] = alarm_pen;
    return h;
}

/// @brief Ingest a sample; emit a batch when full or the interval elapsed.
/// @param metric Metric name.
/// @param value Sample value.
/// @param unit Unit string.
/// @param mono_ns Sample time.
/// @param tags Dimension tags.
/// @return The emitted batch, or std::nullopt while accumulating.
std::optional<MetricBatch> BatchShaper::ingest(const std::string& metric, double value, const std::string& unit, uint64_t mono_ns, const std::map<std::string, std::string>& tags)
{
    agg_.add(metric, value, mono_ns, tags);
    (void)unit;
    ++total_pending_;
    if (total_pending_ == 1) window_start_ns_ = mono_ns;
    uint64_t window_end = window_start_ns_ + uint64_t(flush_interval_s_ * 1e9);
    bool full = total_pending_ >= max_records_;
    bool due = mono_ns >= window_end;
    if (!full && !due) return std::nullopt;
    auto records = agg_.close(mono_ns);
    MetricBatch b;
    for (const auto& w : records)
    {
        MetricRecord r;
        r.metric = w.metric;
        r.value = w.value;
        r.unit = w.unit;
        r.agg_fn = w.fn;
        r.window_start_mono_ns = w.window_start_mono_ns;
        r.window_end_mono_ns = w.window_end_mono_ns;
        r.tags = w.tags;
        r.count = w.count;
        b.records.push_back(r);
    }
    b.health = pending_health_;
    b.repro = repro_;
    b.mono_ns = mono_ns;
    total_pending_ = 0;
    return b;
}

/// @brief Force a flush of the open aggregation window.
/// @param now_mono_ns Current monotonic time.
/// @return The flushed batch, or std::nullopt when nothing pending.
std::optional<MetricBatch> BatchShaper::flush(uint64_t now_mono_ns)
{
    if (total_pending_ == 0) return std::nullopt;
    auto records = agg_.close(now_mono_ns);
    if (records.empty()) return std::nullopt;
    MetricBatch b;
    for (const auto& w : records)
    {
        MetricRecord r;
        r.metric = w.metric;
        r.value = w.value;
        r.agg_fn = w.fn;
        r.window_start_mono_ns = w.window_start_mono_ns;
        r.window_end_mono_ns = w.window_end_mono_ns;
        r.tags = w.tags;
        r.count = w.count;
        b.records.push_back(r);
    }
    b.health = pending_health_;
    b.repro = repro_;
    b.mono_ns = now_mono_ns;
    total_pending_ = 0;
    return b;
}

} // namespace domain
} // namespace telemetry
} // namespace instr
namespace instr
{
/// @brief Telemetry daemon: aggregation, health score and northbound batches (§7.8).
namespace telemetry
{
/// @brief Pure domain logic for this daemon: no transport, no sockets, fully unit-testable.
namespace domain
{

/// @brief Shrink the retention bound (drops immediately, never lazily).
/// @param n New record bound (shrinking drops immediately).
void RetentionBuffer::set_max_records(size_t n)
{
    max_records_ = n;
    trim();
}

} // namespace domain
} // namespace telemetry
} // namespace instr

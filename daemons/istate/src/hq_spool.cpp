// ============================================================================
//  Zion Instrumentation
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
 * @file daemons/istate/src/hq_spool.cpp
 * @brief Durable queue of frames for HQ.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_spool.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "instr/common/atomic_file.h"
#include "instr/common/crypto.h"
#include "instr/common/json.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{

// File: "ZHQ1" | epoch (32 hex characters) | records.
// Record, little-endian: magic u32 | crc32 u32 (of what follows) | len u32 |
//   class u8 | 0 u8[3] | seq u64 | mono u64 | wall i64 | boot u64 | payload
const std::string kFileMagic = "ZHQ1";
constexpr size_t kEpochChars = 32;
constexpr size_t kFileHeader = 4 + kEpochChars;
constexpr uint32_t kRecordMagic = 0x5148525Au;
constexpr size_t kRecordHeader = 48;
constexpr size_t kMaxPayload = 1024 * 1024;

uint32_t crc32(const char* p, size_t n)
{
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ uint8_t(p[i])) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void put(std::string& s, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; ++i) s += char((v >> (8 * i)) & 0xFF);
}

uint64_t get(const std::string& s, size_t off, int bytes)
{
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; --i) v = (v << 8) | uint8_t(s[off + size_t(i)]);
    return v;
}

std::string encode(const HqSpool::Entry& e)
{
    std::string body;
    body.reserve(kRecordHeader + e.payload.size());
    put(body, e.payload.size(), 4);
    put(body, uint8_t(e.cls), 4);
    put(body, e.seq, 8);
    put(body, e.mono_ns, 8);
    put(body, uint64_t(e.wall_ns), 8);
    put(body, e.boot, 8);
    body += e.payload;
    std::string rec;
    put(rec, kRecordMagic, 4);
    put(rec, crc32(body.data(), body.size()), 4);
    return rec + body;
}

/// @brief Decode the record at @p off and move past it; false when there is no intact record there.
bool decode(const std::string& s, size_t& off, HqSpool::Entry* e)
{
    if (off + kRecordHeader > s.size() || get(s, off, 4) != kRecordMagic) return false;
    const size_t len = size_t(get(s, off + 8, 4));
    if (len > kMaxPayload || off + kRecordHeader + len > s.size()) return false;
    if (crc32(s.data() + off + 8, kRecordHeader - 8 + len) != uint32_t(get(s, off + 4, 4))) return false;
    const uint64_t cls = get(s, off + 12, 4);
    if (cls >= kSpoolClasses) return false;
    e->cls = SpoolClass(cls);
    e->seq = get(s, off + 16, 8);
    e->mono_ns = get(s, off + 24, 8);
    e->wall_ns = int64_t(get(s, off + 32, 8));
    e->boot = get(s, off + 40, 8);
    e->payload = s.substr(off + kRecordHeader, len);
    off += kRecordHeader + len;
    return true;
}

/// @brief Every intact record of a file; bytes that are not part of one are counted.
std::vector<HqSpool::Entry> decode_all(const std::string& s, uint64_t* damaged)
{
    std::string magic;
    put(magic, kRecordMagic, 4);
    std::vector<HqSpool::Entry> out;
    size_t off = kFileHeader;
    while (off < s.size())
    {
        HqSpool::Entry e;
        if (decode(s, off, &e))
        {
            out.push_back(std::move(e));
            continue;
        }
        size_t next = s.find(magic, off + 1);
        if (next == std::string::npos) next = s.size();
        *damaged += next - off;
        off = next;
    }
    return out;
}

bool new_epoch(std::string* out)
{
    uint8_t raw[kEpochChars / 2];
    if (!crypto::random_bytes(raw, sizeof(raw)).ok()) return false;
    *out = crypto::hex_encode(std::string(reinterpret_cast<const char*>(raw), sizeof(raw)));
    return true;
}

} // namespace

/// @brief Canonical name of a spool class.
const char* spool_class_name(SpoolClass c)
{
    switch (c)
    {
    case SpoolClass::Telemetry: return "telemetry";
    case SpoolClass::Event: return "event";
    case SpoolClass::Fault: return "fault";
    case SpoolClass::Alarm: return "alarm";
    case SpoolClass::Report: return "report";
    }
    return "?";
}

/// @brief Bind a spool to a directory.
HqSpool::HqSpool(IFileSystem& fs, HqSpoolConfig cfg) : fs_(fs), cfg_(std::move(cfg))
{
    // Dropping one file must never empty a small spool.
    cfg_.segment_bytes = std::min(cfg_.segment_bytes, std::max<uint64_t>(cfg_.max_bytes / 8, 1));
}

/// @brief Read back what is on disk, or create an empty spool.
Error HqSpool::open(OpenReport* report)
{
    Work work(*this);
    OpenReport rep;
    opened_ = false;
    bytes_ = 0;
    for (Stream* s : {&telemetry_, &protected_})
    {
        s->segments.clear();
        s->open_tail = false;
        s->cached_path.clear();
        s->cache.clear();
    }
    Error e = fs_.mkdirs(cfg_.dir);
    if (!e.ok()) return e;
    bool have_state = false;
    e = load_state(&have_state);
    if (!e.ok()) return e;
    auto names = fs_.list_dir(cfg_.dir);
    if (!names.ok()) return names.error;

    std::vector<Entry> orphans; // only when the state file is gone
    std::vector<std::string> orphan_paths;
    uint64_t highest = std::max(last_seq_, acked_);
    for (const std::string& name : *names)
    {
        Stream* s = name.rfind(telemetry_.prefix, 0) == 0 ? &telemetry_ : name.rfind(protected_.prefix, 0) == 0 ? &protected_ : nullptr;
        if (!s || name.size() < 4 || name.compare(name.size() - 4, 4, ".seg") != 0) continue;
        const std::string path = fs_.join(cfg_.dir, name);
        auto text = fs_.read(path);
        if (!text.ok()) return text.error;
        const bool ours = text->size() >= kFileHeader && text->compare(0, 4, kFileMagic) == 0;
        if (!ours || (have_state && text->compare(4, kEpochChars, epoch_) != 0))
        {
            // Cut short while being created, or left by an interrupted reset().
            if (!ours) rep.damaged_bytes += text->size();
            fs_.remove(path, false);
            continue;
        }
        std::vector<Entry> records = decode_all(*text, &rep.damaged_bytes);
        if (!have_state)
        {
            for (Entry& r : records)
            {
                highest = std::max(highest, r.seq);
                orphans.push_back(std::move(r));
            }
            orphan_paths.push_back(path);
            continue;
        }
        Segment seg;
        seg.path = path;
        seg.bytes = text->size();
        for (const Entry& r : records)
        {
            if (r.seq <= seg.last_seq) continue;
            seg.last_seq = r.seq;
            if (r.seq > acked_) seg.waiting.push_back({r.seq, r.cls});
        }
        highest = std::max(highest, seg.last_seq);
        bytes_ += seg.bytes;
        s->segments.push_back(std::move(seg)); // names sort by first seq
    }
    last_seq_ = highest;
    if (!have_state)
    {
        if (!new_epoch(&epoch_)) return Error::make(Errc::Unavailable, "no entropy for a spool epoch", cfg_.dir);
        // Go on counting so that new files never take the name of an old one.
        acked_ = last_seq_;
        dropped_ = {};
    }
    e = save_state();
    if (!e.ok()) return e;
    opened_ = true;
    if (!orphans.empty())
    {
        // Without the state file nobody knows which numbers HQ has seen. A new
        // epoch may deliver some frames twice; reusing numbers would lose some.
        rep.renumbered = true;
        std::sort(orphans.begin(), orphans.end(), [](const Entry& a, const Entry& b) { return a.seq < b.seq; });
        for (const Entry& r : orphans)
        {
            auto a = append_locked(r.cls, r.payload, r.mono_ns, r.wall_ns, r.boot);
            if (!a.ok()) return a.error;
        }
    }
    for (const std::string& p : orphan_paths) fs_.remove(p, false);
    trim_acked(telemetry_);
    trim_acked(protected_);
    if (report) *report = rep;
    return Error::none();
}

/// @brief Read epoch, numbers and drop counts.
Error HqSpool::load_state(bool* found)
{
    *found = false;
    epoch_.clear();
    last_seq_ = acked_ = saved_acked_ = 0;
    dropped_ = {};
    auto text = AtomicFile::read_protected(fs_, cfg_.dir + "/state.json");
    if (!text.ok()) return Error::none();
    auto j = json_parse(*text);
    if (!j.ok()) return Error::none();
    epoch_ = (*j).get_string("epoch");
    if (epoch_.size() != kEpochChars) return Error::none();
    auto number = [&](const char* key) { return std::strtoull((*j).get_string(key).c_str(), nullptr, 10); };
    last_seq_ = number("last_seq");
    acked_ = saved_acked_ = number("acked");
    for (size_t i = 0; i < kSpoolClasses; ++i) dropped_[i] = number((std::string("dropped_") + spool_class_name(SpoolClass(i))).c_str());
    *found = true;
    return Error::none();
}

/// @brief Write epoch, numbers and drop counts.
Error HqSpool::save_state()
{
    JValue o = JValue::object();
    o.set("epoch", JValue(epoch_));
    o.set("last_seq", JValue(std::to_string(last_seq_)));
    o.set("acked", JValue(std::to_string(acked_)));
    for (size_t i = 0; i < kSpoolClasses; ++i) o.set(std::string("dropped_") + spool_class_name(SpoolClass(i)), JValue(std::to_string(dropped_[i])));
    Error e = AtomicFile::write_protected(fs_, cfg_.dir + "/state.json", o.dump());
    if (e.ok()) saved_acked_ = acked_;
    return e;
}

/// @brief Store one frame.
Result<HqSpool::Appended> HqSpool::append(SpoolClass cls, const std::string& payload, const Stamp& at)
{
    Work work(*this);
    if (!opened_) return Result<Appended>::fail(Errc::Unavailable, "spool is not open", cfg_.dir);
    return append_locked(cls, payload, at.mono_ns, at.wall_ns, boot_tag(at.boot_id));
}

Result<HqSpool::Appended> HqSpool::append_locked(SpoolClass cls, const std::string& payload, uint64_t mono_ns, int64_t wall_ns, uint64_t boot)
{
    if (payload.size() > kMaxPayload) return Result<Appended>::fail(Errc::InvalidArgument, "frame too large", cfg_.dir);
    Appended out;
    const uint64_t need = kFileHeader + kRecordHeader + payload.size();
    while (bytes_ + need > cfg_.max_bytes)
    {
        Stream& victim = !telemetry_.segments.empty() ? telemetry_ : protected_;
        if (victim.segments.empty() || (cls == SpoolClass::Telemetry && &victim == &protected_))
        {
            ++dropped_[size_t(cls)];
            return Result<Appended>::fail(Errc::BudgetExceeded, "spool full", cfg_.dir);
        }
        Error e = drop_oldest(victim, &out.lost_protected);
        if (!e.ok()) return Result<Appended>::fail(e);
    }
    Entry r;
    r.cls = cls;
    r.seq = last_seq_ + 1;
    r.mono_ns = mono_ns;
    r.wall_ns = wall_ns;
    r.boot = boot;
    r.payload = payload;
    // The number is used up even if the write fails: part of it may be on disk.
    last_seq_ = r.seq;
    Error e = write_record(stream_of(cls), encode(r), r.seq, cls);
    if (!e.ok() && cls != SpoolClass::Telemetry && !telemetry_.segments.empty())
    {
        // /pst itself may be full, whatever our own limit says.
        if (drop_oldest(telemetry_, &out.lost_protected).ok())
        {
            r.seq = ++last_seq_;
            e = write_record(stream_of(cls), encode(r), r.seq, cls);
        }
    }
    if (!e.ok())
    {
        ++dropped_[size_t(cls)];
        return Result<Appended>::fail(e);
    }
    out.seq = r.seq;
    return Result<Appended>::good(out);
}

/// @brief Append an encoded record to the stream's newest file, starting one when needed.
Error HqSpool::write_record(Stream& s, const std::string& record, uint64_t seq, SpoolClass cls)
{
    if (!s.open_tail || s.segments.back().bytes + record.size() > cfg_.segment_bytes)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "%020llu.seg", static_cast<unsigned long long>(seq));
        Segment seg;
        seg.path = cfg_.dir + "/" + s.prefix + name;
        s.open_tail = false;
        Error e = fs_.write(seg.path, kFileMagic + epoch_ + record);
        if (e.ok()) e = fs_.fsync_path(cfg_.dir);
        if (!e.ok())
        {
            fs_.remove(seg.path, false);
            return e;
        }
        seg.bytes = kFileHeader + record.size();
        bytes_ += seg.bytes;
        s.segments.push_back(std::move(seg));
        s.open_tail = true;
    }
    else
    {
        Segment& seg = s.segments.back();
        Error e = fs_.write(seg.path, record, true);
        if (!e.ok())
        {
            // The file may end in half a record now: never append after it.
            s.open_tail = false;
            auto size = fs_.file_size(seg.path);
            if (size.ok())
            {
                bytes_ += *size - std::min(*size, seg.bytes);
                seg.bytes = std::max(*size, seg.bytes);
            }
            return e;
        }
        seg.bytes += record.size();
        bytes_ += record.size();
    }
    Segment& seg = s.segments.back();
    seg.last_seq = seq;
    seg.waiting.push_back({seq, cls});
    return Error::none();
}

/// @brief Delete the oldest file of a stream, counting the frames HQ will never get.
Error HqSpool::drop_oldest(Stream& s, uint64_t* lost)
{
    const Segment& seg = s.segments.front();
    for (const Mark& m : seg.waiting)
    {
        ++dropped_[size_t(m.cls)];
        if (m.cls != SpoolClass::Telemetry) ++*lost;
    }
    // Numbers first, file second: the state must cover every number whose
    // record is gone, or it would be given out again after a power cut.
    Error e = save_state();
    if (!e.ok()) return e;
    e = fs_.remove(seg.path, false);
    if (!e.ok()) return e;
    bytes_ -= std::min(bytes_, seg.bytes);
    s.segments.pop_front();
    if (s.segments.empty()) s.open_tail = false;
    return Error::none();
}

/// @brief Forget acknowledged records and delete files that hold nothing else.
void HqSpool::trim_acked(Stream& s)
{
    for (Segment& seg : s.segments)
    {
        while (!seg.waiting.empty() && seg.waiting.front().seq <= acked_) seg.waiting.pop_front();
        if (!seg.waiting.empty()) break;
    }
    // The file being written stays until it is full, so that a quiet link does
    // not cost a create, a state write and a delete for every frame.
    while (!s.segments.empty() && s.segments.front().waiting.empty() && !(s.open_tail && s.segments.size() == 1))
    {
        if (saved_acked_ != acked_ && !save_state().ok()) return;
        if (!fs_.remove(s.segments.front().path, false).ok()) return;
        bytes_ -= std::min(bytes_, s.segments.front().bytes);
        s.segments.pop_front();
    }
}

/// @brief Unacknowledged frames after @p after_seq, in order.
std::vector<HqSpool::Entry> HqSpool::read(uint64_t after_seq, size_t max_records, size_t max_bytes)
{
    Work work(*this);
    after_seq = std::max(after_seq, acked_);
    std::vector<Entry> a, b, out;
    const bool all_a = collect(telemetry_, after_seq, max_records, max_bytes, &a);
    const bool all_b = collect(protected_, after_seq, max_records, max_bytes, &b);
    // Each list may stop early at its limits; past the end of a list that did,
    // nothing is known about that stream, so stop there too.
    size_t i = 0, j = 0, used = 0;
    while ((i < a.size() || j < b.size()) && out.size() < max_records && (used < max_bytes))
    {
        if ((i == a.size() && !all_a) || (j == b.size() && !all_b)) break;
        Entry& e = j == b.size() || (i < a.size() && a[i].seq < b[j].seq) ? a[i++] : b[j++];
        used += e.payload.size();
        out.push_back(std::move(e));
    }
    return out;
}

/// @brief One stream's part of read(); false when it stopped at a limit.
bool HqSpool::collect(Stream& s, uint64_t after_seq, size_t max_records, size_t max_bytes, std::vector<Entry>* out)
{
    size_t used = 0;
    for (auto it = s.segments.begin(); it != s.segments.end();)
    {
        const Segment& seg = *it;
        if (seg.last_seq <= after_seq || seg.waiting.empty())
        {
            ++it;
            continue;
        }
        if (s.cached_path != seg.path || s.cache.size() < seg.bytes)
        {
            auto text = fs_.read(seg.path);
            if (!text.ok()) text = fs_.read(seg.path);
            if (!text.ok())
            {
                // A file that cannot be read must not hold up everything after it.
                for (const Mark& m : seg.waiting) ++dropped_[size_t(m.cls)];
                (void)save_state();
                fs_.remove(seg.path, false);
                bytes_ -= std::min(bytes_, seg.bytes);
                it = s.segments.erase(it);
                if (it == s.segments.end()) s.open_tail = false;
                continue;
            }
            s.cached_path = seg.path;
            s.cache = std::move(*text);
        }
        uint64_t damaged = 0;
        for (Entry& e : decode_all(s.cache, &damaged))
        {
            if (e.seq <= after_seq || (!out->empty() && e.seq <= out->back().seq)) continue;
            if (out->size() >= max_records || used >= max_bytes) return false;
            used += e.payload.size();
            out->push_back(std::move(e));
        }
        ++it;
    }
    return true;
}

/// @brief HQ has stored everything up to @p up_to_seq.
Error HqSpool::ack(const std::string& epoch, uint64_t up_to_seq)
{
    Work work(*this);
    if (epoch != epoch_) return Error::none();
    if (up_to_seq > last_seq_) return Error::make(Errc::InvalidArgument, "ack for a frame that was never sent", std::to_string(up_to_seq));
    if (up_to_seq <= acked_) return Error::none();
    acked_ = up_to_seq;
    trim_acked(telemetry_);
    trim_acked(protected_);
    return Error::none();
}

/// @brief Drop everything and start a new epoch.
Error HqSpool::reset()
{
    Work work(*this);
    std::string epoch;
    if (!new_epoch(&epoch)) return Error::make(Errc::Unavailable, "no entropy for a spool epoch", cfg_.dir);
    epoch_ = epoch;
    last_seq_ = acked_ = 0;
    dropped_ = {};
    Error e = fs_.mkdirs(cfg_.dir);
    if (e.ok()) e = save_state();
    for (Stream* s : {&telemetry_, &protected_})
    {
        for (const Segment& seg : s->segments) fs_.remove(seg.path, false);
        s->segments.clear();
        s->open_tail = false;
        s->cached_path.clear();
        s->cache.clear();
    }
    bytes_ = 0;
    opened_ = e.ok();
    return e;
}

/// @brief Save the acknowledged mark.
Error HqSpool::flush()
{
    Work work(*this);
    if (!opened_ || saved_acked_ == acked_) return Error::none();
    return save_state();
}

/// @brief Let the readers see where the spool stands. Call with mu_ held.
void HqSpool::publish()
{
    Counters now{epoch_, last_seq_, acked_, 0, bytes_, dropped_};
    for (const Stream* s : {&telemetry_, &protected_})
        for (const Segment& seg : s->segments) now.pending += seg.waiting.size();
    std::lock_guard<std::mutex> lk(seen_mu_);
    seen_ = std::move(now);
}

/// @brief Where the spool stands.
HqSpool::Counters HqSpool::counters() const
{
    std::lock_guard<std::mutex> lk(seen_mu_);
    return seen_;
}

std::string HqSpool::epoch() const
{
    return counters().epoch;
}

uint64_t HqSpool::last_seq() const
{
    return counters().last_seq;
}

uint64_t HqSpool::acked_seq() const
{
    return counters().acked;
}

uint64_t HqSpool::pending() const
{
    return counters().pending;
}

uint64_t HqSpool::bytes() const
{
    return counters().bytes;
}

std::array<uint64_t, kSpoolClasses> HqSpool::dropped() const
{
    return counters().dropped;
}

/// @brief Short fingerprint of a boot id.
uint64_t HqSpool::boot_tag(const std::string& boot_id)
{
    const auto d = crypto::sha256(boot_id);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | d.b[size_t(i)];
    return v;
}

} // namespace istate
} // namespace instr

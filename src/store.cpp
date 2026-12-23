// Prefix Fabric - store facade implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#include "persist.hpp"

namespace prefix_fabric {

namespace {
const CompatibilityKey& Pick(const CompatibilityKey& dflt,
                             const CompatibilityKey* c) {
  return c ? *c : dflt;
}
bool RefStale(const StateReference& r) { return r.freshness_ts && *r.freshness_ts == 0; }
bool RefUsable(const StateReference& r, const CompatibilityKey& compat) {
  return !RefStale(r) && (r.compatibility.IsEmpty() || r.compatibility == compat);
}

// Queues events and hands them to the subscribers, one event at a time and in
// order, on the dispatch thread or on a thread that drains.
struct Hub {
  struct Sub {
    std::uint64_t id = 0;
    std::uint64_t since = 0;  // events up to this one are older than the subscription
    std::function<void(const PrefixEvent&)> callback;
    std::vector<EventType> filter;
    bool active = true;
  };
  std::mutex mtx;
  std::condition_variable cv;  // every change below; waiters have different conditions
  std::deque<PrefixEvent> queue;
  std::vector<std::shared_ptr<Sub>> subs;
  std::uint64_t next_sub = 1;
  std::uint64_t seq = 0;
  std::uint64_t delivered = 0;  // the last event all subscribers have seen
  std::uint64_t dropped = 0;
  std::uint64_t max_backlog = 0;
  bool stop = false;
  bool abandon = false;  // the store was destroyed inside a callback
  bool delivering = false;
  std::thread::id deliverer;
  const Sub* running = nullptr;

  bool InCallback() const { return delivering && deliverer == std::this_thread::get_id(); }

  // Delivers the first event. Needs a queued event and nobody delivering; the
  // lock is not held while callbacks run.
  void DeliverOne(std::unique_lock<std::mutex>& lk) {
    const PrefixEvent ev = std::move(queue.front());
    queue.pop_front();
    delivering = true;
    deliverer = std::this_thread::get_id();
    const auto targets = subs;
    for (const auto& s : targets) {
      if (abandon) break;
      if (!s->active || ev.sequence <= s->since) continue;
      if (!s->filter.empty() && std::find(s->filter.begin(), s->filter.end(), ev.type) == s->filter.end()) continue;
      running = s.get();
      lk.unlock();
      try { s->callback(ev); } catch (...) { /* a callback failure must not corrupt the runtime */ }
      lk.lock();
      running = nullptr;
      cv.notify_all();
    }
    delivered = ev.sequence;
    delivering = false;
    cv.notify_all();
  }

  void Run() {
    std::unique_lock<std::mutex> lk(mtx);
    for (;;) {
      cv.wait(lk, [this] { return abandon || (!delivering && (stop || !queue.empty())); });
      if (abandon || queue.empty()) return;
      DeliverOne(lk);
    }
  }
};
}  // namespace

struct PrefixStore::Impl {
  Options opts;
  std::unique_ptr<PrefixIndex> index;
  // Shared with the threads that deliver, so that a store destroyed inside a
  // callback leaves them something to return to.
  std::shared_ptr<Hub> hub = std::make_shared<Hub>();
  std::thread dispatch_thread;
  std::mutex save_mtx;  // one save at a time, so an older state never lands last

  // Runtime aggregate statistics (observability only).
  std::atomic<std::uint64_t> total_lookups{0}, total_hits{0}, total_exact{0},
      total_partial{0}, total_reused_tokens{0}, total_attachments{0},
      total_retirements{0}, total_stale{0}, total_io_failures{0}, total_corrupt{0};

  explicit Impl(const Options& o) : opts(o) {
    IndexConfig icfg;
    icfg.ns = o.ns;
    icfg.default_compat = o.default_compat;
    icfg.segmentation = o.segmentation;
    icfg.capacity = o.capacity;
    icfg.eviction = o.eviction;
    index = std::make_unique<PrefixIndex>(icfg);
    // The index holds the effective policy (unset bounds replaced by the defaults).
    hub->max_backlog = o.max_event_backlog ? o.max_event_backlog : index->Capacity().max_event_backlog;
  }

  void Emit(EventType type, const PrefixId& id, std::string detail) {
    std::lock_guard<std::mutex> lk(hub->mtx);
    ++hub->seq;
    if (hub->subs.empty()) return;  // nobody to tell, now or later
    PrefixEvent ev;
    ev.type = type;
    ev.sequence = hub->seq;
    ev.timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count();
    ev.id = id;
    ev.detail = std::move(detail);
    if (!hub->queue.empty() && hub->queue.size() >= hub->max_backlog) {
      hub->queue.pop_front();
      ++hub->dropped;
    }
    hub->queue.push_back(std::move(ev));
    hub->cv.notify_all();
  }

  void Evicted(const std::vector<PrefixId>& ids) {
    for (const auto& id : ids) Emit(EventType::kEviction, id, "capacity");
  }

  // The events and counters of one insert, whatever asked for it.
  void Inserted(const PrefixRecord& rec, const InsertReport& rep) {
    Evicted(rep.evicted);
    if (rep.split) Emit(EventType::kBranchCreated, *rep.split, "split");
    if (rep.inserted) {
      Emit(EventType::kPrefixAdded, rec.id, "tokens=" + std::to_string(rec.token_count));
      for (const auto& s : rec.segments) Emit(EventType::kSegmentCreated, s.id, "off=" + std::to_string(s.token_offset));
    }
    if (rep.attached_refs) {
      total_attachments += rep.attached_refs;
      Emit(EventType::kStateReferenceAttached, rec.id, "count=" + std::to_string(rep.attached_refs));
    }
  }

  void Looked(const PrefixId& id, std::uint64_t matched, bool exact, const CompatibilityKey& c) {
    total_lookups += 1;
    if (matched == 0) {
      Emit(EventType::kMiss, PrefixId{}, "hash=" + c.IdentityHex());
      return;
    }
    total_hits += 1;
    total_reused_tokens += matched;
    (exact ? total_exact : total_partial) += 1;
    const std::string detail = "tok=" + std::to_string(matched);
    Emit(exact ? EventType::kExactHit : EventType::kLongestPrefixHit, id, detail);
    Emit(EventType::kPrefixMatched, id, detail);
  }

  void Rejected(const Error& e, const PrefixId& id) {
    if (e.code() != ErrorCode::kStaleGeneration) return;
    ++total_stale;
    Emit(EventType::kStaleAuthorityRejection, id, e.message());
  }
  void FileFailed(const Error& e) {
    if (e.code() == ErrorCode::kNotFound) return;  // nothing was saved there yet
    const bool corrupt = e.code() == ErrorCode::kCorruption;
    ++(corrupt ? total_corrupt : total_io_failures);
    Emit(corrupt ? EventType::kCorruptionRejection : EventType::kPersistenceFailure, PrefixId{}, e.ToString());
  }

  void StartDispatch() {
    dispatch_thread = std::thread([h = hub] { h->Run(); });
  }

  // Queued events are still delivered, except when a callback destroys the store.
  void StopDispatch() {
    const bool inside = [this] {
      std::lock_guard<std::mutex> lk(hub->mtx);
      hub->stop = true;
      if (hub->InCallback()) hub->abandon = true;
      return hub->abandon;
    }();
    hub->cv.notify_all();
    if (!dispatch_thread.joinable()) return;
    // The dispatch thread cannot wait for itself. It touches only the hub, which it
    // keeps alive, and ends when the callback returns.
    if (inside && dispatch_thread.get_id() == std::this_thread::get_id()) dispatch_thread.detach();
    else dispatch_thread.join();
  }
};

PrefixStore::PrefixStore(const Options& options) : impl_(std::make_unique<Impl>(options)) {
  impl_->StartDispatch();
}
PrefixStore::~PrefixStore() {
  if (impl_) impl_->StopDispatch();
}

const Namespace& PrefixStore::NamespaceName() const { return impl_->index->NamespaceName(); }
const CapacityPolicy& PrefixStore::Capacity() const { return impl_->index->Capacity(); }
const PrefixIndex& PrefixStore::Index() const { return *impl_->index; }
PrefixIndex& PrefixStore::Index() { return *impl_->index; }

Result<PrefixRecord> PrefixStore::Add(const CompatibilityKey& compat,
                                      const TokenSequence& tokens,
                                      const std::vector<StateReference>& refs,
                                      const std::string& provenance) {
  InsertReport rep;
  auto r = impl_->index->Insert(compat, tokens, refs, provenance, &rep);
  if (r.is_ok()) impl_->Inserted(r.value(), rep);
  else impl_->Evicted(rep.evicted);
  return r;
}

PrefixMatch PrefixStore::LongestPrefixMatch(const TokenSequence& request,
                                            const CompatibilityKey* compat) {
  const CompatibilityKey& c = Pick(impl_->opts.default_compat, compat);
  PrefixMatch m = impl_->index->LongestPrefixMatch(c, request);
  impl_->Looked(m.id(), m.matched_token_count(), m.exact(), c);
  return m;
}

PrefixMatch PrefixStore::ExactMatch(const TokenSequence& request,
                                    const CompatibilityKey* compat) {
  const CompatibilityKey& c = Pick(impl_->opts.default_compat, compat);
  PrefixMatch m = impl_->index->ExactMatch(c, request);
  impl_->Looked(m.id(), m.matched_token_count(), true, c);
  return m;
}

std::vector<PrefixMatch> PrefixStore::AllMatches(const TokenSequence& request,
                                                 const CompatibilityKey* compat) {
  const CompatibilityKey& c = Pick(impl_->opts.default_compat, compat);
  std::vector<PrefixMatch> v = impl_->index->AllMatches(c, request);
  if (v.empty()) impl_->Looked(PrefixId{}, 0, false, c);
  else impl_->Looked(v.back().id(), v.back().matched_token_count(), v.back().exact(), c);
  return v;
}

PrefixReusePlan PrefixStore::BuildReusePlan(const TokenSequence& request,
                                            const CompatibilityKey* compat,
                                            std::uint64_t* common_prefix_len) {
  const CompatibilityKey& c = Pick(impl_->opts.default_compat, compat);
  PrefixReusePlan plan;
  plan.request_token_count = request.size();
  plan.compatibility_reason = c.IdentityHex() + (c.IsOverPermissive() ? " (over-permissive)" : "");
  if (common_prefix_len) *common_prefix_len = 0;
  PrefixPath path;
  const std::vector<PrefixRecord> all = impl_->index->MatchedRecords(c, request, &path);
  if (all.empty()) {
    impl_->Looked(PrefixId{}, 0, false, c);
    plan.rejected_reasons.push_back("no reusable prefix in this compatibility tree");
    return plan;
  }
  const PrefixRecord& best = all.back();
  plan.matched = true;
  plan.matched_id = best.id;
  plan.matched_token_count = best.token_count;
  plan.matched_prefix = best.tokens;
  plan.unmatched_suffix.assign(request.begin() + static_cast<std::ptrdiff_t>(best.token_count), request.end());
  plan.exact_match = best.token_count == request.size();
  plan.confidence = static_cast<float>(best.token_count) / static_cast<float>(request.size());
  if (common_prefix_len) *common_prefix_len = best.token_count;
  for (const auto& ref : best.state_refs) {
    if (RefStale(ref)) plan.stale_refs.push_back(ref);
    else if (RefUsable(ref, c)) plan.usable_refs.push_back(ref);
    else plan.invalid_refs.push_back(ref);
  }
  for (const auto& e : path.edge_hex) {
    if (!plan.structural_path.empty()) plan.structural_path += "/";
    plan.structural_path += e;
  }
  // Candidates: all matches; the chosen longest is accepted.
  for (const auto& rec : all) {
    PrefixCandidate cand;
    cand.id = rec.id;
    cand.token_count = rec.token_count;
    cand.common_prefix_length = rec.token_count;
    cand.compat = c;
    for (const auto& ref : rec.state_refs) if (RefUsable(ref, c)) cand.refs.push_back(ref);
    cand.accepted = &rec == &best || !cand.refs.empty();
    if (!cand.accepted) {
      cand.rejection_reason = "shorter than chosen prefix and no usable attached state";
      plan.rejected_reasons.push_back(rec.id.ToString() + ": " + cand.rejection_reason);
    }
    plan.candidates.push_back(std::move(cand));
  }
  impl_->Looked(best.id, best.token_count, plan.exact_match, c);
  return plan;
}

std::uint64_t PrefixStore::CommonPrefixLength(const TokenSequence& a,
                                              const TokenSequence& b,
                                              const CompatibilityKey* compat) {
  const CompatibilityKey& c = Pick(impl_->opts.default_compat, compat);
  return impl_->index->CommonPrefixLength(c, a, b);
}

Result<PrefixRecord> PrefixStore::Get(const PrefixId& id) { return impl_->index->Get(id); }
Result<PrefixPath> PrefixStore::Path(const PrefixId& id) { return impl_->index->Path(id); }
Result<std::vector<PrefixRecord>> PrefixStore::Ancestors(const PrefixId& id) { return impl_->index->Ancestors(id); }
Result<std::vector<PrefixRecord>> PrefixStore::Descendants(const PrefixId& id) { return impl_->index->Descendants(id); }
Result<std::vector<PrefixRecord>> PrefixStore::Children(const PrefixId& id) { return impl_->index->Children(id); }
Result<std::vector<PrefixRecord>> PrefixStore::BranchPoints(const PrefixId& id) { return impl_->index->BranchPoints(id); }
Result<std::vector<PrefixRecord>> PrefixStore::CommonAncestors(const PrefixId& a, const PrefixId& b) { return impl_->index->CommonAncestors(a, b); }
Result<std::vector<PrefixSegment>> PrefixStore::Segments(const PrefixId& id) { return impl_->index->Segments(id); }
Result<PrefixStatistics> PrefixStore::Statistics(const PrefixId& id) { return impl_->index->Statistics(id); }

Result<PrefixRecord> PrefixStore::Slice(const PrefixId& id, std::uint64_t n) {
  InsertReport rep;
  auto r = impl_->index->Slice(id, n, &rep);
  if (r.is_ok()) impl_->Inserted(r.value(), rep); else impl_->Evicted(rep.evicted);
  return r;
}
Result<PrefixRecord> PrefixStore::Append(const PrefixId& id, const TokenSequence& suffix) {
  InsertReport rep;
  auto r = impl_->index->Append(id, suffix, &rep);
  if (r.is_ok()) impl_->Inserted(r.value(), rep); else impl_->Evicted(rep.evicted);
  return r;
}
Result<PrefixRecord> PrefixStore::Compose(const CompatibilityKey& compat, const std::vector<PrefixId>& pieces) {
  InsertReport rep;
  auto r = impl_->index->Compose(compat, pieces, &rep);
  if (r.is_ok()) impl_->Inserted(r.value(), rep); else impl_->Evicted(rep.evicted);
  if (r.is_ok() && rep.inserted) impl_->Emit(EventType::kBranchCreated, r.value().id, "compose");
  return r;
}
Result<PrefixRecord> PrefixStore::Fork(const PrefixId& id, const TokenSequence& suffix) {
  InsertReport rep;
  auto r = impl_->index->Fork(id, suffix, &rep);
  if (r.is_ok()) impl_->Inserted(r.value(), rep); else impl_->Evicted(rep.evicted);
  if (r.is_ok() && rep.inserted) impl_->Emit(EventType::kBranchCreated, r.value().id, "fork");
  return r;
}

Result<std::vector<StateReference>> PrefixStore::AttachState(const PrefixId& id,
                                                             const StateReference& ref) {
  std::vector<PrefixId> evicted;
  auto r = impl_->index->AttachState(id, ref, &evicted);
  impl_->Evicted(evicted);
  if (r.is_ok()) { ++impl_->total_attachments; impl_->Emit(EventType::kStateReferenceAttached, id, ref.ns + "/" + ref.object_id); }
  else impl_->Rejected(r.error(), id);
  return r;
}
Result<void> PrefixStore::RetireState(const PrefixId& id, const StateReference& ref) {
  auto r = impl_->index->RetireState(id, ref);
  if (r.is_ok()) { ++impl_->total_retirements; impl_->Emit(EventType::kStateReferenceRetired, id, ref.ns + "/" + ref.object_id); }
  else impl_->Rejected(r.error(), id);
  return r;
}
Result<void> PrefixStore::InvalidateStateByObject(const std::string& ns, const std::string& object_id) {
  std::size_t marked = 0;
  auto r = impl_->index->InvalidateStateByObject(ns, object_id, &marked);
  if (marked) impl_->Emit(EventType::kInvalidation, PrefixId{}, "object=" + ns + "/" + object_id + " attachments=" + std::to_string(marked));
  return r;
}

Result<void> PrefixStore::Invalidate(const PrefixId& id, bool subtree) {
  auto r = impl_->index->Invalidate(id, subtree);
  if (r.is_ok()) impl_->Emit(EventType::kInvalidation, id, subtree ? "subtree" : "single");
  return r;
}
Result<void> PrefixStore::InvalidateByCompat(const CompatibilityKey& compat) {
  auto r = impl_->index->InvalidateByCompat(compat);
  if (r.is_ok()) impl_->Emit(EventType::kInvalidation, PrefixId{}, "compat=" + compat.IdentityHex());
  return r;
}
Result<std::size_t> PrefixStore::Remove(const PrefixId& id, bool cascade) {
  auto r = impl_->index->Remove(id, cascade);
  if (r.is_ok()) impl_->Emit(EventType::kEviction, id, "removed=" + std::to_string(r.value()));
  return r;
}
Result<std::vector<PrefixId>> PrefixStore::Evict(std::size_t target_count) {
  auto r = impl_->index->Evict(target_count);
  if (r.is_ok()) for (const auto& id : r.value()) impl_->Emit(EventType::kEviction, id, "requested");
  return r;
}

std::uint64_t PrefixStore::PrefixCount() const { return impl_->index->PrefixCount(); }
std::uint64_t PrefixStore::NodeCount() const { return impl_->index->NodeCount(); }
std::uint64_t PrefixStore::SegmentCount() const { return impl_->index->SegmentCount(); }
std::uint64_t PrefixStore::ReferenceCount() const { return impl_->index->ReferenceCount(); }
std::uint64_t PrefixStore::TokenFootprintBytes() const { return impl_->index->TokenFootprintBytes(); }
std::uint64_t PrefixStore::PrefixTokens() const { return impl_->index->PrefixTokens(); }

RuntimeStatistics PrefixStore::RuntimeStats() const {
  RuntimeStatistics st;
  st.prefix_count = impl_->index->PrefixCount();
  st.segment_count = impl_->index->SegmentCount();
  st.node_count = impl_->index->NodeCount();
  st.state_reference_count = impl_->index->ReferenceCount();
  st.token_index_footprint_bytes = impl_->index->TokenFootprintBytes();
  st.total_lookups = impl_->total_lookups.load();
  st.total_hits = impl_->total_hits.load();
  st.total_exact_hits = impl_->total_exact.load();
  st.total_partial_hits = impl_->total_partial.load();
  st.total_reused_tokens = impl_->total_reused_tokens.load();
  st.total_reference_attachments = impl_->total_attachments.load();
  st.total_reference_retirements = impl_->total_retirements.load();
  st.total_invalidations = impl_->index->InvalidationCount();
  st.total_evictions = impl_->index->EvictionCount();
  st.total_stale_authority_rejections = impl_->total_stale.load();
  st.total_persistence_failures = impl_->total_io_failures.load();
  st.total_corruption_rejections = impl_->total_corrupt.load();
  {
    std::lock_guard<std::mutex> lk(impl_->hub->mtx);
    st.total_events_dropped = impl_->hub->dropped;
  }
  return st;
}

Result<std::vector<PrefixRecord>> PrefixStore::ListAll() { return impl_->index->ListAll(); }
PrefixSnapshot PrefixStore::Snapshot(const CompatibilityKey* compat_filter) { return impl_->index->Snapshot(compat_filter); }
std::string PrefixStore::DebugDump() const { return impl_->index->DebugDump(); }

Result<void> PrefixStore::SaveToFile(const std::string& path) {
  std::lock_guard<std::mutex> lk(impl_->save_mtx);
  const std::string blob = impl_->index->SerializeBinary();
  Result<void> r;
  if (blob.size() > impl_->index->Capacity().max_serialized_object_bytes)
    r = Result<void>::Err(Error{ErrorCode::kCapacityExceeded, "serialized index exceeds max_serialized_object_bytes"});
  else
    r = pf_internal::WriteFileAtomic(path, blob);
  if (r.is_err()) impl_->FileFailed(r.error());
  return r;
}
Result<std::size_t> PrefixStore::LoadFromFile(const std::string& path) {
  std::string blob;
  auto r = pf_internal::ReadFile(path, blob, impl_->index->Capacity().max_serialized_object_bytes);
  if (r.is_err()) {
    impl_->FileFailed(r.error());
    return Result<std::size_t>::Err(r.error());
  }
  auto res = impl_->index->DeserializeBinary(blob, nullptr);
  if (res.is_ok()) impl_->Emit(EventType::kRecovery, PrefixId{}, "prefixes=" + std::to_string(res.value()));
  else impl_->FileFailed(res.error());
  return res;
}

// --- events ---
void PrefixStore::Report(EventType type, const std::string& detail) {
  if (type == EventType::kStaleAuthorityRejection) ++impl_->total_stale;
  impl_->Emit(type, PrefixId{}, detail);
}
Result<PrefixStore::SubscriptionHandle> PrefixStore::Subscribe(
    std::function<void(const PrefixEvent&)> cb, std::vector<EventType> filter) {
  if (!cb) return Result<SubscriptionHandle>::Err(Error{ErrorCode::kInvalidArgument, "null callback"});
  auto& h = impl_->hub;
  std::lock_guard<std::mutex> lk(h->mtx);
  if (h->subs.size() >= impl_->index->Capacity().max_subscriptions)
    return Result<SubscriptionHandle>::Err(Error{ErrorCode::kCapacityExceeded, "subscription limit"});
  auto s = std::make_shared<Hub::Sub>();
  s->id = h->next_sub++;
  s->since = h->seq;
  s->callback = std::move(cb);
  s->filter = std::move(filter);
  h->subs.push_back(s);
  return Result<SubscriptionHandle>::Ok(SubscriptionHandle{s->id});
}
void PrefixStore::Unsubscribe(std::uint64_t id) {
  const std::shared_ptr<Hub> h = impl_->hub;
  std::unique_lock<std::mutex> lk(h->mtx);
  auto it = std::find_if(h->subs.begin(), h->subs.end(), [&](const auto& s) { return s->id == id; });
  if (it == h->subs.end()) return;
  const std::shared_ptr<Hub::Sub> s = *it;
  h->subs.erase(it);
  s->active = false;
  if (!h->InCallback()) h->cv.wait(lk, [&] { return h->running != s.get(); });
}
void PrefixStore::DrainEvents() {
  const std::shared_ptr<Hub> h = impl_->hub;
  std::unique_lock<std::mutex> lk(h->mtx);
  if (h->InCallback()) return;
  const std::uint64_t until = h->seq;
  auto seen = [&] { return h->abandon || h->delivered >= until || (h->queue.empty() && !h->delivering); };
  while (!seen()) {
    if (!h->delivering) h->DeliverOne(lk);
    else h->cv.wait(lk, [&] { return seen() || !h->delivering; });
  }
}

}  // namespace prefix_fabric

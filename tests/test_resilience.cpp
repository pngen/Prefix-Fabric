// Prefix Fabric - bounds, eviction, events and files.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "test_util.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "prefix_fabric/compatibility.hpp"
#include "prefix_fabric/index.hpp"
#include "prefix_fabric/store.hpp"

using namespace prefix_fabric;

namespace {

CompatibilityKey Key() {
  CompatibilityKey c;
  c.model = "m";
  c.tokenizer = "t";
  c.vocabulary = "v";
  return c;
}

PrefixStore::Options Opts() {
  PrefixStore::Options o;
  o.ns = "res";
  o.default_compat = Key();
  o.segmentation.policy = SegmentationPolicy::kSingle;
  o.capacity = CapacityPolicy::Defaults();
  return o;
}

StateReference Ref(const std::string& object, Generation gen = 1) {
  StateReference ref;
  ref.ns = "kv";
  ref.object_id = object;
  ref.generation = gen;
  ref.type = StateReference::Type::kKvFabric;
  ref.compatibility = Key();
  return ref;
}

template <typename T>
bool Is(const Result<T>& r, ErrorCode code) { return r.is_err() && r.error().code() == code; }

std::int64_t WallNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Everything a store reports, for looking at afterwards.
struct Recorder {
  std::mutex m;
  std::vector<PrefixEvent> events;
  explicit Recorder(PrefixStore& s) {
    (void)s.Subscribe([this](const PrefixEvent& e) { std::lock_guard<std::mutex> lk(m); events.push_back(e); });
  }
  std::size_t Count(EventType t) {
    std::lock_guard<std::mutex> lk(m);
    std::size_t n = 0;
    for (const auto& e : events) n += e.type == t;
    return n;
  }
};

}  // namespace

// --- identity ---
PF_TEST(Identity_ExtraOrderDoesNotMatter) {
  CompatibilityKey a = Key(), b = Key();
  a.extra = {{"quant", "q8"}, {"rope", "1"}};
  b.extra = {{"rope", "1"}, {"quant", "q8"}};
  CHECK(a.Identity() == b.Identity());
  CHECK(a == b);
  CHECK(!(a < b) && !(b < a));
  PrefixStore s(Opts());
  CHECK(s.Add(a, {1, 2, 3}).is_ok());
  CHECK(s.ExactMatch({1, 2, 3}, &b).is_matched());
}

PF_TEST(Identity_DifferentKeysNeverShareOne) {
  CompatibilityKey a, b;
  a.model = "m|tokenizer=x";
  b.model = "m";
  b.tokenizer = "x|tokenizer=";
  CHECK(a.Identity() != b.Identity());
  CompatibilityKey c = Key(), d = Key();
  c.extra = {{"a:b", "c"}};
  d.extra = {{"a", "b:c"}};
  CHECK(c != d);
  CHECK(c.Identity() != d.Identity());
  PrefixStore s(Opts());
  CHECK(s.Add(c, {1, 2, 3}).is_ok());
  CHECK(!s.ExactMatch({1, 2, 3}, &d).is_matched());
  // The two parts of a reference as well.
  StateReference x = Ref("b#c"), y = Ref("c");
  x.ns = "a";
  y.ns = "a#b";
  CHECK(x.Key() != y.Key());
}

// --- inserts ---
PF_TEST(Insert_WithoutTokensIsRefused) {
  PrefixStore s(Opts());
  CHECK(Is(s.Add(Key(), {}), ErrorCode::kInvalidArgument));
  CHECK_EQ(s.PrefixCount(), 0u);
}

PF_TEST(Append_NothingChangesNothing) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1, 2, 3});
  CHECK(a.is_ok());
  auto b = s.Append(a.value().id, {});
  CHECK(b.is_ok());
  if (b.is_ok()) { CHECK(b.value().id == a.value().id); CHECK_EQ(b.value().generation, a.value().generation); }
}

PF_TEST(Insert_MalformedReferenceIsRefused) {
  PrefixStore s(Opts());
  CHECK(Is(s.Add(Key(), {1, 2}, {Ref("")}), ErrorCode::kInvalidArgument));
  StateReference odd = Ref("a");
  odd.type = static_cast<StateReference::Type>(77);
  CHECK(Is(s.Add(Key(), {1, 2}, {odd}), ErrorCode::kInvalidArgument));
  CHECK_EQ(s.PrefixCount(), 0u);
  auto rec = s.Add(Key(), {1, 2});
  CHECK(rec.is_ok());
  CHECK(Is(s.AttachState(rec.value().id, odd), ErrorCode::kInvalidArgument));
}

PF_TEST(Insert_TakesOnlyWhatAFileCanHold) {
  // A provenance the reader refuses must not get into a file.
  const std::string path = "pf_res_text.pfx";
  PrefixStore s(Opts());
  CHECK(s.Add(Key(), {1, 2}).is_ok());
  const auto big = s.Add(Key(), {3, 4}, {}, std::string((1u << 20) + 1, 'x'));
  CHECK(big.is_err());
  CHECK(s.SaveToFile(path).is_ok());
  PrefixStore back(Opts());
  CHECK(back.LoadFromFile(path).is_ok());
  std::remove(path.c_str());
}

PF_TEST(Record_ParentIsAPrefix) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1, 2});
  auto b = s.Add(Key(), {1, 2, 3});
  CHECK(a.is_ok() && b.is_ok());
  CHECK(!s.Get(a.value().id).value().parent.has_value());
  const auto parent = s.Get(b.value().id).value().parent;
  CHECK(parent && *parent == a.value().id);
}

// --- references ---
PF_TEST(Retire_OnlyWhatIsAttached) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1, 2, 3}, {Ref("a", 5)});
  CHECK(a.is_ok());
  const PrefixId id = a.value().id;
  CHECK(Is(s.RetireState(id, Ref("other")), ErrorCode::kNotFound));
  CHECK(Is(s.RetireState(id, Ref("a", 4)), ErrorCode::kStaleGeneration));
  CHECK_EQ(s.ReferenceCount(), 1u);
  CHECK(s.RetireState(id, Ref("a", 5)).is_ok());
  CHECK(Is(s.RetireState(id, Ref("a", 5)), ErrorCode::kNotFound));
  CHECK_EQ(s.ReferenceCount(), 0u);
  CHECK_EQ(s.RuntimeStats().total_reference_retirements, 1u);
}

PF_TEST(Attach_NotToAnInvalidatedPrefix) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1, 2, 3});
  CHECK(a.is_ok());
  CHECK(s.Invalidate(a.value().id).is_ok());
  CHECK(Is(s.AttachState(a.value().id, Ref("a")), ErrorCode::kInvalidState));
}

// --- eviction ---
PF_TEST(Evict_CompositeWeighsUseAgainstAge) {
  PrefixStore::Options o = Opts();
  o.eviction.policy = EvictionPolicy::kComposite;
  PrefixStore s(o);
  auto used = s.Add(Key(), {1, 1});
  for (int i = 0; i < 100; ++i) (void)s.LongestPrefixMatch({1, 1});
  auto idle = s.Add(Key(), {2, 2});
  auto fresh = s.Add(Key(), {3, 3});
  CHECK(used.is_ok() && idle.is_ok() && fresh.is_ok());
  auto gone = s.Evict(1);
  CHECK(gone.is_ok() && gone.value().size() == 1);
  if (gone.is_ok() && gone.value().size() == 1) CHECK(gone.value()[0] == idle.value().id);
}

PF_TEST(Evict_ConfiguredMaximumHolds) {
  PrefixStore::Options o = Opts();
  o.eviction.auto_evict = true;
  o.eviction.max_prefixes = 4;
  PrefixStore s(o);
  for (TokenId i = 0; i < 40; ++i) {
    CHECK(s.Add(Key(), {i, i}).is_ok());
    CHECK(s.PrefixCount() <= 4);
  }
  CHECK_EQ(s.RuntimeStats().total_evictions, 36u);
}

PF_TEST(Evict_AncestorProtectionIsAnOption) {
  for (const bool protect : {true, false}) {
    PrefixStore::Options o = Opts();
    o.eviction.policy = EvictionPolicy::kLruRecency;
    o.eviction.protect_ancestors_of_live_descendants = protect;
    PrefixStore s(o);
    auto a = s.Add(Key(), {1, 2});
    auto b = s.Add(Key(), {1, 2, 3});
    CHECK(a.is_ok() && b.is_ok());
    (void)s.ExactMatch({1, 2, 3});
    auto gone = s.Evict(1);
    CHECK(gone.is_ok());
    if (gone.is_err()) return;
    CHECK_EQ(gone.value().size(), protect ? 1u : 2u);  // with its descendant
    CHECK_EQ(s.PrefixCount(), protect ? 1u : 0u);
  }
}

PF_TEST(Evict_NothingForWhatCannotFit) {
  PrefixStore::Options o = Opts();
  o.eviction.auto_evict = true;
  o.capacity.max_token_index_footprint = 64 * sizeof(TokenId);
  PrefixStore s(o);
  for (TokenId i = 0; i < 8; ++i) CHECK(s.Add(Key(), {i, i, i, i}).is_ok());
  CHECK(Is(s.Add(Key(), TokenSequence(65, 9)), ErrorCode::kCapacityExceeded));
  CHECK_EQ(s.PrefixCount(), 8u);
}

PF_TEST(Evict_MakesRoomForABranch) {
  // Next to a stored prefix the new one needs a common part as well. When the stored
  // one makes room, it does not.
  PrefixStore::Options o = Opts();
  o.eviction.auto_evict = true;
  o.eviction.max_prefixes = 1;
  PrefixStore s(o);
  CHECK(s.Add(Key(), {1, 2, 3}).is_ok());
  CHECK(s.Add(Key(), {1, 2, 4}).is_ok());
  CHECK_EQ(s.PrefixCount(), 1u);
  CHECK(s.ExactMatch({1, 2, 4}).is_matched());
  // The same under the token bound, and what fits beside it stays.
  PrefixStore::Options b = Opts();
  b.eviction.auto_evict = true;
  b.eviction.policy = EvictionPolicy::kLruRecency;
  b.capacity.max_token_index_footprint = 4 * sizeof(TokenId);
  PrefixStore t(b);
  CHECK(t.Add(Key(), {1, 2, 3}).is_ok());
  CHECK(t.Add(Key(), {9}).is_ok());
  CHECK(t.Add(Key(), {1, 2, 4}).is_ok());
  CHECK(t.ExactMatch({1, 2, 4}).is_matched());
  CHECK(t.ExactMatch({9}).is_matched());
}

PF_TEST(Evict_NothingForAReferenceThatCannotFit) {
  PrefixStore::Options o = Opts();
  o.eviction.auto_evict = true;
  o.capacity.max_state_references = 1;
  PrefixStore s(o);
  auto a = s.Add(Key(), {1}, {Ref("a")});
  CHECK(a.is_ok());
  CHECK(s.Add(Key(), {2}).is_ok());
  CHECK(s.Add(Key(), {3}).is_ok());
  // The one reference there is room for is on the prefix itself, which stays.
  CHECK(Is(s.AttachState(a.value().id, Ref("b")), ErrorCode::kCapacityExceeded));
  CHECK(Is(s.Add(Key(), {1}, {Ref("b")}), ErrorCode::kCapacityExceeded));
  CHECK_EQ(s.PrefixCount(), 3u);
  // For another prefix it makes room.
  CHECK(s.Add(Key(), {2}, {Ref("b")}).is_ok());
  CHECK_EQ(s.PrefixCount(), 2u);
}

PF_TEST(Remove_CountsEveryPrefix) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1});
  CHECK(s.Add(Key(), {1, 2}).is_ok());
  CHECK(s.Add(Key(), {1, 2, 3}).is_ok());
  auto n = s.Remove(a.value().id, true);
  CHECK(n.is_ok() && n.value() == 3);
  CHECK_EQ(s.RuntimeStats().total_evictions, 3u);
  CHECK_EQ(s.PrefixCount(), 0u);
}

PF_TEST(Index_DeepChain) {
  // One prefix below the other: nothing may recurse per level. The time grows with
  // the square of the depth, so unoptimised builds use a shorter chain.
  const std::string path = "pf_res_deep.pfx";
#ifdef NDEBUG
  constexpr TokenId depth = 4000;
#else
  constexpr TokenId depth = 1000;
#endif
  PrefixStore::Options o = Opts();
  {
    PrefixStore s(o);
    TokenSequence t;
    for (TokenId i = 0; i < depth; ++i) { t.push_back(i); if (s.Add(Key(), t).is_err()) { CHECK(false); return; } }
    CHECK(!s.DebugDump().empty());
    CHECK(s.SaveToFile(path).is_ok());
    PrefixStore back(o);
    CHECK(back.LoadFromFile(path).is_ok());
    CHECK_EQ(back.PrefixCount(), depth);
    CHECK_EQ(back.Descendants(back.Ancestors(s.ExactMatch(t).id()).value().front().id).value().size(), depth - 1);
    CHECK(back.Remove(back.ExactMatch({0}).id(), true).value() == depth);
  }
  std::remove(path.c_str());
}

// --- snapshots ---
PF_TEST(Snapshot_HasANumberAndATime) {
  PrefixStore s(Opts());
  CHECK(s.Add(Key(), {1, 2}).is_ok());
  const std::int64_t before = WallNs();
  const auto a = s.Snapshot();
  const auto b = s.Snapshot();
  CHECK(b.sequence > a.sequence);
  CHECK(a.captured_at_ns >= before - 1'000'000'000 && a.captured_at_ns <= WallNs() + 1'000'000'000);
}

// --- events and counters ---
PF_TEST(Events_CarryTheTime) {
  PrefixStore s(Opts());
  Recorder rec(s);
  const std::int64_t before = WallNs();
  CHECK(s.Add(Key(), {1, 2}).is_ok());
  s.DrainEvents();
  std::lock_guard<std::mutex> lk(rec.m);
  CHECK(!rec.events.empty());
  if (!rec.events.empty()) CHECK(rec.events[0].timestamp_ns >= before - 1'000'000'000 && rec.events[0].timestamp_ns <= WallNs() + 1'000'000'000);
}

PF_TEST(Events_TellWhatHappened) {
  PrefixStore s(Opts());
  Recorder rec(s);
  auto a = s.Add(Key(), {1, 2, 3, 4});
  CHECK(a.is_ok());
  CHECK(s.Append(a.value().id, {5}).is_ok());
  CHECK(s.Slice(a.value().id, 2).is_ok());
  s.DrainEvents();
  CHECK_EQ(rec.Count(EventType::kPrefixAdded), 3u);
  CHECK(s.Add(Key(), {1, 2, 3, 4}).is_ok());  // known already
  s.DrainEvents();
  CHECK_EQ(rec.Count(EventType::kPrefixAdded), 3u);
  CHECK(s.Evict(1).is_ok());
  CHECK(s.InvalidateByCompat(Key()).is_ok());
  s.DrainEvents();
  CHECK_EQ(rec.Count(EventType::kEviction), 1u);
  CHECK_EQ(rec.Count(EventType::kInvalidation), 1u);
}

PF_TEST(Counters_FollowTheOperations) {
  PrefixStore s(Opts());
  auto a = s.Add(Key(), {1, 2, 3}, {Ref("a", 3)});
  auto b = s.Add(Key(), {1, 2, 3, 4});
  CHECK(a.is_ok() && b.is_ok());
  CHECK(s.Add(Key(), {1, 2, 3}, {Ref("a", 3), Ref("b")}).is_ok());
  CHECK(s.AttachState(a.value().id, Ref("a", 1)).is_err());
  CHECK(s.Invalidate(a.value().id, true).is_ok());
  CHECK(s.LoadFromFile("pf_res_no_such_dir/x").is_err());
  CHECK(s.SaveToFile("pf_res_no_such_dir/x").is_err());
  const auto st = s.RuntimeStats();
  CHECK_EQ(st.total_invalidations, 2u);
  CHECK_EQ(st.total_stale_authority_rejections, 1u);
  CHECK_EQ(st.total_persistence_failures, 1u);
}

PF_TEST(Unsubscribe_WaitsForTheCallback) {
  PrefixStore s(Opts());
  std::atomic<bool> inside{false}, freed{false}, late{false};
  auto h = s.Subscribe([&](const PrefixEvent&) {
    inside = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    if (freed.load()) late = true;
  });
  CHECK(h.is_ok());
  CHECK(s.Add(Key(), {1, 2}).is_ok());
  while (!inside.load()) std::this_thread::yield();
  s.Unsubscribe(h.value().id);
  freed = true;  // the owner would now destroy what the callback uses
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  CHECK(!late.load());
}

PF_TEST(Drain_WaitsForTheDelivery) {
  PrefixStore s(Opts());
  std::atomic<int> seen{0};
  auto h = s.Subscribe([&](const PrefixEvent&) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); ++seen; }, {EventType::kPrefixAdded});
  CHECK(h.is_ok());
  for (int round = 1; round <= 10; ++round) {
    CHECK(s.Add(Key(), {static_cast<TokenId>(round)}).is_ok());
    s.DrainEvents();
    CHECK_EQ(seen.load(), round);
  }
}

PF_TEST(Store_MayBeDestroyedInACallback) {
  auto s = std::make_unique<PrefixStore>(Opts());
  std::atomic<bool> gone{false};
  std::atomic<PrefixStore*> raw{s.get()};
  auto h = s->Subscribe([&](const PrefixEvent&) {
    if (raw.exchange(nullptr)) { s.reset(); gone = true; }
  });
  CHECK(h.is_ok());
  PrefixStore* p = s.get();
  CHECK(p->Add(Key(), {1, 2}).is_ok());
  for (int i = 0; i < 5000 && !gone.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(gone.load());
}

PF_TEST(Store_DroppedEventsAreOld) {
  PrefixStore::Options o = Opts();
  o.max_event_backlog = 4;
  PrefixStore s(o);
  std::atomic<bool> go{false};
  std::mutex m;
  std::vector<PrefixId> seen;
  auto h = s.Subscribe([&](const PrefixEvent& e) {
    while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::lock_guard<std::mutex> lk(m);
    seen.push_back(e.id);
  }, {EventType::kPrefixAdded});
  CHECK(h.is_ok());
  PrefixId last;
  for (TokenId i = 0; i < 50; ++i) last = s.Add(Key(), {i}).value().id;
  go = true;
  s.DrainEvents();
  std::lock_guard<std::mutex> lk(m);
  CHECK(!seen.empty() && seen.size() < 50);
}

// --- files ---
PF_TEST(Index_BytesAfterTheEndAreRefused) {
  IndexConfig c;
  c.ns = "res";
  PrefixIndex a(c), b(c);
  CHECK(a.Insert(Key(), {1, 2, 3}, {}, "").is_ok());
  std::string bytes = a.SerializeBinary();
  CHECK(b.DeserializeBinary(bytes, nullptr).is_ok());
  CHECK(b.DeserializeBinary(bytes + "tail", nullptr).is_err());
  CHECK_EQ(b.PrefixCount(), 1u);
}

PF_TEST(Load_MissingFileIsNotFound) {
  PrefixStore s(Opts());
  CHECK(Is(s.LoadFromFile("pf_res_missing.pfx"), ErrorCode::kNotFound));
}

PF_TEST(Save_ManyAtOnce) {
  // Every state on disk is a whole one, and no temporary file stays behind.
  const std::filesystem::path dir = "pf_res_many";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directory(dir);
  const std::string path = (dir / "state.pfx").string();
  std::atomic<int> failed{0};
  std::atomic<bool> done{false};
  std::vector<std::thread> ts;
  for (TokenId t = 0; t < 4; ++t)
    ts.emplace_back([&, t] {
      PrefixStore s(Opts());
      for (TokenId i = 0; i < 20; ++i) {
        (void)s.Add(Key(), {t, i, 7});
        if (s.SaveToFile(path).is_err()) ++failed;
      }
    });
  std::thread reader([&] {
    while (!done.load()) {
      PrefixStore s(Opts());
      auto r = s.LoadFromFile(path);
      if (r.is_err() && r.error().code() != ErrorCode::kNotFound) ++failed;
    }
  });
  for (auto& t : ts) t.join();
  done = true;
  reader.join();
  CHECK_EQ(failed.load(), 0);
  std::size_t files = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) { (void)e; ++files; }
  CHECK_EQ(files, 1u);
  std::filesystem::remove_all(dir);
}

PF_TEST(Save_NewestStateStays) {
  // A save that was answered holds what was stored before it, also when others that
  // began earlier end later.
  const std::string path = "pf_res_newest.pfx";
  PrefixStore s(Opts());
  int lost = 0;
  std::atomic<int> failed{0};
  for (TokenId i = 0; i < 40; ++i) {
    std::atomic<int> started{0};
    std::vector<std::thread> older;
    for (int t = 0; t < 4; ++t) older.emplace_back([&] { ++started; if (s.SaveToFile(path).is_err()) ++failed; });
    while (started.load() < 4) std::this_thread::yield();
    CHECK(s.Add(Key(), {i}).is_ok());
    CHECK(s.SaveToFile(path).is_ok());
    for (auto& t : older) t.join();
    PrefixStore back(Opts());
    CHECK(back.LoadFromFile(path).is_ok());
    if (!back.ExactMatch({i}).is_matched()) ++lost;
  }
  CHECK_EQ(lost, 0);
  CHECK_EQ(failed.load(), 0);
  std::remove(path.c_str());
}

PF_TEST(Save_FailureLeavesNothingBehind) {
  const std::filesystem::path dir = "pf_res_dir";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "state.pfx" / "inner");  // a folder has the name
  PrefixStore s(Opts());
  CHECK(s.Add(Key(), {1}).is_ok());
  CHECK(s.SaveToFile((dir / "state.pfx").string()).is_err());
  std::size_t entries = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) { (void)e; ++entries; }
  CHECK_EQ(entries, 1u);
  std::filesystem::remove_all(dir);
}

#ifdef _WIN32
PF_TEST(Save_WaitsForAReader) {
  // Another program has the file open for a moment (a virus scanner, a backup).
  const std::string path = "pf_res_open.pfx";
  PrefixStore s(Opts());
  CHECK(s.Add(Key(), {1}).is_ok());
  CHECK(s.SaveToFile(path).is_ok());
  auto reader = std::make_unique<std::ifstream>(path, std::ios::binary);
  CHECK(reader->is_open());
  std::thread closer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); reader.reset(); });
  CHECK(s.SaveToFile(path).is_ok());
  closer.join();
  std::remove(path.c_str());
}
#endif

int main(int argc, char** argv) { return pftest::RunAll(argc, argv); }

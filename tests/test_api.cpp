// Prefix Fabric - segmentation boundaries, insert reports, remote directory calls.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "test_util.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "prefix_fabric/client.hpp"
#include "prefix_fabric/coordinator.hpp"
#include "prefix_fabric/net.hpp"
#include "prefix_fabric/protocol.hpp"
#include "prefix_fabric/store.hpp"

using namespace prefix_fabric;

namespace {
CompatibilityKey Key() {
  CompatibilityKey c;
  c.model = "m";
  c.tokenizer = "t";
  return c;
}
StateReference Ref(const char* object) {
  StateReference ref;
  ref.ns = "kv";
  ref.object_id = object;
  ref.generation = 1;
  ref.compatibility = Key();
  return ref;
}
}  // namespace

PF_TEST(Segmentation_CallerBoundaries) {
  PrefixStore::Options o;
  o.segmentation.policy = SegmentationPolicy::kCaller;
  o.segmentation.boundaries = {2, 5, 100};
  PrefixStore s(o);
  auto r = s.Add(Key(), {1, 2, 3, 4, 5, 6, 7});
  CHECK(r.is_ok());
  auto segs = s.Segments(r.value().id);
  CHECK(segs.is_ok() && segs.value().size() == 3);
  if (segs.is_err() || segs.value().size() != 3) return;
  CHECK_EQ(segs.value()[1].token_offset, 2u);
  CHECK_EQ(segs.value()[2].token_offset, 5u);
  CHECK_EQ(segs.value()[2].token_count, 2u);
  auto same = s.Add(Key(), {1, 2, 3, 4, 5, 9});  // a common start is cut alike
  CHECK(same.is_ok());
  auto cut = s.Segments(same.value().id);
  CHECK(cut.is_ok() && cut.value().size() == 3);
  if (cut.is_err() || cut.value().size() != 3) return;
  CHECK(cut.value()[1].token_offset == 2 && cut.value()[1].token_count == 3);
}

PF_TEST(Insert_ReportsWhatItChanged) {
  IndexConfig c;
  c.eviction.auto_evict = true;
  c.eviction.max_prefixes = 2;
  c.eviction.policy = EvictionPolicy::kLruRecency;
  PrefixIndex index(c);
  InsertReport rep;
  auto a = index.Insert(Key(), {1}, {}, "", &rep);
  CHECK(a.is_ok() && rep.inserted && rep.evicted.empty());
  CHECK(index.Insert(Key(), {2}, {}, "").is_ok());
  rep = {};
  CHECK(index.Insert(Key(), {3}, {Ref("a")}, "", &rep).is_ok());
  CHECK(rep.inserted && rep.attached_refs == 1);
  CHECK(rep.evicted.size() == 1 && rep.evicted[0] == a.value().id);
  rep = {};
  CHECK(index.Insert(Key(), {3}, {}, "", &rep).is_ok());
  CHECK(!rep.inserted && rep.attached_refs == 0);
}

PF_TEST(Snapshot_Size) {
  PrefixStore s(PrefixStore::Options{});
  const auto empty = s.Snapshot().SizeBytesApprox();
  CHECK(s.Add(Key(), TokenSequence(1000, 1)).is_ok());
  CHECK(s.Snapshot().SizeBytesApprox() >= empty + 1000 * sizeof(TokenId));
}

PF_TEST(Events_DroppedAreCounted) {
  PrefixStore::Options o;
  o.max_event_backlog = 2;
  PrefixStore s(o);
  std::atomic<bool> go{false};
  auto h = s.Subscribe([&](const PrefixEvent&) { while (!go.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); });
  CHECK(h.is_ok());
  for (TokenId i = 0; i < 20; ++i) CHECK(s.Add(Key(), {i}).is_ok());
  CHECK(s.RuntimeStats().total_events_dropped > 0);
  go = true;
}

PF_TEST(Client_DirectoryCalls) {
  PrefixCoordinator::Options co;
  co.default_compat = Key();
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient::Options o;
  o.host = "127.0.0.1";
  o.port = port.value();
  PrefixClient c(o);
  CHECK(c.Connect("boot-1").is_ok());
  auto a = c.Publish(Key(), {1, 2}, {Ref("a")});
  auto b = c.Publish(Key(), {3, 4});
  CHECK(a.is_ok() && b.is_ok());
  if (a.is_err() || b.is_err()) return;
  auto ids = c.List();
  CHECK(ids.is_ok() && ids.value().size() == 2);
  auto m = c.ExactMatch({1, 2}, Key());
  CHECK(m.is_ok() && m.value().state_refs().size() == 1);
  CHECK(c.RetireState(a.value().id, Ref("a")).is_ok());
  auto again = c.RetireState(a.value().id, Ref("a"));
  CHECK(again.is_err() && again.error().code() == ErrorCode::kNotFound);
  auto st = c.Stats();
  CHECK(st.is_ok() && st.value().prefix_count == 2 && st.value().total_reference_retirements == 1);
}

PF_TEST(Coordinator_ConnectionLimit) {
  PrefixCoordinator::Options co;
  co.max_connections = 2;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient::Options o;
  o.host = "127.0.0.1";
  o.port = port.value();
  PrefixClient a(o), b(o), c(o);
  CHECK(a.Connect("a").is_ok());
  CHECK(b.Connect("b").is_ok());
  CHECK(c.Connect("c").is_err());
  CHECK(a.Heartbeat().is_ok());
  a.Close();
  bool in = false;
  for (int i = 0; i < 200 && !in; ++i) { in = c.Connect("c").is_ok(); if (!in) std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
  CHECK(in);
}

PF_TEST(Net_CancelEndsAWait) {
  TcpListener listener;
  auto port = listener.Listen("127.0.0.1", 0);
  CHECK(port.is_ok());
  if (port.is_err()) return;
  std::atomic<bool> cancel{false};
  TcpConnection c;
  c.SetCancel(&cancel);
  CHECK(c.Connect("127.0.0.1", port.value()).is_ok());
  std::thread t([&] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); cancel = true; });
  CHECK(c.RecvFrame(64).is_err());
  t.join();
  CHECK(listener.Accept(0).is_ok());
  auto none = listener.Accept(50);
  CHECK(none.is_err() && none.error().code() == ErrorCode::kNetworkTimeout);
}

int main(int argc, char** argv) { return pftest::RunAll(argc, argv); }

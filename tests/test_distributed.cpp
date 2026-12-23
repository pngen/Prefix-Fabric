// Prefix Fabric - multiprocess distributed validation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "test_util.hpp"
#ifdef _WIN32
#include "process.hpp"
#endif
#include "prefix_fabric/client.hpp"
#include "prefix_fabric/coordinator.hpp"
#include "prefix_fabric/net.hpp"
#include "prefix_fabric/node.hpp"
#include "prefix_fabric/protocol.hpp"

using namespace prefix_fabric;

namespace {

using Clock = std::chrono::steady_clock;

CompatibilityKey Key(const char* model = "m") {
  CompatibilityKey k;
  k.model = model;
  k.tokenizer = "t";
  k.vocabulary = "v";
  return k;
}

PrefixCoordinator::Options Local() {
  PrefixCoordinator::Options o;
  o.ns = "dist";
  o.default_compat = Key();
  o.listen_port = 0;
  return o;
}

PrefixClient::Options To(std::uint16_t port, int timeout_ms = 5000) {
  PrefixClient::Options o;
  o.host = "127.0.0.1";
  o.port = port;
  o.timeout_ms = timeout_ms;
  return o;
}

StateReference Ref(const char* object, Generation gen = 1) {
  StateReference ref;
  ref.ns = "kv";
  ref.object_id = object;
  ref.generation = gen;
  ref.type = StateReference::Type::kKvFabric;
  ref.compatibility = Key();
  return ref;
}

template <typename F>
bool Within(int ms, F&& f) {
  const auto end = Clock::now() + std::chrono::milliseconds(ms);
  while (!f()) {
    if (Clock::now() >= end) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

template <typename T>
bool Is(const Result<T>& r, ErrorCode code) { return r.is_err() && r.error().code() == code; }

}  // namespace

#if defined(_WIN32) && defined(PF_CLI_EXE)
PF_TEST(MultiProcess_CoordinatorNodes) {
  const std::string cli = std::string("\"") + PF_CLI_EXE + "\"";
  const auto port_of = [](pftest::Process& p) {
    if (!p.WaitForText("\n")) return 0;
    const auto at = p.output().find("PORT ");
    return at == std::string::npos ? 0 : std::stoi(p.output().substr(at + 5));
  };
  const auto run = [&](int port, const std::string& args, std::string& out) {
    pftest::Process p(cli + " node --port " + std::to_string(port) + " " + args);
    const long rc = p.Wait();
    out = p.output();
    return rc;
  };
  std::string out;
  int port = 0;
  {
    pftest::Process coord(cli + " coordinator --port 0");
    port = port_of(coord);
    CHECK(port != 0);
    if (port == 0) return;
    CHECK_EQ(run(port, "--publish --tokens \"10 20 30\"", out), 0); CHECK(out.find("PUBLISHED") != std::string::npos);
    CHECK_EQ(run(port, "--publish --tokens \"10 20 40\"", out), 0); CHECK(out.find("PUBLISHED") != std::string::npos);
    // A prefix published by a different node (cross-node discovery).
    CHECK_EQ(run(port, "--tokens \"10 20 30 99\"", out), 0); CHECK(out.rfind("MATCH ", 0) == 0); CHECK(out.find("matched_tokens=3") != std::string::npos);
    CHECK_EQ(run(port, "--tokens \"99 98 97\"", out), 0); CHECK(out.find("NO_MATCH") != std::string::npos);
    // A boot id that never registered in this epoch.
    TcpConnection c;
    CHECK(c.Connect("127.0.0.1", static_cast<std::uint16_t>(port), 5000).is_ok());
    CHECK(c.SendFrame(proto::Encode(proto::MT_PUBLISH, proto::BuildPublish("DEAD-BOOT", Key(), {1}, {}, ""))).is_ok());
    auto frame = c.RecvFrame(16 * 1024 * 1024);
    CHECK(frame.is_ok());
    if (frame.is_ok()) {
      auto dec = proto::Decode(frame.value());
      CHECK(dec.is_ok() && dec.value().first == proto::MT_ERROR);
    }
  }
  // The coordinator is gone; a new one starts empty and serves.
  CHECK_EQ(run(port, "--timeout-ms 3000 --tokens \"1\"", out), 2);
  pftest::Process coord(cli + " coordinator --port 0");
  const int port2 = port_of(coord);
  CHECK(port2 != 0);
  if (port2 == 0) return;
  CHECK_EQ(run(port2, "--tokens \"10 20 30\"", out), 0); CHECK(out.find("NO_MATCH") != std::string::npos);
  CHECK_EQ(run(port2, "--publish --tokens \"7 8 9\"", out), 0); CHECK(out.find("PUBLISHED") != std::string::npos);
}
#endif

PF_TEST(Coordinator_FrameBoundIsTheConfiguredOne) {
  PrefixCoordinator::Options co; co.ns = "dist"; co.listen_port = 0;
  co.capacity = CapacityPolicy::Defaults(); co.capacity.max_network_frame_bytes = 1024;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (!port.is_ok()) return;
  TcpConnection c;
  CHECK(c.Connect("127.0.0.1", port.value(), 5000).is_ok());
  CHECK(c.SendFrame(proto::Encode(proto::MT_REGISTER, proto::BuildRegister("boot-1", "n1"))).is_ok());
  CHECK(c.RecvFrame(1 << 20).is_ok());
  // A frame four times the configured bound is not read: the connection is dropped
  // and nothing is published.
  CompatibilityKey k; k.model = "m"; k.tokenizer = "t";
  const TokenSequence big(1024, 7);
  (void)c.SendFrame(proto::Encode(proto::MT_PUBLISH, proto::BuildPublish("boot-1", k, big, {}, "")));
  CHECK(c.RecvFrame(1 << 20).is_err());
  CHECK_EQ(coord.Store().PrefixCount(), 0u);
  coord.Stop();
}

PF_TEST(Coordinator_StopLeavesOtherSocketsAlone) {
  // Connections that came and went must not make Stop() touch sockets the process
  // opened afterwards (a handle value is handed out again once it is closed).
  PrefixCoordinator::Options co; co.ns = "dist"; co.listen_port = 0;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (!port.is_ok()) return;
  for (int i = 0; i < 16; ++i) {
    TcpConnection c;
    CHECK(c.Connect("127.0.0.1", port.value(), 5000).is_ok());
    CHECK(c.SendFrame(proto::Encode(proto::MT_REGISTER, proto::BuildRegister("boot-" + std::to_string(i), "n"))).is_ok());
    CHECK(c.RecvFrame(1 << 20).is_ok());
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));  // let the coordinator close its ends
  TcpListener other;
  auto oport = other.Listen("127.0.0.1", 0);
  CHECK(oport.is_ok());
  if (!oport.is_ok()) { coord.Stop(); return; }
  std::vector<TcpConnection> mine(16), theirs;
  for (auto& m : mine) {
    CHECK(m.Connect("127.0.0.1", oport.value(), 5000).is_ok());
    auto a = other.Accept();
    CHECK(a.is_ok());
    if (a.is_ok()) theirs.push_back(std::move(a.value()));
  }
  coord.Stop();
  bool all = theirs.size() == mine.size();
  for (std::size_t i = 0; i < theirs.size(); ++i) {
    if (!mine[i].SendFrame("ping").is_ok()) all = false;
    auto got = theirs[i].RecvFrame(64);
    if (!got.is_ok() || got.value() != "ping") all = false;
    if (!theirs[i].SendFrame("pong").is_ok()) all = false;
    auto back = mine[i].RecvFrame(64);
    if (!back.is_ok() || back.value() != "pong") all = false;
  }
  CHECK(all);
}

PF_TEST(Coordinator_KeepsItsDirectoryInTheFile) {
  const std::string path = "pf_coord_state.pfx";
  std::remove(path.c_str());
  PrefixCoordinator::Options co = Local();
  co.persistence_path = path;
  {
    PrefixCoordinator coord(co);
    auto port = coord.Start();
    CHECK(port.is_ok());
    if (port.is_err()) return;
    PrefixClient c(To(port.value()));
    CHECK(c.Connect("boot-1", "n1").is_ok());
    CHECK(c.Publish(Key(), {1, 2, 3}).is_ok());
    coord.Stop();
  }
  PrefixCoordinator again(co);
  auto port = again.Start();
  CHECK(port.is_ok());
  CHECK_EQ(again.Store().PrefixCount(), 1u);
  again.Stop();
  std::remove(path.c_str());
}

PF_TEST(Coordinator_SavesWhileItRuns) {
  const std::string path = "pf_coord_running.pfx";
  std::remove(path.c_str());
  PrefixCoordinator::Options co = Local();
  co.persistence_path = path;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient c(To(port.value()));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  CHECK(c.Publish(Key(), {1, 2, 3}).is_ok());
  // What a crash now would leave.
  CHECK(Within(10000, [&] {
    PrefixStore::Options o; o.ns = "dist"; o.default_compat = Key();
    PrefixStore s(o);
    return s.LoadFromFile(path).is_ok() && s.PrefixCount() == 1;
  }));
  coord.Stop();
  std::remove(path.c_str());
}

PF_TEST(Coordinator_SavesWhatItsOwnerChanges) {
  // Some changes, all state of one object for example, are made on the store itself.
  const std::string path = "pf_coord_owner.pfx";
  std::remove(path.c_str());
  PrefixCoordinator::Options co = Local();
  co.persistence_path = path;
  co.save_interval_ms = 50;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  const auto in_file = [&](std::size_t usable) {
    PrefixStore::Options o; o.ns = "dist"; o.default_compat = Key();
    PrefixStore s(o);
    if (s.LoadFromFile(path).is_err()) return false;
    const auto plan = s.BuildReusePlan({1, 2, 3});
    return plan.matched && plan.usable_refs.size() == usable;
  };
  CHECK(coord.Store().Add(Key(), {1, 2, 3}, {Ref("a")}).is_ok());
  CHECK(Within(10000, [&] { return in_file(1); }));
  CHECK(coord.Store().InvalidateStateByObject("kv", "a").is_ok());
  CHECK(Within(10000, [&] { return in_file(0); }));
  coord.Stop();
  std::remove(path.c_str());
}

PF_TEST(Coordinator_RefusesAFileItCannotRead) {
  const std::string path = "pf_coord_broken.pfx";
  const std::string text = "this is not an index";
  { std::ofstream f(path, std::ios::binary); f << text; }
  PrefixCoordinator::Options co = Local();
  co.persistence_path = path;
  {
    PrefixCoordinator coord(co);
    CHECK(coord.Start().is_err());
    CHECK(!coord.Running());
  }
  std::string now;
  {
    std::ifstream f(path, std::ios::binary);
    now.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  }
  CHECK(now == text);  // and leaves it as it is
  std::remove(path.c_str());
}

PF_TEST(Coordinator_SecondStartIsRefused) {
  PrefixCoordinator coord(Local());
  CHECK(!coord.Running());
  auto a = coord.Start();
  CHECK(a.is_ok());
  CHECK(coord.Start().is_err());
  CHECK(coord.Running());
  const std::uint64_t first = coord.Epoch();
  coord.Stop();
  CHECK(!coord.Running());
  CHECK(coord.Start().is_ok());
  CHECK(coord.Epoch() > first);
}

PF_TEST(Coordinator_BindsTheAddressItIsGiven) {
  PrefixCoordinator::Options co = Local();
  co.bind_host = "192.0.2.1";  // a documentation address, on no machine
  PrefixCoordinator coord(co);
  CHECK(coord.Start().is_err());
  CHECK(!coord.Running());
}

PF_TEST(Coordinator_PortBelongsToOne) {
  PrefixCoordinator a(Local());
  auto port = a.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixCoordinator::Options co = Local();
  co.listen_port = port.value();
  PrefixCoordinator b(co);
  CHECK(b.Start().is_err());
}

PF_TEST(Coordinator_RegistrationEndsWithTheConnection) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  {
    PrefixClient c(To(port.value()));
    CHECK(c.Connect("boot-1", "n1").is_ok());
    CHECK_EQ(coord.NodeCount(), 1u);
  }
  CHECK(Within(5000, [&] { return coord.NodeCount() == 0; }));
  // The boot id alone gives no authority.
  TcpConnection t;
  CHECK(t.Connect("127.0.0.1", port.value(), 5000).is_ok());
  CHECK(t.SendFrame(proto::Encode(proto::MT_PUBLISH, proto::BuildPublish("boot-1", Key(), {1, 2}, {}, ""))).is_ok());
  auto f = t.RecvFrame(1 << 20);
  CHECK(f.is_ok());
  CHECK_EQ(coord.Store().PrefixCount(), 0u);
}

PF_TEST(Coordinator_NewBootReplacesTheOldOne) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient old_boot(To(port.value())), new_boot(To(port.value()));
  CHECK(old_boot.Connect("boot-1", "n1").is_ok());
  CHECK(old_boot.Publish(Key(), {1}).is_ok());
  CHECK(new_boot.Connect("boot-2", "n1").is_ok());
  CHECK_EQ(coord.NodeCount(), 1u);
  CHECK(Is(old_boot.Publish(Key(), {2}), ErrorCode::kStaleAuthority));
  CHECK(new_boot.Publish(Key(), {3}).is_ok());
  // It cannot come back by registering again.
  CHECK(Is(old_boot.Connect("boot-1", "n1"), ErrorCode::kStaleAuthority));
  CHECK(Is(old_boot.Heartbeat(), ErrorCode::kNetworkError));
  CHECK(new_boot.Heartbeat().is_ok());
  CHECK(coord.Stats().value().total_stale_authority_rejections >= 2);
}

PF_TEST(Coordinator_AReplacedNodeThatWasGoneStaysOut) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient old_boot(To(port.value())), new_boot(To(port.value()));
  CHECK(old_boot.Connect("boot-1", "n1").is_ok());
  // Its connection ends, and it may come back as long as nobody took the name.
  old_boot.Close();
  CHECK(Within(5000, [&] { return coord.NodeCount() == 0; }));
  CHECK(old_boot.Connect("boot-1", "n1").is_ok());
  old_boot.Close();
  CHECK(Within(5000, [&] { return coord.NodeCount() == 0; }));
  CHECK(new_boot.Connect("boot-2", "n1").is_ok());
  CHECK(Is(old_boot.Connect("boot-1", "n1"), ErrorCode::kStaleAuthority));
  CHECK(new_boot.Heartbeat().is_ok());
}

PF_TEST(Coordinator_NothingOfAReplacedNodeComesLate) {
  // What the old node was asked to be served is done before the new one has its answer,
  // or not at all. The registration falls into different parts of a long publish.
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  std::mutex m;
  std::vector<EventType> seen;
  auto h = coord.Store().Subscribe([&](const PrefixEvent& e) { std::lock_guard<std::mutex> lk(m); seen.push_back(e.type); },
                                   {EventType::kPrefixAdded, EventType::kOwnershipTransfer});
  CHECK(h.is_ok());
  TokenSequence tokens(400000, 7);
  auto whole = std::chrono::steady_clock::duration::zero();
  for (int round = 0; round <= 8; ++round) {
    const std::string n = std::to_string(round);
    PrefixClient old_boot(To(port.value(), 60000)), new_boot(To(port.value(), 60000));
    CHECK(old_boot.Connect("old-" + n, "n").is_ok());
    tokens[0] = static_cast<TokenId>(100 + round);
    if (round == 0) {  // how long one takes
      const auto t0 = Clock::now();
      CHECK(old_boot.Publish(Key(), tokens).is_ok());
      whole = Clock::now() - t0;
      continue;
    }
    coord.Store().DrainEvents();
    { std::lock_guard<std::mutex> lk(m); seen.clear(); }
    std::thread publish([&] { (void)old_boot.Publish(Key(), tokens); });
    std::this_thread::sleep_for(whole * round / 9);
    CHECK(new_boot.Connect("new-" + n, "n").is_ok());
    publish.join();
    coord.Store().DrainEvents();
    std::lock_guard<std::mutex> lk(m);
    CHECK(!seen.empty() && seen.back() == EventType::kOwnershipTransfer);
  }
}

PF_TEST(Client_EveryOperationIsAnswered) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient c(To(port.value()));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  auto rec = c.Publish(Key(), {1, 2, 3}, {Ref("a")}, "origin");
  CHECK(rec.is_ok());
  if (rec.is_err()) return;
  const PrefixId id = rec.value().id;
  auto got = c.Get(id);
  CHECK(got.is_ok());
  if (got.is_ok()) {
    CHECK(got.value().tokens == TokenSequence({1, 2, 3}));
    CHECK(got.value().provenance == "origin");
    CHECK(got.value().compat == Key());
    CHECK_EQ(got.value().state_refs.size(), 1u);
  }
  CHECK(Is(c.Get(PrefixId(1, 2)), ErrorCode::kNotFound));
  // The answer to an attachment lists all of them.
  auto refs = c.AttachState(id, Ref("b"));
  CHECK(refs.is_ok() && refs.value().size() == 2);
  auto m = c.LongestMatch({1, 2, 3, 9}, Key());
  CHECK(m.is_ok());
  if (m.is_ok()) {
    CHECK(m.value().is_matched() && !m.value().exact());
    CHECK(m.value().matched_prefix() == TokenSequence({1, 2, 3}));
    CHECK(m.value().unmatched_suffix() == TokenSequence({9}));
  }
  auto e = c.ExactMatch({1, 2, 3}, Key());
  CHECK(e.is_ok() && e.value().is_matched() && e.value().exact());
  auto none = c.ExactMatch({1, 2}, Key());
  CHECK(none.is_ok() && !none.value().is_matched());
  CHECK(c.Invalidate(id, false).is_ok());
  auto gone = c.LongestMatch({1, 2, 3}, Key());
  CHECK(gone.is_ok() && !gone.value().is_matched());
}

PF_TEST(Client_ErrorTextIsThePlainText) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient c(To(port.value()));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  const auto r = c.Invalidate(PrefixId(1, 2), false);
  const auto local = coord.Store().Invalidate(PrefixId(1, 2));
  CHECK(r.is_err() && local.is_err());
  if (r.is_err() && local.is_err()) {
    CHECK(r.error().code() == local.error().code());
    CHECK(r.error().message() == local.error().message());
  }
}

PF_TEST(Client_SilentPeerTimesOut) {
  // Accepts, answers the registration and then nothing.
  TcpListener listener;
  auto port = listener.Listen("127.0.0.1", 0);
  CHECK(port.is_ok());
  if (port.is_err()) return;
  std::atomic<bool> done{false};
  std::thread peer([&] {
    auto c = listener.Accept();
    if (c.is_ok() && c.value().RecvFrame(1 << 20).is_ok())
      (void)c.value().SendFrame(proto::Encode(proto::MT_REGISTER, proto::BuildRegisterOk(7)));
    while (!done.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  });
  PrefixClient c(To(port.value(), 300));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  const auto t0 = Clock::now();
  CHECK(Is(c.Heartbeat(), ErrorCode::kNetworkTimeout));
  CHECK(Clock::now() - t0 < std::chrono::seconds(5));
  // A late answer must not be taken for the answer to the next request.
  CHECK(!c.Connected());
  done = true;
  peer.join();
}

PF_TEST(Client_ThreadsTakeTurns) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient c(To(port.value()));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  std::atomic<int> bad{0};
  std::vector<std::thread> ts;
  for (TokenId t = 1; t <= 4; ++t)
    ts.emplace_back([&, t] {
      for (TokenId i = 1; i <= 50; ++i) {
        const TokenSequence tokens = {t, i};
        auto p = c.Publish(Key(), tokens);
        auto m = c.LongestMatch(tokens, Key());
        if (p.is_err() || m.is_err() || m.value().id() != p.value().id) ++bad;
      }
    });
  for (auto& t : ts) t.join();
  CHECK_EQ(bad.load(), 0);
  CHECK_EQ(coord.Store().PrefixCount(), 204u);  // and the start each thread's prefixes have in common
}

PF_TEST(Coordinator_AnswerOverTheFrameBound) {
  PrefixCoordinator::Options co = Local();
  co.capacity = CapacityPolicy::Defaults();
  co.capacity.max_network_frame_bytes = 4096;
  PrefixCoordinator coord(co);
  std::vector<StateReference> refs;
  for (int i = 0; i < 100; ++i) refs.push_back(Ref(("object-" + std::to_string(i)).c_str()));
  CHECK(coord.Store().Add(Key(), {1, 2, 3}, refs).is_ok());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixClient c(To(port.value()));
  CHECK(c.Connect("boot-1", "n1").is_ok());
  CHECK(Is(c.LongestMatch({1, 2, 3}, Key()), ErrorCode::kCapacityExceeded));
  CHECK(c.Heartbeat().is_ok());  // the connection goes on
}

PF_TEST(Node_ReconnectsAfterACoordinatorRestart) {
  PrefixCoordinator coord(Local());
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixNode::Options no;
  no.ns = "dist"; no.default_compat = Key(); no.coordinator_host = "127.0.0.1"; no.coordinator_port = port.value(); no.node_name = "n1";
  PrefixNode node(no);
  CHECK(node.Start().is_ok());
  CHECK(node.Publish(Key(), {1, 2}).is_ok());
  coord.Stop();
  PrefixCoordinator::Options co = Local();
  co.listen_port = port.value();
  PrefixCoordinator next(co);
  CHECK(next.Start().is_ok());
  CHECK(node.Publish(Key(), {3, 4}).is_ok());
  CHECK_EQ(next.Store().PrefixCount(), 1u);
  CHECK_EQ(next.NodeCount(), 1u);
}

PF_TEST(Node_KeepsWhatTheDirectoryRefusesOutOfItsStore) {
  PrefixCoordinator::Options co = Local();
  co.capacity = CapacityPolicy::Defaults();
  co.capacity.max_prefixes = 1;
  PrefixCoordinator coord(co);
  auto port = coord.Start();
  CHECK(port.is_ok());
  if (port.is_err()) return;
  PrefixNode::Options no;
  no.ns = "dist"; no.default_compat = Key(); no.coordinator_host = "127.0.0.1"; no.coordinator_port = port.value(); no.node_name = "n1";
  PrefixNode node(no);
  CHECK(node.Publish(Key(), {9}).is_err());  // not started
  CHECK_EQ(node.Local().PrefixCount(), 0u);
  CHECK(node.Start().is_ok());
  CHECK(node.Publish(Key(), {1, 2}).is_ok());
  CHECK(Is(node.Publish(Key(), {3, 4}), ErrorCode::kCapacityExceeded));
  CHECK_EQ(node.Local().PrefixCount(), 1u);
}

PF_TEST(Protocol_ReferenceTypeIsChecked) {
  StateReference ref = Ref("a");
  ref.type = static_cast<StateReference::Type>(77);
  CHECK(proto::ParsePublish(proto::BuildPublish("b", Key(), {1}, {ref}, "")).is_err());
  CHECK(proto::ParseAttach(proto::BuildAttach("b", PrefixId(1, 2), ref)).is_err());
  CHECK(proto::ParsePublish(proto::BuildPublish("b", Key(), {1}, {Ref("a")}, "") + "x").is_err());
}

int main(int argc, char** argv) { return pftest::RunAll(argc, argv); }

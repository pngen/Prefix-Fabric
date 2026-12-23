// Prefix Fabric - coordinator implementation (authoritative directory).
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/coordinator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <thread>
#include <utility>

#include "prefix_fabric/net.hpp"
#include "prefix_fabric/protocol.hpp"

namespace prefix_fabric {

namespace {
std::string Refuse(const Error& e) { return proto::Encode(proto::MT_ERROR, proto::BuildError(e.code(), e.message())); }
std::string Refuse(ErrorCode code, const char* text) { return Refuse(Error{code, text}); }
}  // namespace

struct PrefixCoordinator::Impl {
  struct Session {
    std::uint64_t id = 0;
    TcpConnection conn;
    std::thread thread;
    std::atomic<bool> done{false};
  };
  struct Node {
    std::string name;
    std::uint64_t session = 0;  // the connection that registered it last
  };

  Options opts;
  PrefixStore store;
  std::uint64_t max_frame;
  std::atomic<std::uint64_t> epoch{0};
  std::atomic<bool> running{false};
  std::atomic<bool> stop{false};

  std::mutex lifecycle;  // Start and Stop, one at a time
  bool loaded = false;
  TcpListener listener;
  std::thread accept_thread;
  std::list<std::unique_ptr<Session>> sessions;  // the accept thread's; Stop's after joining it
  std::uint64_t next_session = 0;

  // Shared while a request is served, so a registration that replaces a node waits for
  // what the node was allowed to do, and nothing of it comes later.
  mutable std::shared_mutex nodes_mtx;
  std::map<std::string, Node> nodes;  // by boot id
  std::map<std::string, std::string> last_boot;  // by name: the boot id that registered last, gone or not
  std::deque<std::string> last_boot_order;       // the oldest name is forgotten first
  std::set<std::string> fenced;       // replaced boot ids, the oldest forgotten first
  std::deque<std::string> fenced_order;

  std::mutex save_mtx;  // one save at a time, so an older state never lands last
  std::mutex dirty_mtx;
  std::condition_variable dirty_cv;
  std::atomic<std::uint64_t> saved{0};  // the change count of the store the file holds
  std::thread saver;

  explicit Impl(const Options& o)
      : opts(o), store(PrefixStore::Options{o.ns, o.default_compat, o.segmentation, o.capacity, o.eviction}),
        max_frame(store.Capacity().max_network_frame_bytes) {  // the configured frame bound
    // As for PrefixIndex: the first use must not be a use by two threads at once.
    std::lock_guard<std::shared_mutex> first_use(nodes_mtx);
  }

  Result<void> Save() {
    if (opts.persistence_path.empty()) return Result<void>::Err(Error{ErrorCode::kInvalidState, "no persistence_path"});
    std::lock_guard<std::mutex> lk(save_mtx);
    const std::uint64_t changes = store.Index().ChangeCount();
    auto r = store.SaveToFile(opts.persistence_path);
    if (r.is_ok()) saved = changes;  // otherwise tried again after the next interval
    return r;
  }
  void SaveLoop() {
    const auto interval = std::chrono::milliseconds(std::max(opts.save_interval_ms, 10));
    std::unique_lock<std::mutex> lk(dirty_mtx);
    for (;;) {
      if (dirty_cv.wait_for(lk, interval, [this] { return stop.load(); })) return;
      if (store.Index().ChangeCount() == saved.load()) continue;
      lk.unlock();
      Save();
      lk.lock();
    }
  }

  std::string Register(const Session& s, const std::string& boot_id, const std::string& name) {
    if (boot_id.empty() || name.empty()) return Refuse(ErrorCode::kInvalidArgument, "a node needs a boot id and a name");
    std::vector<std::string> replaced;
    bool refused = false, joined = false;
    {
      std::lock_guard<std::shared_mutex> lk(nodes_mtx);
      refused = fenced.count(boot_id) != 0;
      if (!refused) {
        for (auto it = nodes.begin(); it != nodes.end();) {
          if (it->first == boot_id || it->second.name != name) { ++it; continue; }
          replaced.push_back(it->first);
          it = nodes.erase(it);
        }
        const auto fence = [this](const std::string& old) {
          if (fenced.insert(old).second) fenced_order.push_back(old);
          if (fenced_order.size() > 65536) { fenced.erase(fenced_order.front()); fenced_order.pop_front(); }
        };
        for (const auto& old : replaced) fence(old);
        // The name's last boot id is replaced also when its connection has ended: the
        // process can still be there, and connect again.
        const auto [last, first_time] = last_boot.try_emplace(name, boot_id);
        if (!first_time && last->second != boot_id) {
          if (!nodes.count(last->second)) fence(last->second);
          last->second = boot_id;
        }
        if (first_time) last_boot_order.push_back(name);
        if (last_boot_order.size() > 65536) { last_boot.erase(last_boot_order.front()); last_boot_order.pop_front(); }
        joined = !nodes.count(boot_id);
        nodes[boot_id] = Node{name, s.id};
      }
    }
    if (refused) {
      store.Report(EventType::kStaleAuthorityRejection, "boot=" + boot_id);
      return Refuse(ErrorCode::kStaleAuthority, "this boot id was replaced by a newer one");
    }
    for (const auto& old : replaced) store.Report(EventType::kOwnershipTransfer, "node=" + name + " from=" + old + " to=" + boot_id);
    if (joined) store.Report(EventType::kRemoteNodeJoin, "node=" + name + " boot=" + boot_id);
    return proto::Encode(proto::MT_REGISTER, proto::BuildRegisterOk(epoch));
  }

  // A registration ends with the connection that made it last.
  void Leave(const Session& s) {
    std::vector<std::pair<std::string, std::string>> gone;
    {
      std::lock_guard<std::shared_mutex> lk(nodes_mtx);
      for (auto it = nodes.begin(); it != nodes.end();) {
        if (it->second.session != s.id) { ++it; continue; }
        gone.emplace_back(it->first, it->second.name);
        it = nodes.erase(it);
      }
    }
    for (const auto& g : gone) store.Report(EventType::kRemoteNodeLeave, "node=" + g.second + " boot=" + g.first);
  }

  // Parses the body, checks the boot id and answers with what `serve` returns.
  template <typename Body, typename Serve>
  std::string Fenced(const Result<Body>& body, Serve&& serve) {
    if (body.is_err()) return Refuse(body.error());
    {
      std::shared_lock<std::shared_mutex> lk(nodes_mtx);
      if (nodes.count(body.value().boot_id)) return serve(body.value());
    }
    store.Report(EventType::kStaleAuthorityRejection, "boot=" + body.value().boot_id);
    return Refuse(ErrorCode::kStaleAuthority, "stale boot id");
  }
  struct BootBody { std::string boot_id; };
  static Result<BootBody> Boot(const std::string& body) {
    auto b = proto::ParseBootId(body);
    if (b.is_err()) return Result<BootBody>::Err(b.error());
    return BootBody{b.value()};
  }

  std::string Answer(const Session& s, std::uint32_t type, const std::string& body) {
    switch (type) {
      case proto::MT_REGISTER: {
        auto b = proto::ParseRegister(body);
        return b.is_err() ? Refuse(b.error()) : Register(s, b.value().boot_id, b.value().node_name);
      }
      case proto::MT_HEARTBEAT:
        return Fenced(Boot(body), [&](const BootBody&) { return proto::Encode(type, proto::BuildOk()); });
      case proto::MT_PUBLISH:
        return Fenced(proto::ParsePublish(body), [&](const proto::PublishBody& p) {
          auto r = store.Add(p.compat, p.tokens, p.refs, p.provenance);
          if (r.is_err()) return Refuse(r.error());
          return proto::Encode(type, proto::BuildPublishOk(r.value().id, r.value().generation));
        });
      case proto::MT_LOOKUP_LONGEST:
      case proto::MT_LOOKUP_EXACT:
        return Fenced(proto::ParseLookup(body), [&](const proto::LookupBody& l) {
          if (l.exact != (type == proto::MT_LOOKUP_EXACT)) return Refuse(ErrorCode::kProtocolError, "the lookup contradicts its type");
          const PrefixMatch m = l.exact ? store.ExactMatch(l.request, &l.compat) : store.LongestPrefixMatch(l.request, &l.compat);
          std::vector<StateReference> refs;
          if (m.is_matched()) { auto rec = store.Get(m.id()); if (rec.is_ok()) refs = std::move(rec.value().state_refs); }
          return proto::Encode(type, proto::BuildLookupOk(m.is_matched(), m.id(), m.matched_token_count(), m.exact(), refs));
        });
      case proto::MT_INVALIDATE:
        return Fenced(proto::ParseInvalidate(body), [&](const proto::InvalidateBody& b) {
          auto r = store.Invalidate(b.id, b.subtree);
          if (r.is_err()) return Refuse(r.error());
          return proto::Encode(type, proto::BuildOk());
        });
      case proto::MT_ATTACH_STATE:
        return Fenced(proto::ParseAttach(body), [&](const proto::AttachBody& b) {
          auto r = store.AttachState(b.id, b.ref);
          if (r.is_err()) return Refuse(r.error());
          return proto::Encode(type, proto::BuildRefsOk(r.value()));
        });
      case proto::MT_RETIRE_STATE:
        return Fenced(proto::ParseAttach(body), [&](const proto::AttachBody& b) {
          auto r = store.RetireState(b.id, b.ref);
          if (r.is_err()) return Refuse(r.error());
          return proto::Encode(type, proto::BuildOk());
        });
      case proto::MT_GET:
        return Fenced(proto::ParseGet(body), [&](const proto::IdBody& b) {
          auto r = store.Get(b.id);
          return r.is_err() ? Refuse(r.error()) : proto::Encode(type, proto::BuildRecordOk(r.value()));
        });
      case proto::MT_LIST:
        return Fenced(Boot(body), [&](const BootBody&) {
          auto r = store.ListAll();
          if (r.is_err()) return Refuse(r.error());
          std::vector<PrefixId> ids;
          for (const auto& rec : r.value()) ids.push_back(rec.id);
          return proto::Encode(type, proto::BuildListOk(ids));
        });
      case proto::MT_STATS:
        return Fenced(Boot(body), [&](const BootBody&) { return proto::Encode(type, proto::BuildStatsOk(store.RuntimeStats())); });
      default:
        return Refuse(ErrorCode::kNotSupported, "unknown op");
    }
  }

  void Serve(Session& s) {
    const int io = opts.io_timeout_ms > 0 ? opts.io_timeout_ms : -1;
    while (!stop.load() && s.conn.WaitReadable().is_ok()) {
      auto frame = s.conn.RecvFrame(max_frame, io);
      if (frame.is_err()) return;
      auto msg = proto::Decode(frame.value());
      if (msg.is_err()) return;
      std::string reply;
      try {
        reply = Answer(s, msg.value().first, msg.value().second);
      } catch (const std::exception&) {
        reply = Refuse(ErrorCode::kOutOfMemory, "the request could not be served");
      }
      if (reply.size() > max_frame) reply = Refuse(ErrorCode::kCapacityExceeded, "the answer exceeds max_network_frame_bytes");
      if (s.conn.SendFrame(reply, io).is_err()) return;
    }
  }

  void Reap(bool all) {
    for (auto it = sessions.begin(); it != sessions.end();) {
      if (!all && !(*it)->done.load()) { ++it; continue; }
      if ((*it)->thread.joinable()) (*it)->thread.join();
      it = sessions.erase(it);
    }
  }

  void AcceptLoop() {
    while (!stop.load()) {
      auto conn = listener.Accept(50);
      Reap(false);
      if (conn.is_err()) {
        // Out of handles, for example: the next try can succeed, but not at once.
        if (conn.error().code() != ErrorCode::kNetworkTimeout) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      if (sessions.size() >= opts.max_connections) continue;  // closes it
      try {
        auto s = std::make_unique<Session>();
        s->id = ++next_session;
        s->conn = std::move(conn.value());
        s->conn.SetCancel(&stop);
        sessions.push_back(std::move(s));
      } catch (const std::exception&) {
        continue;
      }
      Session* raw = sessions.back().get();
      try {
        raw->thread = std::thread([this, raw] {
          try { Serve(*raw); } catch (...) { /* only this connection ends */ }
          raw->conn.Close();
          try { Leave(*raw); } catch (...) {}
          raw->done = true;
        });
      } catch (const std::exception&) {
        sessions.pop_back();  // no thread to serve it: this connection is closed, the others go on
      }
    }
  }
};

PrefixCoordinator::PrefixCoordinator(const Options& options) : impl_(std::make_unique<Impl>(options)) {}
PrefixCoordinator::~PrefixCoordinator() { Stop(); }

Result<std::uint16_t> PrefixCoordinator::Start() {
  using R = Result<std::uint16_t>;
  Impl* I = impl_.get();
  std::lock_guard<std::mutex> lk(I->lifecycle);
  if (I->running.load()) return R::Err(Error{ErrorCode::kInvalidState, "the coordinator is already running"});
  const bool saves = !I->opts.persistence_path.empty();
  if (saves && !I->loaded) {
    auto r = I->store.LoadFromFile(I->opts.persistence_path);
    // Starting empty would overwrite what could not be read.
    if (r.is_err() && r.error().code() != ErrorCode::kNotFound) return R::Err(r.error());
    if (r.is_ok()) I->saved = I->store.Index().ChangeCount();
    I->loaded = true;
  }
  auto port = I->listener.Listen(I->opts.bind_host, I->opts.listen_port);
  if (port.is_err()) return port;
  const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  I->epoch = std::max(I->epoch.load() + 1, static_cast<std::uint64_t>(std::max<long long>(now, 1)));
  I->stop = false;
  try {
    if (saves) I->saver = std::thread([I] { I->SaveLoop(); });
    I->accept_thread = std::thread([I] { I->AcceptLoop(); });
  } catch (const std::exception& e) {
    { std::lock_guard<std::mutex> d(I->dirty_mtx); I->stop = true; }
    I->dirty_cv.notify_all();
    if (I->saver.joinable()) I->saver.join();
    I->listener.Close();
    return R::Err(Error{ErrorCode::kInvalidState, std::string("cannot start a thread: ") + e.what()});
  }
  I->running = true;
  return port;
}

void PrefixCoordinator::Stop() {
  Impl* I = impl_.get();
  std::lock_guard<std::mutex> lk(I->lifecycle);
  if (!I->running.load()) return;
  { std::lock_guard<std::mutex> d(I->dirty_mtx); I->stop = true; }
  I->dirty_cv.notify_all();
  // Every wait of the threads sees the flag; each connection is closed by its own.
  I->accept_thread.join();
  I->listener.Close();
  I->Reap(true);
  if (I->saver.joinable()) I->saver.join();
  if (!I->opts.persistence_path.empty()) I->Save();
  {
    std::lock_guard<std::shared_mutex> n(I->nodes_mtx);
    I->nodes.clear();
    I->last_boot.clear();
    I->last_boot_order.clear();
    I->fenced.clear();
    I->fenced_order.clear();
  }
  I->running = false;
}

bool PrefixCoordinator::Running() const { return impl_->running.load(); }
Result<void> PrefixCoordinator::Save() { return impl_->Save(); }
std::uint64_t PrefixCoordinator::Epoch() const { return impl_->epoch; }
std::size_t PrefixCoordinator::NodeCount() const {
  std::shared_lock<std::shared_mutex> lk(impl_->nodes_mtx);
  return impl_->nodes.size();
}
Result<RuntimeStatistics> PrefixCoordinator::Stats() const { return impl_->store.RuntimeStats(); }
PrefixStore& PrefixCoordinator::Store() { return impl_->store; }

}  // namespace prefix_fabric

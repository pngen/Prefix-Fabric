// Prefix Fabric - distributed node implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/node.hpp"

#include <memory>
#include <mutex>
#include <random>

namespace prefix_fabric {

namespace {
std::string RandomBootId() {
  std::random_device rd;
  std::string id;
  for (int i = 0; i < 32; ++i) id.push_back("0123456789abcdef"[rd() & 0xf]);
  return id;
}
PrefixClient::Options ClientOptions(const PrefixNode::Options& o) {
  PrefixClient::Options c;
  c.host = o.coordinator_host;
  c.port = o.coordinator_port;
  c.timeout_ms = o.timeout_ms;
  return c;
}
}  // namespace

struct PrefixNode::Impl {
  Options opts;
  PrefixStore local;
  PrefixClient client;
  const std::string boot_id;
  std::mutex mtx;  // starting, stopping and reconnecting
  bool started = false;

  explicit Impl(const Options& o)
      : opts(o), local(PrefixStore::Options{o.ns, o.default_compat, o.segmentation, o.capacity, o.eviction}),
        client(ClientOptions(o)), boot_id(o.boot_id.empty() ? RandomBootId() : o.boot_id) {}

  Result<void> Connect() {
    std::lock_guard<std::mutex> lk(mtx);
    if (!started) return Result<void>::Err(Error{ErrorCode::kNetworkError, "the node is not started"});
    if (client.Connected()) return Result<void>::Ok();
    auto r = client.Connect(boot_id, opts.node_name);
    if (r.is_err() && r.error().code() == ErrorCode::kStaleAuthority) started = false;
    return r;
  }

  // Runs one request, connecting first if need be. A connection that turns out to be
  // dead is replaced once; every request can be repeated without harm.
  template <typename F>
  auto Remote(F&& request) -> decltype(request()) {
    using R = decltype(request());
    for (int attempt = 0;; ++attempt) {
      auto c = Connect();
      if (c.is_err()) return R::Err(c.error());
      auto r = request();
      if (r.is_ok()) return r;
      if (r.error().code() == ErrorCode::kStaleAuthority) {  // another node has taken the name
        std::lock_guard<std::mutex> lk(mtx);
        started = false;
      }
      if (r.error().code() != ErrorCode::kNetworkError || attempt > 0) return r;
    }
  }
};

PrefixNode::PrefixNode(const Options& options) : impl_(std::make_unique<Impl>(options)) {}
PrefixNode::~PrefixNode() { Stop(); }

Result<void> PrefixNode::Start() {
  {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->started = true;
  }
  auto r = impl_->Connect();
  if (r.is_err()) Stop();
  return r;
}

void PrefixNode::Stop() {
  std::lock_guard<std::mutex> lk(impl_->mtx);
  impl_->started = false;
  impl_->client.Close();
}
bool PrefixNode::Connected() const { return impl_->client.Connected(); }
const std::string& PrefixNode::BootId() const { return impl_->boot_id; }
std::uint64_t PrefixNode::Epoch() const { return impl_->client.Epoch(); }
PrefixStore& PrefixNode::Local() { return impl_->local; }

Result<PrefixRecord> PrefixNode::Publish(const CompatibilityKey& compat, const TokenSequence& tokens,
                                         const std::vector<StateReference>& refs, const std::string& provenance) {
  // The directory decides first: what it refuses is not kept locally either.
  auto remote = impl_->Remote([&] { return impl_->client.Publish(compat, tokens, refs, provenance); });
  if (remote.is_err()) return remote;
  return impl_->local.Add(compat, tokens, refs, provenance);
}

Result<PrefixMatch> PrefixNode::RemoteLongestMatch(const TokenSequence& request, const CompatibilityKey& compat) {
  return impl_->Remote([&] { return impl_->client.LongestMatch(request, compat); });
}
Result<PrefixMatch> PrefixNode::RemoteExactMatch(const TokenSequence& request, const CompatibilityKey& compat) {
  return impl_->Remote([&] { return impl_->client.ExactMatch(request, compat); });
}
Result<void> PrefixNode::RemoteInvalidate(const PrefixId& id, bool subtree) {
  return impl_->Remote([&] { return impl_->client.Invalidate(id, subtree); });
}
Result<std::vector<StateReference>> PrefixNode::RemoteAttach(const PrefixId& id, const StateReference& ref) {
  return impl_->Remote([&] { return impl_->client.AttachState(id, ref); });
}
Result<void> PrefixNode::RemoteRetire(const PrefixId& id, const StateReference& ref) {
  return impl_->Remote([&] { return impl_->client.RetireState(id, ref); });
}
Result<void> PrefixNode::Heartbeat() { return impl_->Remote([&] { return impl_->client.Heartbeat(); }); }
Result<PrefixRecord> PrefixNode::RemoteGet(const PrefixId& id) {
  return impl_->Remote([&] { return impl_->client.Get(id); });
}

}  // namespace prefix_fabric

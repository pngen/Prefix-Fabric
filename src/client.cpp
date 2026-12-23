// Prefix Fabric - remote client implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/client.hpp"

#include <cstdint>
#include <mutex>
#include <utility>

#include "prefix_fabric/canonical.hpp"
#include "prefix_fabric/net.hpp"
#include "prefix_fabric/protocol.hpp"

namespace prefix_fabric {

struct PrefixClient::Impl {
  Options opts;
  mutable std::mutex mtx;  // one request at a time
  TcpConnection conn;
  std::string boot_id;
  std::uint64_t epoch = 0;

  // The body of the answer. A transfer that failed leaves the stream out of step, so
  // it ends the connection.
  Result<std::string> Exchange(std::uint32_t type, const std::string& body) {
    using R = Result<std::string>;
    if (!conn.IsOpen()) return R::Err(Error{ErrorCode::kNetworkError, "not connected"});
    auto lost = [&](Error e) { conn.Close(); return R::Err(std::move(e)); };
    auto s = conn.SendFrame(proto::Encode(type, body), opts.timeout_ms);
    if (s.is_err()) return lost(s.error());
    auto f = conn.RecvFrame(opts.max_frame_bytes, opts.timeout_ms);
    if (f.is_err()) return lost(f.error());
    auto d = proto::Decode(f.value());
    if (d.is_err()) return lost(d.error());
    if (d.value().first == proto::MT_ERROR) return R::Err(proto::ParseError(d.value().second));
    if (d.value().first != type) return lost(Error{ErrorCode::kProtocolError, "the answer belongs to another request"});
    return R::Ok(std::move(d.value().second));
  }

  // Builds the body with the boot id of this connection, sends it and parses the answer.
  template <typename T, typename Build>
  Result<T> Ask(std::uint32_t type, Build&& build, Result<T> (*parse)(std::string_view)) {
    std::lock_guard<std::mutex> lk(mtx);
    auto r = Exchange(type, build(boot_id));
    if (r.is_err()) return Result<T>::Err(r.error());
    return parse(r.value());
  }
  template <typename Build>
  Result<void> Tell(std::uint32_t type, Build&& build) {
    std::lock_guard<std::mutex> lk(mtx);
    auto r = Exchange(type, build(boot_id));
    if (r.is_err()) return Result<void>::Err(r.error());
    if (r.value() != proto::BuildOk()) return Result<void>::Err(Error{ErrorCode::kProtocolError, "bad reply"});
    return Result<void>::Ok();
  }

  Result<PrefixMatch> Lookup(const TokenSequence& request, const CompatibilityKey& compat, bool exact) {
    using R = Result<PrefixMatch>;
    auto r = Ask(exact ? proto::MT_LOOKUP_EXACT : proto::MT_LOOKUP_LONGEST,
                 [&](const std::string& b) { return proto::BuildLookup(b, compat, request, exact); }, &proto::ParseLookupOk);
    if (r.is_err()) return R::Err(r.error());
    auto& a = r.value();
    if (!a.matched) return R::Ok(PrefixMatch::None());
    if (a.matched_count == 0 || a.matched_count > request.size() || a.exact != (a.matched_count == request.size()))
      return R::Err(Error{ErrorCode::kProtocolError, "the match does not fit the request"});
    const auto cut = request.begin() + static_cast<std::ptrdiff_t>(a.matched_count);
    PrefixMatch m;
    m.set_prefix(a.id, a.matched_count, TokenSequence(request.begin(), cut), TokenSequence(cut, request.end()), a.exact);
    m.set_state_refs(std::move(a.refs));
    return R::Ok(std::move(m));
  }
};

PrefixClient::PrefixClient(const Options& options) : impl_(std::make_unique<Impl>()) { impl_->opts = options; }
PrefixClient::~PrefixClient() { Close(); }

Result<void> PrefixClient::Connect(const std::string& boot_id, const std::string& node_name) {
  std::lock_guard<std::mutex> lk(impl_->mtx);
  impl_->conn.Close();
  auto r = impl_->conn.Connect(impl_->opts.host, impl_->opts.port, impl_->opts.timeout_ms);
  if (r.is_err()) return r;
  auto reply = impl_->Exchange(proto::MT_REGISTER, proto::BuildRegister(boot_id, node_name.empty() ? boot_id : node_name));
  auto ok = reply.is_ok() ? proto::ParseRegisterOk(reply.value()) : Result<proto::RegisterOk>::Err(reply.error());
  if (ok.is_ok() && !ok.value().ok) ok = Result<proto::RegisterOk>::Err(Error{ErrorCode::kProtocolError, "register failed"});
  if (ok.is_err()) {
    impl_->conn.Close();
    return Result<void>::Err(ok.error());
  }
  impl_->boot_id = boot_id;
  impl_->epoch = ok.value().epoch;
  return Result<void>::Ok();
}

void PrefixClient::Close() { std::lock_guard<std::mutex> lk(impl_->mtx); impl_->conn.Close(); }
bool PrefixClient::Connected() const { std::lock_guard<std::mutex> lk(impl_->mtx); return impl_->conn.IsOpen(); }
std::uint64_t PrefixClient::Epoch() const { std::lock_guard<std::mutex> lk(impl_->mtx); return impl_->epoch; }

Result<PrefixRecord> PrefixClient::Publish(const CompatibilityKey& compat, const TokenSequence& tokens,
                                           const std::vector<StateReference>& refs, const std::string& provenance) {
  auto r = impl_->Ask(proto::MT_PUBLISH, [&](const std::string& b) { return proto::BuildPublish(b, compat, tokens, refs, provenance); },
                      &proto::ParsePublishOk);
  if (r.is_err()) return Result<PrefixRecord>::Err(r.error());
  // What the answer says and what was sent. Get returns the whole record.
  PrefixRecord rec;
  rec.id = r.value().id;
  rec.generation = r.value().generation;
  rec.compat = compat;
  rec.tokens = tokens;
  rec.token_count = static_cast<std::uint64_t>(tokens.size());
  rec.state_refs = refs;
  rec.provenance = provenance;
  rec.active = true;
  return Result<PrefixRecord>::Ok(std::move(rec));
}
Result<PrefixMatch> PrefixClient::LongestMatch(const TokenSequence& request, const CompatibilityKey& compat) {
  return impl_->Lookup(request, compat, false);
}
Result<PrefixMatch> PrefixClient::ExactMatch(const TokenSequence& request, const CompatibilityKey& compat) {
  return impl_->Lookup(request, compat, true);
}
Result<void> PrefixClient::Invalidate(const PrefixId& id, bool subtree) {
  return impl_->Tell(proto::MT_INVALIDATE, [&](const std::string& b) { return proto::BuildInvalidate(b, id, subtree); });
}
Result<std::vector<StateReference>> PrefixClient::AttachState(const PrefixId& id, const StateReference& ref) {
  return impl_->Ask(proto::MT_ATTACH_STATE, [&](const std::string& b) { return proto::BuildAttach(b, id, ref); }, &proto::ParseRefsOk);
}
Result<void> PrefixClient::RetireState(const PrefixId& id, const StateReference& ref) {
  return impl_->Tell(proto::MT_RETIRE_STATE, [&](const std::string& b) { return proto::BuildAttach(b, id, ref); });
}
Result<void> PrefixClient::Heartbeat() { return impl_->Tell(proto::MT_HEARTBEAT, &proto::BuildHeartbeat); }
Result<PrefixRecord> PrefixClient::Get(const PrefixId& id) {
  return impl_->Ask(proto::MT_GET, [&](const std::string& b) { return proto::BuildGet(b, id); }, &proto::ParseRecordOk);
}
Result<std::vector<PrefixId>> PrefixClient::List() { return impl_->Ask(proto::MT_LIST, &proto::BuildList, &proto::ParseListOk); }
Result<RuntimeStatistics> PrefixClient::Stats() { return impl_->Ask(proto::MT_STATS, &proto::BuildStats, &proto::ParseStatsOk); }

}  // namespace prefix_fabric

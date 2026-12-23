// Prefix Fabric - framed wire protocol implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/protocol.hpp"

#include <utility>

#include "codec.hpp"
#include "prefix_fabric/canonical.hpp"

using pf_internal::BinaryReader;
using pf_internal::BinaryWriter;
using pf_internal::RCompat;
using pf_internal::RRef;
using pf_internal::RSeg;
using pf_internal::WCompat;
using pf_internal::WRef;
using pf_internal::WSeg;

namespace prefix_fabric {
namespace proto {

namespace {

template <typename T>
Result<T> Bad(const char* what) { return Result<T>::Err(Error{ErrorCode::kProtocolError, what}); }

// A body is exactly what its message says; anything after that is an error.
template <typename T>
Result<T> Whole(const BinaryReader& r, T value, const char* what) {
  if (r.remaining() != 0) return Bad<T>(what);
  return Result<T>::Ok(std::move(value));
}

void WTokens(BinaryWriter& w, const TokenSequence& tokens) {
  w.U64(static_cast<std::uint64_t>(tokens.size()));
  for (TokenId t : tokens) w.U32(t);
}
bool RTokens(BinaryReader& r, TokenSequence& out) {
  auto n = r.U64();
  if (!n || *n > kMaxPrefixTokens || *n > r.remaining() / 4) return false;
  out.reserve(static_cast<std::size_t>(*n));
  for (std::uint64_t i = 0; i < *n; ++i) out.push_back(*r.U32());
  return true;
}
void WRefs(BinaryWriter& w, const std::vector<StateReference>& refs) {
  w.U64(static_cast<std::uint64_t>(refs.size()));
  for (const auto& ref : refs) WRef(w, ref);
}
bool RRefs(BinaryReader& r, std::vector<StateReference>& out) {
  auto n = r.U64();
  if (!n || *n > pf_internal::kMaxRefs) return false;
  for (std::uint64_t i = 0; i < *n; ++i) {
    auto ref = RRef(r);
    if (!ref) return false;
    out.push_back(std::move(*ref));
  }
  return true;
}
void WId(BinaryWriter& w, const PrefixId& id) { w.U64(id.high()); w.U64(id.low()); }
bool RId(BinaryReader& r, PrefixId& id) {
  auto hi = r.U64();
  auto lo = r.U64();
  if (!hi || !lo) return false;
  id = PrefixId(*hi, *lo);
  return true;
}
bool RText(BinaryReader& r, std::string& out) {
  auto s = r.Str(pf_internal::kMaxText);
  if (!s) return false;
  out = std::move(*s);
  return true;
}
bool RFlag(BinaryReader& r, bool& out) {
  auto b = r.U8();
  if (!b || *b > 1) return false;
  out = *b != 0;
  return true;
}

// The counters of RuntimeStatistics in wire order.
template <typename S, typename F>
void EachCounter(S& s, F&& f) {
  f(s.prefix_count); f(s.segment_count); f(s.node_count); f(s.state_reference_count);
  f(s.token_index_footprint_bytes); f(s.total_lookups); f(s.total_hits); f(s.total_exact_hits);
  f(s.total_partial_hits); f(s.total_reused_tokens); f(s.total_invalidations); f(s.total_evictions);
  f(s.total_reference_attachments); f(s.total_reference_retirements); f(s.total_stale_authority_rejections);
  f(s.total_persistence_failures); f(s.total_corruption_rejections); f(s.total_cycles_rejected);
  f(s.total_events_dropped);
}

}  // namespace

std::string Encode(std::uint32_t type, const std::string& body) {
  std::string out;
  out.reserve(4 + body.size());
  out.push_back(static_cast<char>(type & 0xffu));
  out.push_back(static_cast<char>((type >> 8) & 0xffu));
  out.push_back(static_cast<char>((type >> 16) & 0xffu));
  out.push_back(static_cast<char>((type >> 24) & 0xffu));
  out.append(body);
  return out;
}

Result<std::pair<std::uint32_t, std::string>> Decode(std::string_view frame) {
  if (frame.size() < 4) return Result<std::pair<std::uint32_t, std::string>>::Err(Error{ErrorCode::kProtocolError, "frame too small"});
  std::uint32_t type = static_cast<std::uint32_t>(std::uint8_t(frame[0])) | (static_cast<std::uint32_t>(std::uint8_t(frame[1])) << 8) |
                       (static_cast<std::uint32_t>(std::uint8_t(frame[2])) << 16) | (static_cast<std::uint32_t>(std::uint8_t(frame[3])) << 24);
  std::string body(frame.substr(4));
  return Result<std::pair<std::uint32_t, std::string>>::Ok(std::make_pair(type, std::move(body)));
}

std::string BuildRegister(const std::string& boot_id, const std::string& node_name) {
  BinaryWriter w; w.Bytes(boot_id); w.Bytes(node_name); return w.take();
}
std::string BuildHeartbeat(const std::string& boot_id) { BinaryWriter w; w.Bytes(boot_id); return w.take(); }
std::string BuildPublish(const std::string& boot_id, const CompatibilityKey& compat,
                         const TokenSequence& tokens, const std::vector<StateReference>& refs,
                         const std::string& provenance) {
  BinaryWriter w; w.Bytes(boot_id); WCompat(w, compat); WTokens(w, tokens); WRefs(w, refs); w.Bytes(provenance);
  return w.take();
}
std::string BuildLookup(const std::string& boot_id, const CompatibilityKey& compat,
                        const TokenSequence& request, bool exact) {
  BinaryWriter w; w.Bytes(boot_id); WCompat(w, compat); WTokens(w, request); w.U8(exact ? 1 : 0);
  return w.take();
}
std::string BuildInvalidate(const std::string& boot_id, const PrefixId& id, bool subtree) {
  BinaryWriter w; w.Bytes(boot_id); WId(w, id); w.U8(subtree ? 1 : 0); return w.take();
}
std::string BuildAttach(const std::string& boot_id, const PrefixId& id, const StateReference& ref) {
  BinaryWriter w; w.Bytes(boot_id); WId(w, id); WRef(w, ref); return w.take();
}
std::string BuildGet(const std::string& boot_id, const PrefixId& id) {
  BinaryWriter w; w.Bytes(boot_id); WId(w, id); return w.take();
}
std::string BuildList(const std::string& boot_id) { return BuildHeartbeat(boot_id); }
std::string BuildStats(const std::string& boot_id) { return BuildHeartbeat(boot_id); }

Result<RegisterBody> ParseRegister(std::string_view body) {
  BinaryReader r(body);
  RegisterBody b;
  if (!RText(r, b.boot_id) || !RText(r, b.node_name)) return Bad<RegisterBody>("bad register");
  return Whole(r, std::move(b), "bad register");
}
Result<std::string> ParseBootId(std::string_view body) {
  BinaryReader r(body);
  std::string b;
  if (!RText(r, b)) return Bad<std::string>("bad boot id");
  return Whole(r, std::move(b), "bad boot id");
}
Result<PublishBody> ParsePublish(std::string_view body) {
  BinaryReader r(body);
  PublishBody p;
  if (!RText(r, p.boot_id)) return Bad<PublishBody>("bad publish: boot id");
  auto c = RCompat(r);
  if (!c) return Bad<PublishBody>("bad publish: compatibility");
  p.compat = std::move(*c);
  if (!RTokens(r, p.tokens)) return Bad<PublishBody>("bad publish: tokens");
  if (!RRefs(r, p.refs)) return Bad<PublishBody>("bad publish: references");
  if (!RText(r, p.provenance)) return Bad<PublishBody>("bad publish: provenance");
  return Whole(r, std::move(p), "bad publish: length");
}
Result<LookupBody> ParseLookup(std::string_view body) {
  BinaryReader r(body);
  LookupBody l;
  if (!RText(r, l.boot_id)) return Bad<LookupBody>("bad lookup: boot id");
  auto c = RCompat(r);
  if (!c) return Bad<LookupBody>("bad lookup: compatibility");
  l.compat = std::move(*c);
  if (!RTokens(r, l.request)) return Bad<LookupBody>("bad lookup: tokens");
  if (!RFlag(r, l.exact)) return Bad<LookupBody>("bad lookup: exact");
  return Whole(r, std::move(l), "bad lookup: length");
}
Result<InvalidateBody> ParseInvalidate(std::string_view body) {
  BinaryReader r(body);
  InvalidateBody b;
  if (!RText(r, b.boot_id) || !RId(r, b.id) || !RFlag(r, b.subtree)) return Bad<InvalidateBody>("bad invalidate");
  return Whole(r, std::move(b), "bad invalidate");
}
Result<AttachBody> ParseAttach(std::string_view body) {
  BinaryReader r(body);
  AttachBody b;
  if (!RText(r, b.boot_id) || !RId(r, b.id)) return Bad<AttachBody>("bad reference request");
  auto ref = RRef(r);
  if (!ref) return Bad<AttachBody>("bad reference");
  b.ref = std::move(*ref);
  return Whole(r, std::move(b), "bad reference request");
}
Result<IdBody> ParseGet(std::string_view body) {
  BinaryReader r(body);
  IdBody b;
  if (!RText(r, b.boot_id) || !RId(r, b.id)) return Bad<IdBody>("bad get");
  return Whole(r, std::move(b), "bad get");
}

std::string BuildRegisterOk(std::uint64_t epoch) { BinaryWriter w; w.U64(epoch); w.U8(1); return w.take(); }
std::string BuildOk() { BinaryWriter w; w.U8(1); return w.take(); }
std::string BuildError(ErrorCode code, std::string_view msg) {
  BinaryWriter w; w.U32(static_cast<std::uint32_t>(code)); w.Bytes(msg.substr(0, pf_internal::kMaxText)); return w.take();
}
std::string BuildPublishOk(const PrefixId& id, Generation gen) { BinaryWriter w; w.U8(1); WId(w, id); w.U64(gen); return w.take(); }
std::string BuildLookupOk(bool matched, const PrefixId& id, std::uint64_t c, bool exact, const std::vector<StateReference>& refs) {
  BinaryWriter w; w.U8(1); w.U8(matched ? 1 : 0); WId(w, id); w.U64(c); w.U8(exact ? 1 : 0); WRefs(w, refs);
  return w.take();
}
std::string BuildRefsOk(const std::vector<StateReference>& refs) { BinaryWriter w; w.U8(1); WRefs(w, refs); return w.take(); }
std::string BuildListOk(const std::vector<PrefixId>& ids) {
  BinaryWriter w; w.U64(static_cast<std::uint64_t>(ids.size()));
  for (const auto& id : ids) WId(w, id);
  return w.take();
}
std::string BuildStatsOk(const RuntimeStatistics& s) {
  BinaryWriter w; EachCounter(s, [&](std::uint64_t v) { w.U64(v); }); return w.take();
}
std::string BuildRecordOk(const PrefixRecord& rec) {
  BinaryWriter w;
  w.Bytes(rec.ns); WCompat(w, rec.compat); WId(w, rec.id); w.U64(rec.generation); WTokens(w, rec.tokens);
  w.U8(rec.parent ? 1 : 0);
  if (rec.parent) WId(w, *rec.parent);
  w.U32(static_cast<std::uint32_t>(rec.branch_depth));
  w.U64(static_cast<std::uint64_t>(rec.segments.size()));
  for (const auto& s : rec.segments) WSeg(w, s);
  WRefs(w, rec.state_refs); w.Bytes(rec.provenance); w.U8(rec.active ? 1 : 0);
  return w.take();
}

Result<RegisterOk> ParseRegisterOk(std::string_view body) {
  BinaryReader r(body);
  auto e = r.U64();
  RegisterOk o{};
  if (!e || !RFlag(r, o.ok)) return Bad<RegisterOk>("bad register reply");
  o.epoch = *e;
  return Whole(r, o, "bad register reply");
}
Result<PublishOk> ParsePublishOk(std::string_view body) {
  BinaryReader r(body);
  bool ok = false;
  PublishOk p{};
  if (!RFlag(r, ok) || !ok || !RId(r, p.id)) return Bad<PublishOk>("bad publish reply");
  auto gen = r.U64();
  if (!gen) return Bad<PublishOk>("bad publish reply");
  p.generation = *gen;
  return Whole(r, p, "bad publish reply");
}
Result<LookupReply> ParseLookupOk(std::string_view body) {
  BinaryReader r(body);
  LookupReply lr{};
  if (!RFlag(r, lr.ok) || !lr.ok || !RFlag(r, lr.matched) || !RId(r, lr.id)) return Bad<LookupReply>("bad lookup reply");
  auto c = r.U64();
  if (!c || !RFlag(r, lr.exact) || !RRefs(r, lr.refs)) return Bad<LookupReply>("bad lookup reply");
  lr.matched_count = *c;
  return Whole(r, std::move(lr), "bad lookup reply");
}
Result<std::vector<StateReference>> ParseRefsOk(std::string_view body) {
  using V = std::vector<StateReference>;
  BinaryReader r(body);
  bool ok = false;
  V refs;
  if (!RFlag(r, ok) || !ok || !RRefs(r, refs)) return Bad<V>("bad reference reply");
  return Whole(r, std::move(refs), "bad reference reply");
}
Result<std::vector<PrefixId>> ParseListOk(std::string_view body) {
  using V = std::vector<PrefixId>;
  BinaryReader r(body);
  auto n = r.U64();
  if (!n || *n != r.remaining() / 16) return Bad<V>("bad list reply");
  V ids(static_cast<std::size_t>(*n));
  for (auto& id : ids) if (!RId(r, id)) return Bad<V>("bad list reply");
  return Whole(r, std::move(ids), "bad list reply");
}
Result<RuntimeStatistics> ParseStatsOk(std::string_view body) {
  BinaryReader r(body);
  RuntimeStatistics s;
  bool ok = true;
  EachCounter(s, [&](std::uint64_t& v) { auto x = r.U64(); if (x) v = *x; else ok = false; });
  if (!ok) return Bad<RuntimeStatistics>("bad statistics reply");
  return Whole(r, s, "bad statistics reply");
}
Result<PrefixRecord> ParseRecordOk(std::string_view body) {
  const char* const bad = "bad record reply";
  BinaryReader r(body);
  PrefixRecord rec;
  if (!RText(r, rec.ns)) return Bad<PrefixRecord>(bad);
  auto c = RCompat(r);
  if (!c || !RId(r, rec.id)) return Bad<PrefixRecord>(bad);
  rec.compat = std::move(*c);
  auto gen = r.U64();
  bool has_parent = false;
  if (!gen || !RTokens(r, rec.tokens) || !RFlag(r, has_parent)) return Bad<PrefixRecord>(bad);
  rec.generation = *gen;
  if (has_parent) {
    PrefixId parent;
    if (!RId(r, parent)) return Bad<PrefixRecord>(bad);
    rec.parent = parent;
  }
  auto depth = r.U32();
  auto n = r.U64();
  if (!depth || !n || *n > pf_internal::kMaxSegments) return Bad<PrefixRecord>(bad);
  rec.branch_depth = *depth;
  for (std::uint64_t i = 0; i < *n; ++i) {
    auto s = RSeg(r);
    if (!s) return Bad<PrefixRecord>(bad);
    rec.segments.push_back(std::move(*s));
  }
  if (!RRefs(r, rec.state_refs) || !RText(r, rec.provenance) || !RFlag(r, rec.active)) return Bad<PrefixRecord>(bad);
  rec.token_count = static_cast<std::uint64_t>(rec.tokens.size());
  rec.content_hash = ComputePrefixContentHash(rec.ns, rec.compat, rec.tokens);
  if (PrefixId::FromContentHash(rec.content_hash) != rec.id) return Bad<PrefixRecord>("the record does not match its id");
  return Whole(r, std::move(rec), bad);
}
Error ParseError(std::string_view body) {
  BinaryReader r(body);
  auto c = r.U32();
  std::string text;
  if (!c || *c == 0 || *c > static_cast<std::uint32_t>(ErrorCode::kOutOfMemory) || !RText(r, text))
    return Error{ErrorCode::kProtocolError, "bad error reply"};
  return Error{static_cast<ErrorCode>(*c), std::move(text)};
}

}  // namespace proto
}  // namespace prefix_fabric

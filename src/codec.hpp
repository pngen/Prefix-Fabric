// Prefix Fabric - binary forms shared by saved indexes and the wire protocol.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#pragma once
#include <algorithm>
#include <string>
#include <utility>

#include "binary.hpp"
#include "prefix_fabric/compatibility.hpp"
#include "prefix_fabric/segment.hpp"
#include "prefix_fabric/state_reference.hpp"

namespace pf_internal {

using prefix_fabric::CompatibilityKey;
using prefix_fabric::PrefixSegment;
using prefix_fabric::StateReference;

template <typename T>
Result<T> Corrupt(const char* what) { return Result<T>::Err(Error{ErrorCode::kCorruption, what}); }

inline void WCompat(BinaryWriter& w, const CompatibilityKey& c) {
  for (const std::string* s : {&c.model, &c.tokenizer, &c.tokenization_version, &c.vocabulary,
                               &c.special_token_policy, &c.prompt_template, &c.position_encoding,
                               &c.kv_layout, &c.runtime_format})
    w.Bytes(*s);
  w.U64(static_cast<std::uint64_t>(c.extra.size()));
  for (const auto& kv : c.extra) { w.Bytes(kv.first); w.Bytes(kv.second); }
}

inline Result<CompatibilityKey> RCompat(BinaryReader& r) {
  CompatibilityKey c;
  for (std::string* s : {&c.model, &c.tokenizer, &c.tokenization_version, &c.vocabulary,
                         &c.special_token_policy, &c.prompt_template, &c.position_encoding,
                         &c.kv_layout, &c.runtime_format}) {
    auto v = r.Str(kMaxText);
    if (!v) return Corrupt<CompatibilityKey>("compatibility text");
    *s = std::move(*v);
  }
  auto n = r.U64();
  if (!n || *n > kMaxExtra) return Corrupt<CompatibilityKey>("compatibility extra count");
  for (std::uint64_t i = 0; i < *n; ++i) {
    auto k = r.Str(kMaxText);
    auto v = r.Str(kMaxText);
    if (!k || !v) return Corrupt<CompatibilityKey>("compatibility extra");
    c.extra.emplace_back(std::move(*k), std::move(*v));
  }
  return c;
}

inline void WRef(BinaryWriter& w, const StateReference& ref) {
  w.Bytes(ref.ns);
  w.Bytes(ref.object_id);
  w.U64(ref.generation);
  w.U32(static_cast<std::uint32_t>(ref.type));
  WCompat(w, ref.compatibility);
  w.Bytes(ref.location_hint);
  w.U8(ref.freshness_ts ? 1 : 0);
  if (ref.freshness_ts) w.U64(*ref.freshness_ts);
  w.Bytes(ref.integrity_token);
}

inline Result<StateReference> RRef(BinaryReader& r) {
  StateReference ref;
  auto ns = r.Str(kMaxText);
  auto oid = r.Str(kMaxText);
  auto gen = r.U64();
  auto type = r.U32();
  if (!ns || !oid || !gen || !type) return Corrupt<StateReference>("reference");
  if (*type > static_cast<std::uint32_t>(StateReference::Type::kApplication))
    return Corrupt<StateReference>("reference type");
  auto compat = RCompat(r);
  if (!compat) return Corrupt<StateReference>("reference compatibility");
  auto hint = r.Str(kMaxText);
  auto fresh = r.U8();
  if (!hint || !fresh) return Corrupt<StateReference>("reference");
  if (*fresh) {
    auto ts = r.U64();
    if (!ts) return Corrupt<StateReference>("reference freshness");
    ref.freshness_ts = *ts;
  }
  auto token = r.Str(kMaxText);
  if (!token) return Corrupt<StateReference>("reference integrity token");
  ref.ns = std::move(*ns);
  ref.object_id = std::move(*oid);
  ref.generation = *gen;
  ref.type = static_cast<StateReference::Type>(*type);
  ref.compatibility = std::move(*compat);
  ref.location_hint = std::move(*hint);
  ref.integrity_token = std::move(*token);
  return ref;
}

inline void WSeg(BinaryWriter& w, const PrefixSegment& s) {
  w.U64(s.id.high());
  w.U64(s.id.low());
  w.U64(s.token_offset);
  w.U64(s.token_count);
  w.RawBytes(s.content_hash.data(), s.content_hash.size());
  w.U8(s.state_ref ? 1 : 0);
  if (s.state_ref) WRef(w, *s.state_ref);
  w.U64(s.generation);
  w.U8(s.active ? 1 : 0);
}

inline Result<PrefixSegment> RSeg(BinaryReader& r) {
  PrefixSegment s;
  auto hi = r.U64();
  auto lo = r.U64();
  auto off = r.U64();
  auto cnt = r.U64();
  if (!hi || !lo || !off || !cnt) return Corrupt<PrefixSegment>("segment");
  auto h = r.ReadRaw(s.content_hash.size());
  if (!h) return Corrupt<PrefixSegment>("segment hash");
  std::copy(h->begin(), h->end(), s.content_hash.begin());
  auto has = r.U8();
  if (!has) return Corrupt<PrefixSegment>("segment");
  if (*has) {
    auto ref = RRef(r);
    if (!ref) return Corrupt<PrefixSegment>("segment reference");
    s.state_ref = std::move(*ref);
  }
  auto gen = r.U64();
  auto act = r.U8();
  if (!gen || !act) return Corrupt<PrefixSegment>("segment");
  s.id = prefix_fabric::PrefixId(*hi, *lo);
  s.token_offset = *off;
  s.token_count = *cnt;
  s.generation = *gen;
  s.active = *act != 0;
  return s;
}

}  // namespace pf_internal

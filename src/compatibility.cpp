// Prefix Fabric - compatibility key implementation.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "prefix_fabric/compatibility.hpp"

#include <algorithm>

namespace prefix_fabric {

namespace {

using Extra = std::vector<std::pair<std::string, std::string>>;

Extra Sorted(const Extra& e) {
  Extra s = e;
  std::sort(s.begin(), s.end());
  return s;
}

// The text of one field inside Identity(). '|' separates the fields there, so a
// '|' that belongs to the text is written twice. Any other text is unchanged.
std::string Field(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    out.push_back(ch);
    if (ch == '|') out.push_back(ch);
  }
  return out;
}

}  // namespace

bool CompatibilityKey::operator==(const CompatibilityKey& o) const {
  return model == o.model && tokenizer == o.tokenizer &&
         tokenization_version == o.tokenization_version &&
         vocabulary == o.vocabulary &&
         special_token_policy == o.special_token_policy &&
         prompt_template == o.prompt_template &&
         position_encoding == o.position_encoding &&
         kv_layout == o.kv_layout && runtime_format == o.runtime_format &&
         (extra == o.extra || (extra.size() == o.extra.size() && Sorted(extra) == Sorted(o.extra)));
}

bool CompatibilityKey::operator<(const CompatibilityKey& o) const {
  if (model != o.model) return model < o.model;
  if (tokenizer != o.tokenizer) return tokenizer < o.tokenizer;
  if (tokenization_version != o.tokenization_version) return tokenization_version < o.tokenization_version;
  if (vocabulary != o.vocabulary) return vocabulary < o.vocabulary;
  if (special_token_policy != o.special_token_policy) return special_token_policy < o.special_token_policy;
  if (prompt_template != o.prompt_template) return prompt_template < o.prompt_template;
  if (position_encoding != o.position_encoding) return position_encoding < o.position_encoding;
  if (kv_layout != o.kv_layout) return kv_layout < o.kv_layout;
  if (runtime_format != o.runtime_format) return runtime_format < o.runtime_format;
  return Sorted(extra) < Sorted(o.extra);
}

std::string CompatibilityKey::Identity() const {
  // Deterministic field order; extra pairs sorted by key. Two different keys never
  // give the same text.
  std::string out = "model=" + Field(model);
  out += "|tokenizer=" + Field(tokenizer);
  out += "|tokver=" + Field(tokenization_version);
  out += "|vocab=" + Field(vocabulary);
  out += "|special=" + Field(special_token_policy);
  out += "|prompt=" + Field(prompt_template);
  out += "|posenc=" + Field(position_encoding);
  out += "|kv=" + Field(kv_layout);
  out += "|runtime=" + Field(runtime_format);
  const Extra sorted = Sorted(extra);
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    const std::string name = Field(sorted[i].first);
    out += "|x" + std::to_string(i);
    // The first ':' ends the name. A name with a ':' in it says how long it is.
    if (name.find(':') != std::string::npos) out += ":" + std::to_string(name.size());
    out += "=" + name + ":" + Field(sorted[i].second);
  }
  return out;
}

ContentHash CompatibilityKey::IdentityHash() const {
  std::string id = Identity();
  return Sha256::HashBytes(id.data(), id.size());
}

}  // namespace prefix_fabric

// Prefix Fabric - remote prefix directory client.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "prefix_fabric/error.hpp"
#include "prefix_fabric/id.hpp"
#include "prefix_fabric/match.hpp"
#include "prefix_fabric/record.hpp"
#include "prefix_fabric/state_reference.hpp"
#include "prefix_fabric/statistics.hpp"

namespace prefix_fabric {

// A framed TCP client to a coordinator. All operations carry the client boot id
// so the coordinator can fence stale authorities. It can be used from several
// threads; requests take turns.
//
// A request that gets no answer within timeout_ms fails with kNetworkTimeout. After
// a failed transfer the client is disconnected: a change may or may not have been
// made, and Connect has to be called again.
class PrefixClient {
 public:
  struct Options { std::string host = "127.0.0.1"; std::uint16_t port = 0; int timeout_ms = 5000; std::uint64_t max_frame_bytes = 32 * 1024 * 1024; };
  explicit PrefixClient(const Options& options);
  ~PrefixClient();
  PrefixClient(const PrefixClient&) = delete;
  PrefixClient& operator=(const PrefixClient&) = delete;

  // One node per name: registering with a new boot id ends the authority of the old
  // one. An empty name stands for the boot id.
  Result<void> Connect(const std::string& boot_id, const std::string& node_name = {});
  void Close();
  bool Connected() const;
  std::uint64_t Epoch() const;

  Result<PrefixRecord> Publish(const CompatibilityKey& compat, const TokenSequence& tokens,
                               const std::vector<StateReference>& refs = {}, const std::string& provenance = {});
  // The match carries the matched tokens, the rest of the request and the state
  // references of the prefix (a stale one has freshness 0).
  Result<PrefixMatch> LongestMatch(const TokenSequence& request, const CompatibilityKey& compat);
  Result<PrefixMatch> ExactMatch(const TokenSequence& request, const CompatibilityKey& compat);
  Result<void> Invalidate(const PrefixId& id, bool subtree);
  // Returns every reference of the prefix.
  Result<std::vector<StateReference>> AttachState(const PrefixId& id, const StateReference& ref);
  Result<void> RetireState(const PrefixId& id, const StateReference& ref);
  Result<void> Heartbeat();
  Result<PrefixRecord> Get(const PrefixId& id);
  Result<std::vector<PrefixId>> List();
  Result<RuntimeStatistics> Stats();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace prefix_fabric

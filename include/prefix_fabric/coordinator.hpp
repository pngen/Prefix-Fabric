// Prefix Fabric - distributed prefix directory coordinator.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "prefix_fabric/error.hpp"
#include "prefix_fabric/id.hpp"
#include "prefix_fabric/policy.hpp"
#include "prefix_fabric/segment.hpp"
#include "prefix_fabric/state_reference.hpp"
#include "prefix_fabric/store.hpp"

namespace prefix_fabric {

// The coordinator is the authoritative metadata authority for a distributed
// prefix directory. Nodes register with a boot identity and issue remote
// publish/lookup/invalidate/attach/retire/get/list operations.
//
// Stale authorities are fenced by the boot id: only a registered one is served. A
// registration ends with its connection, with the coordinator (each start is a new
// epoch that knows none of the earlier boot ids), and when a node of the same name
// registers with a new boot id. A boot id that was replaced that way cannot
// register again in the same epoch.
class PrefixCoordinator {
 public:
  struct Options {
    Namespace ns = "default";
    CompatibilityKey default_compat;
    // Optional; empty => in-memory only. The file is loaded by the first Start, which
    // fails when the file exists but cannot be used. It is saved by Stop and, while
    // there are changes, every save_interval_ms.
    std::string persistence_path;
    int save_interval_ms = 1000;
    std::uint16_t listen_port = 0;  // 0 => ephemeral
    std::string bind_host = "127.0.0.1";  // "0.0.0.0" => every interface
    std::size_t max_connections = 1024;     // more are closed at once
    int io_timeout_ms = 30000;              // for the rest of a started frame and for a reply
    SegmentationConfig segmentation;
    CapacityPolicy capacity = CapacityPolicy::Defaults();
    EvictionConfig eviction;
  };

  explicit PrefixCoordinator(const Options& options);
  ~PrefixCoordinator();
  PrefixCoordinator(const PrefixCoordinator&) = delete;
  PrefixCoordinator& operator=(const PrefixCoordinator&) = delete;

  // Bind and start the accept loop. Returns the bound port. kInvalidState when it
  // is already running. It can be started again after Stop.
  Result<std::uint16_t> Start();
  // Ends every connection and saves to persistence_path. Save reports a failure.
  void Stop();
  bool Running() const;
  // Saves to persistence_path now. kInvalidState without one.
  Result<void> Save();

  std::uint64_t Epoch() const;     // grows with every start
  std::size_t NodeCount() const;   // boot ids registered now
  Result<RuntimeStatistics> Stats() const;
  PrefixStore& Store();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace prefix_fabric

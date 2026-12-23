// Prefix Fabric - CLI.
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
//
// Results go to stdout, errors to stderr. Exit codes: 0 done, 1 wrong usage,
// 2 the service cannot be started or reached, 3 the change was refused,
// 4 the remote match failed, 5 not found, 6 a state file cannot be read or written.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "prefix_fabric/coordinator.hpp"
#include "prefix_fabric/node.hpp"
#include "prefix_fabric/store.hpp"
#include "prefix_fabric/version.hpp"

using namespace prefix_fabric;

namespace {

using ull = unsigned long long;

struct Failure { int code; std::string text; };

struct Command {
  const char* name;
  const char* options;  // names separated by spaces; '!' required, '?' a flag without a value
  const char* help;
};

constexpr const char* kCompatOptions = " --model --tokenizer --vocab --kv-layout";

const Command kCommands[] = {
    {"info", "", "version and copyright"},
    {"add", "--tokens! --state --compat", "store a prefix"},
    {"match", "--tokens! --state --compat", "longest stored prefix of the tokens"},
    {"longest-match", "--tokens! --state --compat", "same as match"},
    {"explain", "--tokens! --state --compat", "the reuse plan for the tokens"},
    {"get", "--id! --state", "one prefix"},
    {"list", "--state", "every active prefix"},
    {"ancestors", "--id! --state", "the shorter prefixes above a prefix"},
    {"descendants", "--id! --state", "the longer prefixes below a prefix"},
    {"branches", "--id! --state", "the branch points on the way to a prefix"},
    {"segments", "--id! --state", "the segments of a prefix"},
    {"attach-state", "--id! --ns! --object! --gen --state --compat", "attach a state reference"},
    {"retire-state", "--id! --ns! --object! --gen --state", "retire a state reference"},
    {"invalidate", "--id! --subtree? --state", "make a prefix (and all below it) unusable"},
    {"stats", "--state", "counters"},
    {"snapshot", "--state", "totals of the active prefixes"},
    {"save", "--path! --state", "write the state to a file"},
    {"restore", "--path! --state", "read a file, and make it the state"},
    {"coordinator", "--port --host --persist --seconds --compat", "run a directory until Ctrl+C or for some seconds"},
    {"node", "--port! --host --coordinator --name --boot-id --publish? --tokens! --timeout-ms --compat", "publish to a directory, or match in it"},
    {"remote-publish", "--port! --host --coordinator --name --boot-id --tokens! --timeout-ms --compat", "publish to a directory"},
    {"remote-match", "--port! --host --coordinator --name --boot-id --tokens! --timeout-ms --compat", "longest prefix in a directory"},
};

void PrintUsage(std::FILE* to) {
  std::fprintf(to, "usage: prefix-fabric <command> [options]\n\n");
  for (const auto& c : kCommands) std::fprintf(to, "  %-15s %s\n", c.name, c.help);
  std::fprintf(to,
               "\noptions:\n"
               "  --state FILE        the store to work on; add creates it (default: an empty store)\n"
               "  --tokens \"1 2 3\"    token ids, separated by spaces or commas\n"
               "  --id HEX            the 32 digits that add prints\n"
               "  --ns NAME --object ID [--gen N]   the state object of a reference\n"
               "  --model, --tokenizer, --vocab, --kv-layout TEXT   compatibility identity\n"
               "  --port N --host ADDRESS           the directory (host 127.0.0.1)\n"
               "  --persist FILE      where the coordinator keeps its directory\n"
               "  --seconds N         stop the coordinator after N seconds\n"
               "  --name NAME --boot-id ID          identity of a node\n");
}

class Args {
 public:
  Args(const Command& cmd, const std::vector<std::string>& a) {
    struct Rule { bool required = false, flag = false; };
    std::map<std::string, Rule> rules;
    std::string spec = cmd.options;
    if (const auto at = spec.find(" --compat"); at != std::string::npos) spec.replace(at, 9, kCompatOptions);
    for (std::size_t i = 0; i < spec.size();) {
      std::size_t e = std::min(spec.find(' ', i), spec.size());
      std::string name = spec.substr(i, e - i);
      Rule rule;
      if (!name.empty() && name.back() == '!') { rule.required = true; name.pop_back(); }
      if (!name.empty() && name.back() == '?') { rule.flag = true; name.pop_back(); }
      if (!name.empty()) rules[name] = rule;
      i = e + 1;
    }
    for (std::size_t i = 1; i < a.size(); ++i) {
      const auto it = rules.find(a[i]);
      if (it == rules.end()) throw Failure{1, "unknown option for " + a[0] + ": " + a[i]};
      if (values_.count(a[i])) throw Failure{1, "option given twice: " + a[i]};
      if (it->second.flag) { values_[a[i]] = ""; continue; }
      if (i + 1 >= a.size() || a[i + 1].rfind("--", 0) == 0) throw Failure{1, "missing value for " + a[i]};
      if (a[i + 1].empty()) throw Failure{1, "empty value for " + a[i]};
      values_[a[i]] = a[i + 1];
      ++i;
    }
    for (const auto& r : rules)
      if (r.second.required && !values_.count(r.first)) throw Failure{1, "missing " + r.first};
  }

  bool Has(const std::string& name) const { return values_.count(name) != 0; }
  std::string Text(const std::string& name, const std::string& fallback = {}) const {
    const auto it = values_.find(name);
    return it == values_.end() ? fallback : it->second;
  }
  std::uint64_t Number(const std::string& name, std::uint64_t fallback, std::uint64_t min, std::uint64_t max) const {
    const auto it = values_.find(name);
    return it == values_.end() ? fallback : ParseNumber(it->second, name, min, max);
  }

  static std::uint64_t ParseNumber(std::string_view s, const std::string& what, std::uint64_t min, std::uint64_t max) {
    std::uint64_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || v < min || v > max)
      throw Failure{1, what + " must be a number from " + std::to_string(min) + " to " + std::to_string(max) + ": " + std::string(s)};
    return v;
  }

 private:
  std::map<std::string, std::string> values_;
};

CompatibilityKey CompatFromArgs(const Args& a) {
  CompatibilityKey c;
  c.model = a.Text("--model", "cli-model");
  c.tokenizer = a.Text("--tokenizer", "cli-tok");
  c.vocabulary = a.Text("--vocab", "cli-vocab");
  c.kv_layout = a.Text("--kv-layout", "gqa");
  c.tokenization_version = "1";
  c.special_token_policy = "default";
  c.prompt_template = "none";
  c.position_encoding = "rope";
  c.runtime_format = "pf-cpp";
  return c;
}

TokenSequence Tokens(const Args& a) {
  const std::string s = a.Text("--tokens");
  TokenSequence t;
  for (std::size_t i = 0; i < s.size();) {
    const std::size_t from = s.find_first_not_of(" ,", i);
    if (from == std::string::npos) break;
    const std::size_t to = std::min(s.find_first_of(" ,", from), s.size());
    t.push_back(static_cast<TokenId>(Args::ParseNumber(std::string_view(s).substr(from, to - from), "a token", 0, std::numeric_limits<TokenId>::max())));
    i = to;
  }
  if (t.empty()) throw Failure{1, "--tokens names no token"};
  return t;
}

PrefixId Id(const Args& a) {
  auto id = PrefixId::Parse(a.Text("--id"));
  if (id.is_err()) throw Failure{1, "--id must be 32 lower-case hex digits: " + a.Text("--id")};
  return id.value();
}

template <typename T>
T Need(Result<T> r, int code, const char* what) {
  if (r.is_err()) throw Failure{r.error().code() == ErrorCode::kNotFound ? 5 : code, std::string(what) + ": " + r.error().ToString()};
  return std::move(r.value());
}
void Need(const Result<void>& r, int code, const char* what) {
  if (r.is_err()) throw Failure{r.error().code() == ErrorCode::kNotFound ? 5 : code, std::string(what) + ": " + r.error().ToString()};
}

std::string TokensStr(const TokenSequence& t) {
  std::string s;
  for (std::size_t i = 0; i < t.size(); ++i) { if (i) s += ' '; s += std::to_string(t[i]); }
  return s;
}

std::atomic<bool> g_stop{false};
void OnSignal(int) { g_stop = true; }

int RunCoordinator(const Args& a) {
  PrefixCoordinator::Options o;
  o.ns = "cli";
  o.default_compat = CompatFromArgs(a);
  o.persistence_path = a.Text("--persist");
  o.listen_port = static_cast<std::uint16_t>(a.Number("--port", 0, 0, 65535));
  o.bind_host = a.Text("--host", "127.0.0.1");
  const std::uint64_t seconds = a.Number("--seconds", 0, 1, 31536000);
  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);
#ifdef SIGBREAK
  std::signal(SIGBREAK, OnSignal);
#endif
  PrefixCoordinator coord(o);
  auto p = coord.Start();
  if (p.is_err()) throw Failure{2, "coordinator start failed: " + p.error().ToString()};
  std::printf("PORT %u\n", static_cast<unsigned>(p.value()));
  std::fflush(stdout);
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (!g_stop.load() && (seconds == 0 || std::chrono::steady_clock::now() < end))
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  coord.Stop();
  if (!o.persistence_path.empty()) Need(coord.Save(), 6, "save failed");
  std::printf("STOPPED\n");
  return 0;
}

int RunNode(const Args& a, bool publish) {
  if (a.Has("--host") && a.Has("--coordinator")) throw Failure{1, "--host and --coordinator are the same option"};
  PrefixNode::Options o;
  o.ns = "cli";
  o.default_compat = CompatFromArgs(a);
  o.coordinator_host = a.Text("--host", a.Text("--coordinator", "127.0.0.1"));
  o.coordinator_port = static_cast<std::uint16_t>(a.Number("--port", 0, 1, 65535));
  o.node_name = a.Text("--name");
  o.boot_id = a.Text("--boot-id");
  o.timeout_ms = static_cast<int>(a.Number("--timeout-ms", 5000, 1, 3600000));
  const TokenSequence tokens = Tokens(a);
  PrefixNode node(o);
  if (auto st = node.Start(); st.is_err()) throw Failure{2, "node start failed: " + st.error().ToString()};
  if (publish) {
    auto r = node.Publish(o.default_compat, tokens, {}, "cli-publish");
    if (r.is_err()) throw Failure{3, "publish failed: " + r.error().ToString()};
    std::printf("PUBLISHED %s tokens=%llu\n", r.value().id.ToString().c_str(), static_cast<ull>(r.value().token_count));
    return 0;
  }
  auto m = node.RemoteLongestMatch(tokens, o.default_compat);
  if (m.is_err()) throw Failure{4, "match failed: " + m.error().ToString()};
  if (m.value().is_matched()) std::printf("MATCH %s matched_tokens=%llu\n", m.value().id().ToString().c_str(), static_cast<ull>(m.value().matched_token_count()));
  else std::printf("NO_MATCH\n");
  return 0;
}

int RunLocal(const std::string& cmd, const Args& a) {
  PrefixStore::Options o;
  o.ns = "cli";
  o.default_compat = CompatFromArgs(a);
  o.segmentation.policy = SegmentationPolicy::kFixed;
  o.segmentation.fixed_size = 16;
  PrefixStore store(o);
  const std::string state = a.Text("--state");
  if (!state.empty() && cmd != "restore") {
    auto r = store.LoadFromFile(state);
    // add starts a new state. A file that cannot be read is never written over.
    if (r.is_err() && !(cmd == "add" && r.error().code() == ErrorCode::kNotFound))
      throw Failure{6, "cannot read the state: " + r.error().ToString()};
  }
  const auto save = [&] { if (!state.empty()) Need(store.SaveToFile(state), 6, "cannot save the state"); };
  const auto lines = [](const char* label, const std::vector<PrefixRecord>& records) {
    for (const auto& x : records) std::printf("%s %s len=%llu\n", label, x.id.ToString().c_str(), static_cast<ull>(x.token_count));
  };

  if (cmd == "add") {
    const auto r = Need(store.Add(o.default_compat, Tokens(a), {}, "cli"), 3, "add failed");
    save();
    std::printf("ADDED %s tokens=%llu\n", r.id.ToString().c_str(), static_cast<ull>(r.token_count));
  } else if (cmd == "match" || cmd == "longest-match") {
    const auto m = store.LongestPrefixMatch(Tokens(a));
    if (m.is_matched()) std::printf("MATCH %s matched_tokens=%llu exact=%d\n", m.id().ToString().c_str(), static_cast<ull>(m.matched_token_count()), m.exact() ? 1 : 0);
    else std::printf("NO_MATCH\n");
  } else if (cmd == "explain") {
    const auto p = store.BuildReusePlan(Tokens(a));
    std::printf("matched=%d matched_tokens=%llu exact=%d confidence=%f usable_refs=%zu stale_refs=%zu\n", p.matched ? 1 : 0,
                static_cast<ull>(p.matched_token_count), p.exact_match ? 1 : 0, static_cast<double>(p.confidence), p.usable_refs.size(), p.stale_refs.size());
  } else if (cmd == "get") {
    const auto r = Need(store.Get(Id(a)), 5, "get failed");
    std::printf("ID %s gen=%llu tokens=%llu [%s]\n", r.id.ToString().c_str(), static_cast<ull>(r.generation), static_cast<ull>(r.token_count), TokensStr(r.tokens).c_str());
  } else if (cmd == "list") {
    const auto r = Need(store.ListAll(), 3, "list failed");
    std::printf("count=%zu\n", r.size());
    for (const auto& rec : r) std::printf("  %s tokens=%llu\n", rec.id.ToString().c_str(), static_cast<ull>(rec.token_count));
  } else if (cmd == "ancestors") {
    lines("anc", Need(store.Ancestors(Id(a)), 3, "ancestors failed"));
  } else if (cmd == "descendants") {
    lines("desc", Need(store.Descendants(Id(a)), 3, "descendants failed"));
  } else if (cmd == "branches") {
    lines("branch", Need(store.BranchPoints(Id(a)), 3, "branches failed"));
  } else if (cmd == "segments") {
    for (const auto& s : Need(store.Segments(Id(a)), 3, "segments failed"))
      std::printf("seg off=%llu len=%llu\n", static_cast<ull>(s.token_offset), static_cast<ull>(s.token_count));
  } else if (cmd == "attach-state" || cmd == "retire-state") {
    StateReference ref;
    ref.ns = a.Text("--ns");
    ref.object_id = a.Text("--object");
    ref.type = StateReference::Type::kKvFabric;
    if (cmd == "attach-state") {
      ref.generation = a.Number("--gen", 1, 1, std::numeric_limits<std::uint64_t>::max());
      ref.compatibility = o.default_compat;
      const auto refs = Need(store.AttachState(Id(a), ref), 3, "attach failed");
      save();
      std::printf("OK attached=%zu\n", refs.size());
    } else {
      ref.generation = a.Number("--gen", 0, 1, std::numeric_limits<std::uint64_t>::max());  // 0: whichever is attached
      Need(store.RetireState(Id(a), ref), 3, "retire failed");
      save();
      std::printf("OK\n");
    }
  } else if (cmd == "invalidate") {
    Need(store.Invalidate(Id(a), a.Has("--subtree")), 3, "invalidate failed");
    save();
    std::printf("OK\n");
  } else if (cmd == "stats") {
    const auto s = store.RuntimeStats();
    std::printf("prefixes=%llu segments=%llu nodes=%llu refs=%llu footprint=%llu\n", static_cast<ull>(s.prefix_count), static_cast<ull>(s.segment_count),
                static_cast<ull>(s.node_count), static_cast<ull>(s.state_reference_count), static_cast<ull>(s.token_index_footprint_bytes));
  } else if (cmd == "snapshot") {
    const auto sn = store.Snapshot();
    std::printf("snapshot records=%llu segments=%llu tokens=%llu refs=%llu\n", static_cast<ull>(sn.prefix_count), static_cast<ull>(sn.segment_count),
                static_cast<ull>(sn.token_count), static_cast<ull>(sn.state_reference_count));
  } else if (cmd == "save") {
    Need(store.SaveToFile(a.Text("--path")), 6, "save failed");
    std::printf("save OK\n");
  } else {  // restore
    auto r = store.LoadFromFile(a.Text("--path"));
    if (r.is_err()) throw Failure{6, "restore failed: " + r.error().ToString()};
    save();
    std::printf("restore OK count=%llu\n", static_cast<ull>(r.value()));
  }
  return 0;
}

int Run(const std::vector<std::string>& a) {
  if (a.empty()) { PrintUsage(stderr); return 1; }
  if (a[0] == "help" || a[0] == "--help" || a[0] == "-h") { PrintUsage(stdout); return 0; }
  const Command* cmd = nullptr;
  for (const auto& c : kCommands) if (a[0] == c.name) cmd = &c;
  if (!cmd) throw Failure{1, "unknown command: " + a[0] + " (prefix-fabric help lists them)"};
  const Args args(*cmd, a);
  if (a[0] == "info") { std::printf("Prefix Fabric %s\n%s\n", kVersion, kCopyright); return 0; }
  if (a[0] == "coordinator") return RunCoordinator(args);
  if (a[0] == "node") return RunNode(args, args.Has("--publish"));
  if (a[0] == "remote-publish") return RunNode(args, true);
  if (a[0] == "remote-match") return RunNode(args, false);
  return RunLocal(a[0], args);
}

}  // namespace

int main(int argc, char** argv) {
  int rc = 0;
  try {
    rc = Run(std::vector<std::string>(argv + std::min(argc, 1), argv + argc));
  } catch (const Failure& f) {
    std::fprintf(stderr, "prefix-fabric: %s\n", f.text.c_str());
    return f.code;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "prefix-fabric: %s\n", e.what());
    return 3;
  }
  if (std::fflush(stdout) != 0) {
    std::fprintf(stderr, "prefix-fabric: cannot write the output\n");
    return 3;
  }
  return rc;
}

// Prefix Fabric - the command line program (Windows).
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "process.hpp"
#include "test_util.hpp"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

struct Ran { long code; std::string out; };

Ran Cli(const std::string& args) {
  pftest::Process p(std::string("\"") + PF_CLI_EXE + "\" " + args);
  const long code = p.Wait();
  return {code, p.output()};
}
bool Has(const Ran& r, const char* text) { return r.out.find(text) != std::string::npos; }

std::string IdOf(const Ran& r) {
  const auto at = r.out.find("ADDED ");
  return at == std::string::npos ? std::string(32, '0') : r.out.substr(at + 6, 32);
}

// A folder of its own for one case.
struct Folder {
  std::filesystem::path path;
  explicit Folder(const char* name) : path(name) { Clean(); std::filesystem::create_directory(path); }
  ~Folder() { Clean(); }
  void Clean() { std::error_code ec; std::filesystem::remove_all(path, ec); }
  std::string File(const char* name) const { return (path / name).string(); }
};

}  // namespace

PF_TEST(Cli_WrongUsageIsRefused) {
  for (const char* args : {"", "nonsense", "list --stat x", "match", "match --tokens", "match --tokens \"1 2x\"",
                           "match --tokens \"4294967296\"", "match --tokens \" , \"", "match --tokens 1 --tokens 2",
                           "get --id 12", "list extra", "node --tokens 1", "node --port 0 --tokens 1",
                           "node --port 70000 --tokens 1", "coordinator --port 1x", "add --tokens 1 --state"}) {
    const Ran r = Cli(args);
    if (r.code != 1 || r.out.empty()) std::printf("    arguments: %s -> %ld\n", args, r.code);
    CHECK_EQ(r.code, 1);
    CHECK(!r.out.empty());
  }
  CHECK_EQ(Cli("help").code, 0);
  CHECK_EQ(Cli("info").code, 0);
}

PF_TEST(Cli_StateFile) {
  Folder dir("pf_cli_state");
  const std::string state = " --state \"" + dir.File("s.pfx") + "\"";
  CHECK_EQ(Cli("list" + state).code, 6);  // no such file
  const Ran a = Cli("add --tokens \"1 2 3\"" + state);
  CHECK_EQ(a.code, 0);
  const Ran b = Cli("add --tokens \"1,2,3,4\"" + state);
  CHECK_EQ(b.code, 0);
  CHECK(Has(Cli("match --tokens \"1 2 3 9\"" + state), "matched_tokens=3 exact=0"));
  CHECK(Has(Cli("list" + state), "count=2"));
  CHECK(Has(Cli("descendants --id " + IdOf(a) + state), IdOf(b).c_str()));
  CHECK_EQ(Cli("get --id " + std::string(32, '0') + state).code, 5);
  const std::string obj = " --id " + IdOf(a) + " --ns kv --object o1";
  CHECK(Has(Cli("attach-state" + obj + " --gen 3" + state), "OK attached=1"));
  CHECK(Has(Cli("stats" + state), "refs=1"));
  CHECK_EQ(Cli("attach-state" + obj + " --gen 2" + state).code, 3);
  CHECK_EQ(Cli("retire-state" + obj + state).code, 0);
  CHECK_EQ(Cli("retire-state" + obj + state).code, 5);
  CHECK_EQ(Cli("invalidate --id " + IdOf(a) + " --subtree" + state).code, 0);
  CHECK(Has(Cli("match --tokens \"1 2 3 4\"" + state), "NO_MATCH"));
}

PF_TEST(Cli_UnreadableStateIsKept) {
  Folder dir("pf_cli_broken");
  const std::string text = "not an index";
  { std::ofstream f(dir.File("s.pfx"), std::ios::binary); f << text; }
  CHECK_EQ(Cli("add --tokens 1 --state \"" + dir.File("s.pfx") + "\"").code, 6);
  CHECK_EQ(Cli("list --state \"" + dir.File("s.pfx") + "\"").code, 6);
  std::ifstream f(dir.File("s.pfx"), std::ios::binary);
  const std::string now((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  CHECK(now == text);
}

PF_TEST(Cli_SaveAndRestore) {
  Folder dir("pf_cli_copy");
  const std::string a = "\"" + dir.File("a.pfx") + "\"", b = "\"" + dir.File("b.pfx") + "\"", c = "\"" + dir.File("c.pfx") + "\"";
  CHECK_EQ(Cli("add --tokens \"5 6\" --state " + a).code, 0);
  CHECK_EQ(Cli("save --path " + b + " --state " + a).code, 0);
  CHECK(Has(Cli("restore --path " + b + " --state " + c), "restore OK count=1"));
  CHECK(Has(Cli("list --state " + c), "count=1"));
  CHECK_EQ(Cli("save --path \"" + dir.File("no/such/x.pfx") + "\" --state " + a).code, 6);
  CHECK_EQ(Cli("restore --path \"" + dir.File("missing.pfx") + "\"").code, 6);
}

PF_TEST(Cli_CoordinatorStopsAndSaves) {
  Folder dir("pf_cli_coord");
  const std::string file = "\"" + dir.File("d.pfx") + "\"";
  pftest::Process coord(std::string("\"") + PF_CLI_EXE + "\" coordinator --seconds 3 --persist " + file);
  CHECK(coord.WaitForText("\n"));
  const auto at = coord.output().find("PORT ");
  CHECK(at != std::string::npos);
  if (at == std::string::npos) return;
  const std::string port = std::to_string(std::stoi(coord.output().substr(at + 5)));
  CHECK_EQ(Cli("remote-publish --port " + port + " --tokens \"1 2 3\"").code, 0);
  CHECK(Has(Cli("remote-match --port " + port + " --tokens \"1 2 3 4\""), "matched_tokens=3"));
  CHECK_EQ(coord.Wait(), 0);
  CHECK(coord.output().find("STOPPED") != std::string::npos);
  CHECK(Has(Cli("list --state " + file), "count=1"));
}

#ifdef _MSC_VER  // the manifest that sets the code page is embedded by this linker only
PF_TEST(Cli_AnyFileName) {
  const std::filesystem::path dir = std::filesystem::path(L"pf_cli_w\u00f6rk-\u4fdd\u5b58");
  std::filesystem::remove_all(dir);
  std::filesystem::create_directory(dir);
  const auto u8 = (dir / "s.pfx").u8string();
  const std::string state = " --state \"" + std::string(u8.begin(), u8.end()) + "\"";
  CHECK_EQ(Cli("add --tokens \"1 2\"" + state).code, 0);
  CHECK(Has(Cli("list" + state), "count=1"));
  CHECK(std::filesystem::exists(dir / "s.pfx"));
  std::filesystem::remove_all(dir);
}
#endif

int main(int argc, char** argv) { return pftest::RunAll(argc, argv); }

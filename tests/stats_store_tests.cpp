// stats_store merge/parse tested through the public MergeAppStatsJson.
// Real stats_store.cpp; only Log/FileUtil edges are faked (merge is pure).
#include "stats_store.h"
#include "json.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---- fakes for leaf deps ----
// FileUtil is header-inline over Platform(); the real platform_linux.cpp
// provides it. MetadataSync atomics live in metadata_sync.cpp (real, tiny).
namespace Log {
void Write(const char*, ...) {}
}
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

std::string BuildJson(const std::string& stats, const std::string& ach,
                      const std::string& playtime, uint32_t crc = 111) {
  return "{\"crc_stats\":" + std::to_string(crc) +
         ",\"stats\":" + stats +
         ",\"achievements\":" + ach +
         ",\"playtime\":" + playtime + "}";
}

Json::Value Parse(const std::string& s) { return Json::Parse(s); }
uint32_t U32(const Json::Value& v, const char* k) { return (uint32_t)v[k].integer(); }

const Json::Value* FindStat(const Json::Value& root, uint32_t id) {
  for (size_t i = 0; i < root["stats"].size(); i++)
    if (U32(root["stats"][i], "id") == id) return &root["stats"][i];
  return nullptr;
}

void TestDegenerateSides() {
  using namespace StatsStore;
  const std::string good = BuildJson("[]", "[]", "{}");
  CHECK0(MergeAppStatsJson("", good) == good);
  CHECK0(MergeAppStatsJson(good, "") == good);
  CHECK0(MergeAppStatsJson("", "") == "");
  CHECK0(MergeAppStatsJson("not json", "") == "");
  CHECK0(MergeAppStatsJson("", "not json") == "not json");
  CHECK0(MergeAppStatsJson("not json", good) == good);
}

// Playtime is union/max per device+platform and never goes backwards.
void TestPlaytimeMonotonicUnion() {
  using namespace StatsStore;
  const std::string base = BuildJson("[]", "[]",
      "{\"minutes_forever\":100,\"minutes_2weeks\":10,\"last_played\":500,"
      "\"windows\":100,\"mac\":0,\"linux\":0,"
      "\"per_device\":{\"devA\":{\"windows\":60,\"mac\":0,\"linux\":0},"
      "\"devB\":{\"windows\":40,\"mac\":0,\"linux\":0}}}");
  const std::string incoming = BuildJson("[]", "[]",
      "{\"minutes_forever\":90,\"minutes_2weeks\":5,\"last_played\":400,"
      "\"windows\":90,\"mac\":0,\"linux\":0,"
      "\"per_device\":{\"devA\":{\"windows\":50,\"mac\":0,\"linux\":0},"
      "\"devC\":{\"windows\":30,\"mac\":0,\"linux\":0}}}");
  auto merged = Parse(MergeAppStatsJson(base, incoming));
  const auto& pt = merged["playtime"];
  // devA max(60,50)=60, devB 40, devC 30 -> forever 130, above both sides.
  CHECK0(U32(pt, "minutes_forever") == 130);
  CHECK0(U32(pt, "windows") == 130);
  CHECK0(U32(pt, "last_played") == 500);
  CHECK0(pt["per_device"]["devA"]["windows"].integer() == 60);
  CHECK0(pt["per_device"]["devC"]["windows"].integer() == 30);
  // No day buckets anywhere: two-week takes the legacy max.
  CHECK0(U32(pt, "minutes_2weeks") == 10);
}

// Legacy-only blob (synthetic __legacy_* buckets) must be discounted by the
// already-attributed real-device total, or minutes double-count (51033
// migrated + 17011 legacy = phantom 68044 in the reported bug).
void TestLegacyDiscount() {
  using namespace StatsStore;
  const std::string real = BuildJson("[]", "[]",
      "{\"minutes_forever\":51033,\"windows\":51033,"
      "\"per_device\":{\"devA\":{\"windows\":51033,\"mac\":0,\"linux\":0}}}");
  const std::string legacy = BuildJson("[]", "[]",
      "{\"minutes_forever\":17011,\"windows\":17011,"
      "\"per_device\":{\"__legacy_windows\":{\"windows\":17011,\"mac\":0,\"linux\":0}}}");
  auto merged = Parse(MergeAppStatsJson(real, legacy));
  const auto& pt = merged["playtime"];
  CHECK0(U32(pt, "minutes_forever") == 51033);
  CHECK0(pt["per_device"]["__legacy_windows"]["windows"].integer() == 0);
}

// The reconcile-owned bucket is never adopted from the other side: it is
// recomputed from localconfig on each launch.
void TestReconcileOwnedNeverAdopted() {
  using namespace StatsStore;
  const std::string base = BuildJson("[]", "[]", "{}");
  const std::string incoming = BuildJson("[]", "[]",
      "{\"minutes_forever\":999,\"windows\":999,"
      "\"per_device\":{\"__migrated_localconfig\":{\"windows\":999,\"mac\":0,\"linux\":0}}}");
  auto merged = Parse(MergeAppStatsJson(base, incoming));
  const auto& pt = merged["playtime"];
  CHECK0(!pt["per_device"].has("__migrated_localconfig"));
  CHECK0(U32(pt, "minutes_forever") == 0);
}

// Day buckets: two-week total derives from buckets and can decay to zero
// (it is assigned, not max-merged, once daysTracked on either side).
void TestDayBucketsDeriveTwoWeeks() {
  using namespace StatsStore;
  // Day index far in the past: pruned by the rolling window.
  const std::string withDays = BuildJson("[]", "[]",
      "{\"minutes_forever\":100,\"minutes_2weeks\":77,"
      "\"per_device\":{\"devA\":{\"windows\":100,\"mac\":0,\"linux\":0,"
      "\"days\":{\"1\":100}}}}");
  const std::string empty = BuildJson("[]", "[]", "{}");
  auto merged = Parse(MergeAppStatsJson(withDays, empty));
  const auto& pt = merged["playtime"];
  CHECK0(U32(pt, "minutes_forever") == 100);
  CHECK0(U32(pt, "minutes_2weeks") == 0);
  // The expired bucket is pruned from the published shape too.
  CHECK0(pt["per_device"]["devA"]["days"].size() == 0);
}

// Achievements union: bits OR, first non-zero unlock time kept, names filled.
void TestAchievementsUnion() {
  using namespace StatsStore;
  const std::string base = BuildJson("[]",
      "[{\"stat_id\":9,\"bits\":1,\"unlock_times\":[100]}]", "{}");
  const std::string incoming = BuildJson("[]",
      "[{\"stat_id\":9,\"bits\":6,\"unlock_times\":[0,200,300],\"names\":[\"\",\"Second\",\"Third\"]}]",
      "{}");
  auto merged = Parse(MergeAppStatsJson(base, incoming));
  const auto& ach = merged["achievements"];
  CHECK0(ach.size() == 1);
  CHECK0(ach[size_t(0)]["bits"].integer() == 7);
  CHECK0(ach[size_t(0)]["unlock_times"][size_t(0)].integer() == 100);
  CHECK0(ach[size_t(0)]["unlock_times"][size_t(1)].integer() == 200);
  CHECK0(ach[size_t(0)]["unlock_times"][size_t(2)].integer() == 300);
  CHECK0(ach[size_t(0)]["names"][size_t(1)].str() == "Second");
  // Achievement bits are reconciled into the matching stat value.
  const std::string withStats = BuildJson("[{\"id\":9,\"value\":0}]",
      "[{\"stat_id\":9,\"bits\":5,\"unlock_times\":[]}]", "{}");
  auto m2 = Parse(MergeAppStatsJson(withStats, BuildJson("[]", "[]", "{}")));
  auto* st = FindStat(m2, 9);
  CHECK0(st != nullptr);
  if (st) CHECK0(U32(*st, "value") == 5);
}

// Stat merge strategies: OR, signed max, float max, overwrite last-wins.
void TestStatMergeStrategies() {
  using namespace StatsStore;
  const std::string base = BuildJson(
      "[{\"id\":1,\"value\":8,\"merge\":1},"      // BitwiseOr
      "{\"id\":2,\"value\":5,\"merge\":2},"       // MaxInt (signed)
      "{\"id\":3,\"value\":1065353216,\"merge\":3}," // MaxFloat: 1.0f
      "{\"id\":4,\"value\":10},"                 // Overwrite (default)
      "{\"id\":100,\"value\":4294967295,\"merge\":2}]", // MaxInt: -1 signed
      "[]", "{}");
  const std::string incoming = BuildJson(
      "[{\"id\":1,\"value\":3,\"merge\":1},"
      "{\"id\":2,\"value\":9,\"merge\":2},"
      "{\"id\":3,\"value\":1073741824,\"merge\":3}," // 2.0f wins
      "{\"id\":4,\"value\":20},"
      "{\"id\":100,\"value\":7,\"merge\":2},"     // 7 > -1 signed -> 7
      "{\"id\":5,\"value\":1}]",
      "[]", "{}");
  auto merged = Parse(MergeAppStatsJson(base, incoming));
  auto* s1 = FindStat(merged, 1); CHECK0(s1 && U32(*s1, "value") == 11);
  auto* s2 = FindStat(merged, 2); CHECK0(s2 && U32(*s2, "value") == 9);
  auto* s3 = FindStat(merged, 3); CHECK0(s3 && U32(*s3, "value") == 0x40000000u);
  auto* s4 = FindStat(merged, 4); CHECK0(s4 && U32(*s4, "value") == 20);
  auto* s100 = FindStat(merged, 100); CHECK0(s100 && U32(*s100, "value") == 7);
  auto* s5 = FindStat(merged, 5); CHECK0(s5 && U32(*s5, "value") == 1);
  // Merge method propagates to a stat that only had the default.
  const std::string noMethod = BuildJson("[{\"id\":7,\"value\":8}]", "[]", "{}");
  const std::string withOr = BuildJson("[{\"id\":7,\"value\":3,\"merge\":1}]", "[]", "{}");
  auto m2 = Parse(MergeAppStatsJson(noMethod, withOr));
  auto* s7 = FindStat(m2, 7);
  CHECK0(s7 && U32(*s7, "value") == 11);
  CHECK0(s7 && s7->has("merge") && U32(*s7, "merge") == 1);
}

// Merged crc is recomputed (neither side's stale token survives) and the
// result is stable under re-merge and order swap.
void TestCrcRecomputedAndIdempotent() {
  using namespace StatsStore;
  const std::string a = BuildJson("[{\"id\":1,\"value\":1}]", "[]", "{}", 111);
  const std::string b = BuildJson("[{\"id\":2,\"value\":2}]", "[]", "{}", 222);
  auto ab = Parse(MergeAppStatsJson(a, b));
  CHECK0(U32(ab, "crc_stats") != 111 && U32(ab, "crc_stats") != 222);
  CHECK0(U32(ab, "crc_stats") != 0);
  std::string abStr = Json::Stringify(ab);
  // Idempotent: merging the result with itself changes nothing.
  auto aba = Parse(MergeAppStatsJson(abStr, abStr));
  CHECK0(Json::DeepEqual(aba, ab));
  // Order-independent crc.
  auto ba = Parse(MergeAppStatsJson(b, a));
  CHECK0(U32(ba, "crc_stats") == U32(ab, "crc_stats"));
  // Empty stats -> crc 0.
  auto empty = Parse(MergeAppStatsJson(BuildJson("[]", "[]", "{}"), BuildJson("[]", "[]", "{}")));
  CHECK0(U32(empty, "crc_stats") == 0);
}

// Corrupt platform buckets are clamped to a physically plausible ceiling.
void TestPlaytimeClamp() {
  using namespace StatsStore;
  const std::string corrupt = BuildJson("[]", "[]",
      "{\"minutes_forever\":4000000000,\"windows\":4000000000,"
      "\"per_device\":{\"devA\":{\"windows\":4000000000,\"mac\":0,\"linux\":0}}}");
  auto merged = Parse(MergeAppStatsJson(corrupt, BuildJson("[]", "[]", "{}")));
  const auto& pt = merged["playtime"];
  CHECK0(U32(pt, "windows") <= 13000000u);
  CHECK0(U32(pt, "minutes_forever") == U32(pt, "windows"));
}

// ---------------------------------------------------------------------------
// Stateful store tests: Init / disk / cloud blob / native import-export.
// Real stats_store.cpp against temp dirs; the cloud provider is a fake
// pull/push pair. Eligibility/namespace predicates default to "all true"
// (empty set in the harness), matching production's managed-app config.
// ---------------------------------------------------------------------------

struct BkvWriter {
  std::vector<uint8_t> buf;
  void Section(const std::string& name) { buf.push_back(0x00); CStr(name); }
  void End() { buf.push_back(0x08); }
  void Int(const std::string& name, uint32_t v) { buf.push_back(0x02); CStr(name); U32(v); }
  void Str(const std::string& name, const std::string& s) { buf.push_back(0x01); CStr(name); CStr(s); }
  void CStr(const std::string& s) { buf.insert(buf.end(), s.begin(), s.end()); buf.push_back(0); }
  void U32(uint32_t v) {
    buf.push_back(uint8_t(v & 0xFF)); buf.push_back(uint8_t((v >> 8) & 0xFF));
    buf.push_back(uint8_t((v >> 16) & 0xFF)); buf.push_back(uint8_t((v >> 24) & 0xFF));
  }
};

struct BkvNodeT {
  uint8_t type = 0;
  std::string name;
  uint32_t u32 = 0;
  std::vector<BkvNodeT> kids;
};

bool ReadBkv(const uint8_t*& p, const uint8_t* end, std::vector<BkvNodeT>& out) {
  while (p < end) {
    uint8_t tag = *p++;
    if (tag == 0x08) return true;
    BkvNodeT n;
    n.type = tag;
    while (p < end && *p) n.name.push_back(*p++);
    if (p >= end) return false;
    ++p;
    if (tag == 0x00) {
      if (!ReadBkv(p, end, n.kids)) return false;
    } else if (tag == 0x01) {
      while (p < end && *p) ++p;
      if (p >= end) return false;
      ++p;
    } else if (tag == 0x02 || tag == 0x03) {
      if (end - p < 4) return false;
      std::memcpy(&n.u32, p, 4);
      p += 4;
    } else if (tag == 0x07 || tag == 0x0A) {
      if (end - p < 8) return false;
      p += 8;
    } else {
      return false;
    }
    out.push_back(std::move(n));
  }
  return true;
}

const BkvNodeT* FindBkv(const std::vector<BkvNodeT>& v, const std::string& name) {
  for (const auto& n : v)
    if (n.name == name) return &n;
  return nullptr;
}

// Schema BKV: <appId> { stats { 9 { type_int 4, bits { 0 {display{name{english}}}, 1 {name}, 32 {...} } }
//                            10 { resolution_method 1 }  11 { type_int 1, resolution_method 2 }
//                            12 { type_int 3, resolution_method 2 } } }
std::vector<uint8_t> BuildSchemaBkv() {
  BkvWriter w;
  w.Section("777");
  w.Section("stats");
  w.Section("9");
  w.Int("type_int", 4);
  w.Section("bits");
  w.Section("0");
  w.Section("display");
  w.Section("name");
  w.Str("english", "First Ach");
  w.End(); w.End(); w.End();
  w.Section("1");
  w.Str("name", "second_api");
  w.End();
  w.Section("32");
  w.Section("display");
  w.Section("name");
  w.Str("english", "Too Far");
  w.End(); w.End(); w.End();
  w.End();
  w.End();  // bits
  w.End();  // stat 9
  w.Section("10");
  w.Int("resolution_method", 1);
  w.End();
  w.Section("11");
  w.Int("type_int", 1);
  w.Int("resolution_method", 2);
  w.End();
  w.Section("12");
  w.Int("type_int", 3);
  w.Int("resolution_method", 2);
  w.End();
  w.End();  // stats
  w.End();  // 777
  w.End();  // root
  return w.buf;
}

// Native UserGameStats BKV: cache { crc, PendingChanges, 9 { data, AchievementTimes {..} }, 10 { data } }
std::vector<uint8_t> BuildNativeBkv(uint32_t stat9Value, uint32_t bit1Time, uint32_t stat10Value) {
  BkvWriter w;
  w.Section("cache");
  w.Int("crc", 12345);
  w.Int("PendingChanges", 0);
  w.Section("9");
  w.Int("data", stat9Value);
  w.Section("AchievementTimes");
  w.Int("1", bit1Time);
  w.End();
  w.End();
  w.Section("10");
  w.Int("data", stat10Value);
  w.End();
  w.End();  // cache
  w.End();  // root
  return w.buf;
}

struct Harness {
  std::filesystem::path base, storage, steam;
  uint32_t account = 4242;
  std::mutex mu;
  std::unordered_map<uint32_t, std::string> cloudBlob;
  std::unordered_map<uint32_t, std::string> pushed;
  std::atomic<int> pushCalls{0};
  std::atomic<int> schemaCbCalls{0};
  bool pullFails = false;
  bool pushFails = false;
  std::unordered_set<uint32_t> eligibleApps;   // empty = all eligible
  std::unordered_set<uint32_t> namespaceApps;  // empty = all namespace
};
Harness g_h;

void BeginTest(const std::string& name, bool switchAccount = true) {
  namespace fs = std::filesystem;
  static int counter = 0;
  g_h.cloudBlob.clear();
  g_h.pushed.clear();
  g_h.pushCalls.store(0);
  g_h.schemaCbCalls.store(0);
  g_h.pullFails = false;
  g_h.pushFails = false;
  g_h.eligibleApps.clear();
  g_h.namespaceApps.clear();
  g_h.account = 4242;
  std::error_code ec;
  g_h.base = fs::temp_directory_path() / ("cr_stats_" + name + "_" + std::to_string(counter++));
  fs::remove_all(g_h.base, ec);
  g_h.storage = g_h.base / "storage";
  g_h.steam = g_h.base / "steam";
  fs::create_directories(g_h.steam / "appcache" / "stats", ec);
  StatsStore::ResetForTesting();
  StatsStore::Init(g_h.storage.string(), g_h.steam.string());
  StatsStore::SetAccountIdProvider([] { return g_h.account; });
  StatsStore::SetCloudProvider(
      [](std::unordered_map<uint32_t, std::string>& out) {
        if (g_h.pullFails) return false;
        out = g_h.cloudBlob;
        return true;
      },
      [](const std::unordered_map<uint32_t, std::string>& all) {
        ++g_h.pushCalls;
        if (g_h.pushFails) return false;
        std::lock_guard<std::mutex> lk(g_h.mu);
        g_h.pushed = all;
        return true;
      });
  StatsStore::SetEligibilityPredicate(
      [](uint32_t app) { return g_h.eligibleApps.empty() || g_h.eligibleApps.count(app); });
  StatsStore::SetNamespacePredicate(
      [](uint32_t app) { return g_h.namespaceApps.empty() || g_h.namespaceApps.count(app); });
  StatsStore::SetSchemaMissingCallback([](uint32_t) { ++g_h.schemaCbCalls; });
  if (switchAccount) StatsStore::ResetForAccountSwitch(g_h.account);
}

void EndTest() {
  std::error_code ec;
  std::filesystem::remove_all(g_h.base, ec);
}

std::filesystem::path AccountDir() {
  return g_h.storage / "stats" / std::to_string(g_h.account);
}
std::filesystem::path StatsFile(uint32_t app) {
  return AccountDir() / (std::to_string(app) + ".json");
}
std::filesystem::path SteamStatsDir() { return g_h.steam / "appcache" / "stats"; }

void WriteText(const std::filesystem::path& p, const std::string& s) {
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary);
  f << s;
}
void WriteBytes(const std::filesystem::path& p, const std::vector<uint8_t>& b) {
  std::error_code ec;
  std::filesystem::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary);
  if (!b.empty()) f.write(reinterpret_cast<const char*>(b.data()), b.size());
}
std::string ReadText(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return "";
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
std::vector<uint8_t> ReadBytes(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec)) return {};
  std::ifstream f(p, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool WaitForPush(int minCalls, int timeoutMs = 8000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (g_h.pushCalls.load() >= minCalls) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return g_h.pushCalls.load() >= minCalls;
}

const StatsStore::StatEntry* FindStatE(const StatsStore::AppStats& s, uint32_t id) {
  for (const auto& e : s.stats)
    if (e.statId == id) return &e;
  return nullptr;
}
const StatsStore::AchievementBlock* FindAch(const StatsStore::AppStats& s, uint32_t id) {
  for (const auto& a : s.achievements)
    if (a.statId == id) return &a;
  return nullptr;
}

using namespace StatsStore;

void TestLoadSaveRoundTrip() {
  BeginTest("roundtrip");
  AppStats st{};
  st.crcStats = 999;
  st.stats.push_back({1, 42, StatMerge::Overwrite});
  AchievementBlock blk{};
  blk.statId = 9;
  blk.bits = 0b101;
  blk.unlockTimes[0] = 111;
  blk.unlockTimes[2] = 333;
  st.achievements.push_back(blk);
  st.playtime.minutesForever = 50;
  st.playtime.playtimeLinux = 50;
  st.schema = {'S', 'C', 'H', 0x01};
  SaveAppStats(777, st);

  AppStats out{};
  CHECK0(LoadAppStats(777, out));
  const auto* se = FindStatE(out, 1);
  CHECK0(se && se->value == 42);
  const auto* ab = FindAch(out, 9);
  CHECK0(ab && ab->bits == 0b101 && ab->unlockTimes[0] == 111 && ab->unlockTimes[2] == 333);
  CHECK0(out.playtime.minutesForever == 50);
  CHECK0(out.schema == st.schema);
  EndTest();
}

void TestLoadMissingEmptyAndGarbage() {
  BeginTest("loadedge");
  AppStats out{};
  CHECK0(!LoadAppStats(777, out)); // missing file
  WriteText(StatsFile(777), "");
  CHECK0(!LoadAppStats(777, out)); // empty file
  WriteText(StatsFile(777), "not json");
  CHECK0(!LoadAppStats(777, out)); // unparseable: treated as no local data
  EndTest();

  BeginTest("loadnoacct", /*switchAccount=*/false);
  WriteText(StatsFile(777), BuildJson("[{\"id\":1,\"value\":1}]", "[]", "{}"));
  CHECK0(!LoadAppStats(777, out)); // no account yet: disk I/O skipped
  EndTest();
}

void TestSetStatAchievementCrc() {
  BeginTest("setstat");
  uint32_t c1 = SetStat(777, 1, 10);
  uint32_t c2 = SetStat(777, 1, 10);
  CHECK0(c1 == c2 && c1 != 0);          // deterministic CRC for identical data
  uint32_t c3 = SetStat(777, 1, 11);
  CHECK0(c3 != c1);
  auto snap = Snapshot(777);
  const auto* se = FindStatE(snap, 1);
  CHECK0(se && se->value == 11);

  SetAchievement(777, 9, 32, 555);      // bit >= 32 ignored
  snap = Snapshot(777);
  const auto* ab = FindAch(snap, 9);
  CHECK0(ab && ab->bits == 0);
  SetAchievement(777, 9, 3, 555);
  snap = Snapshot(777);
  ab = FindAch(snap, 9);
  CHECK0(ab && ab->bits == (1u << 3) && ab->unlockTimes[3] == 555);

  SetStats(777, {{2, 20}, {3, 30}, {2, 21}});
  snap = Snapshot(777);
  const auto* s2 = FindStatE(snap, 2);
  CHECK0(s2 && s2->value == 21);        // last write wins within the batch
  EndTest();
}

void TestResetStatsPreservesPlaytime() {
  BeginTest("resetstats");
  AppStats st{};
  st.stats.push_back({1, 7, StatMerge::Overwrite});
  AchievementBlock blk{};
  blk.statId = 9;
  blk.bits = 1;
  st.achievements.push_back(blk);
  st.playtime.minutesForever = 50;
  st.playtime.playtimeLinux = 50;
  SaveAppStats(777, st);
  (void)Snapshot(777); // seed cache from disk

  ResetStats(777);
  auto snap = Snapshot(777);
  CHECK0(snap.stats.empty() && snap.achievements.empty());
  CHECK0(snap.crcStats == 0);
  CHECK0(snap.playtime.minutesForever == 50); // playtime survives the reset
  auto consumed = ConsumeResetApps();
  CHECK0(consumed.count(777) == 1);
  CHECK0(ConsumeResetApps().empty());
  EndTest();
}

void TestHollowEntryReloadsAfterLogin() {
  BeginTest("hollow", /*switchAccount=*/false);
  (void)GetOrCreate(777); // hollow entry: account not resolved yet
  WriteText(StatsFile(777), BuildJson("[{\"id\":5,\"value\":55}]", "[]", "{}"));
  CHECK0(ResetForAccountSwitch(4242) == false); // first-seen, not a switch
  auto snap = Snapshot(777);
  const auto* se = FindStatE(snap, 5);
  CHECK0(se && se->value == 55); // reloaded from disk once account known
  EndTest();
}

void TestMigrateUnscopedFiles() {
  BeginTest("migrate", /*switchAccount=*/false);
  namespace fs = std::filesystem;
  auto statsRoot = g_h.storage / "stats";
  WriteText(statsRoot / "777.json", "unscoped");
  WriteBytes(statsRoot / "schemas" / "777.bin", {'S', 'C', 'H'});
  WriteText(statsRoot / "4242" / "777.json", "scoped");

  CHECK0(ResetForAccountSwitch(4242) == false);
  CHECK0(ReadText(statsRoot / "4242" / "777.json") == "scoped"); // kept, not overwritten
  CHECK0(!fs::exists(statsRoot / "777.json"));                   // stale unscoped discarded
  CHECK0(ReadText(statsRoot / "4242" / "schemas" / "777.bin") == "SCH");
  CHECK0(!fs::exists(statsRoot / "schemas" / "777.bin"));
  EndTest();
}

void TestAccountSwitchFlushesAndClears() {
  BeginTest("switch");
  AppStats st{};
  st.stats.push_back({1, 10, StatMerge::Overwrite});
  SaveAppStats(777, st); // marks account blob dirty, no push yet
  CHECK0(g_h.pushCalls.load() == 0);

  g_h.account = 9999; // provider now reports the new account
  CHECK0(ResetForAccountSwitch(9999));
  CHECK0(g_h.pushCalls.load() == 1); // synchronous flush of the outgoing blob
  {
    std::lock_guard<std::mutex> lk(g_h.mu);
    auto it = g_h.pushed.find(777);
    CHECK0(it != g_h.pushed.end());
    if (it != g_h.pushed.end()) {
      auto root = Parse(it->second);
      const auto* se = FindStat(root, 1);
      CHECK0(se && U32(*se, "value") == 10);
    }
  }
  CHECK0(GetDiskAccountId() == 9999);
  CHECK0(Snapshot(777).stats.empty()); // cache cleared, new account has no disk data
  CHECK0(!ResetForAccountSwitch(9999)); // same account: no-op
  CHECK0(!ResetForAccountSwitch(0));    // unresolved: never a switch
  EndTest();
}

void TestSeedAppsMergesCloudAndNative() {
  BeginTest("seedmerge");
  g_h.cloudBlob[777] = BuildJson(
      "[{\"id\":9,\"value\":1}]",
      "[{\"stat_id\":9,\"bits\":1,\"unlock_times\":[111]}]",
      "{\"minutes_forever\":60,\"linux\":60}");
  WriteBytes(SteamStatsDir() / "UserGameStats_4242_777.bin", BuildNativeBkv(2, 222, 77));
  WriteBytes(SteamStatsDir() / "UserGameStatsSchema_777.bin", BuildSchemaBkv());

  SeedApps({777});
  CHECK0(WaitForSeed(5000));
  auto snap = Snapshot(777);
  const auto* s9 = FindStatE(snap, 9);
  CHECK0(s9 && s9->value == 3); // schema BitwiseOr: cloud 0b01 | native 0b10
  const auto* s10 = FindStatE(snap, 10);
  CHECK0(s10 && s10->value == 77);
  const auto* ab = FindAch(snap, 9);
  CHECK0(ab && ab->bits == 0b11);
  if (ab) {
    CHECK0(ab->unlockTimes[0] == 111); // cloud time kept
    CHECK0(ab->unlockTimes[1] == 222); // native time merged in
    CHECK0(ab->names[1] == "second_api"); // schema api-name fallback attached
  }
  CHECK0(WaitForPush(1));
  {
    std::lock_guard<std::mutex> lk(g_h.mu);
    auto it = g_h.pushed.find(777);
    CHECK0(it != g_h.pushed.end());
    if (it != g_h.pushed.end()) {
      auto root = Parse(it->second);
      const auto* se = FindStat(root, 9);
      CHECK0(se && U32(*se, "value") == 3);
    }
  }
  EndTest();
}

void TestSeedAppsDecontaminatesNonNamespace() {
  BeginTest("decontam");
  g_h.namespaceApps = {777};
  g_h.cloudBlob[777] = BuildJson("[{\"id\":1,\"value\":1}]", "[]", "{}");
  g_h.cloudBlob[888] = BuildJson("[{\"id\":1,\"value\":2}]", "[]", "{}");

  SeedApps({777, 888});
  CHECK0(WaitForSeed(5000));
  // Decontamination is observable through the cache: 777's cloud stats were
  // merged in, 888's were filtered out of the account blob before merging.
  auto snap777 = Snapshot(777);
  const auto* se = FindStatE(snap777, 1);
  CHECK0(se && se->value == 1);
  CHECK0(Snapshot(888).stats.empty());
}

void TestRefreshFromCloudReportsAdvanced() {
  BeginTest("refresh");
  AppStats st{};
  st.stats.push_back({1, 5, StatMerge::Overwrite});
  st.playtime.minutesForever = 100;
  st.playtime.playtimeLinux = 100;
  SaveAppStats(777, st);
  (void)Snapshot(777);

  g_h.cloudBlob[777] = BuildJson(
      "[{\"id\":1,\"value\":9}]",
      "[{\"stat_id\":9,\"bits\":1,\"unlock_times\":[111]}]",
      "{\"minutes_forever\":250,\"linux\":250,\"last_played\":999}");

  auto changed = RefreshFromCloud({777});
  CHECK0(changed.size() == 1 && changed[0] == 777);
  auto snap = Snapshot(777);
  CHECK0(snap.playtime.minutesForever == 250);
  CHECK0(snap.playtime.lastPlayedTime == 999);
  const auto* se = FindStatE(snap, 1);
  CHECK0(se && se->value == 9);
  const auto* ab = FindAch(snap, 9);
  CHECK0(ab && ab->bits == 1 && ab->unlockTimes[0] == 111);

  CHECK0(RefreshFromCloud({777}).empty()); // idempotent: nothing new

  ResetStats(777);
  CHECK0(RefreshFromCloud({777}).empty()); // reset app skipped this cycle
  // The on-disk document is the reset (empty) one. (A Snapshot here would
  // re-import from the native .bin exported by the earlier refresh.)
  auto resetRoot = Parse(ReadText(StatsFile(777)));
  CHECK0(resetRoot["stats"].size() == 0);
  EndTest();
}

void TestPushFailureRetriedOnNextFlush() {
  BeginTest("pushretry");
  g_h.pushFails = true;
  SetStat(777, 1, 10);
  FlushAll();
  CHECK0(WaitForPush(1));
  g_h.pushFails = false;
  // FlushAll re-triggers the push; poll until the retry lands.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (g_h.pushCalls.load() < 2 && std::chrono::steady_clock::now() < deadline) {
    FlushAll();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  CHECK0(g_h.pushCalls.load() >= 2);
  std::lock_guard<std::mutex> lk(g_h.mu);
  auto it = g_h.pushed.find(777);
  CHECK0(it != g_h.pushed.end());
  if (it != g_h.pushed.end()) {
    auto root = Parse(it->second);
    const auto* se = FindStat(root, 1);
    CHECK0(se && U32(*se, "value") == 10);
  }
  EndTest();
}

void TestNativeImportMalformed() {
  const std::vector<std::vector<uint8_t>> variants = {
      {0xFF, 0x10, 0x00, 'x', 0x00},                       // unknown tag
      {0x00, 'c', 'a', 'c', 'h', 'e', 0x00,                  // truncated: no ENDs
       0x00, '9', 0x00, 0x02, 'd', 'a', 't', 'a', 0x00, 1, 0, 0, 0},
  };
  std::vector<uint8_t> deep;
  for (int i = 0; i < 200; ++i) {
    deep.push_back(0x00); deep.push_back('x'); deep.push_back(0x00);
  }
  for (size_t v = 0; v < variants.size(); ++v) {
    BeginTest("malformed" + std::to_string(v));
    WriteBytes(SteamStatsDir() / "UserGameStats_4242_777.bin", variants[v]);
    CaptureNativeUnlocks(777);
    auto snap = Snapshot(777);
    CHECK0(snap.stats.empty() && snap.achievements.empty());
    EndTest();
  }
  BeginTest("malformeddeep");
  WriteBytes(SteamStatsDir() / "UserGameStats_4242_777.bin", deep);
  CaptureNativeUnlocks(777);
  auto snap = Snapshot(777);
  CHECK0(snap.stats.empty() && snap.achievements.empty());
  EndTest();
}

void TestNativeExportRoundTrip() {
  BeginTest("export");
  SetStat(777, 5, 50);
  SetAchievement(777, 9, 2, 777000);
  auto schema = BuildSchemaBkv();
  SetSchema(777, schema.data(), schema.size());
  uint32_t crc = Snapshot(777).crcStats;
  CHECK0(crc != 0);

  SeedApps({777}); // tail exports native .bin for cached apps
  CHECK0(WaitForSeed(5000));

  auto blob = ReadBytes(SteamStatsDir() / "UserGameStats_4242_777.bin");
  CHECK0(!blob.empty());
  const uint8_t* p = blob.data();
  std::vector<BkvNodeT> root;
  CHECK0(ReadBkv(p, blob.data() + blob.size(), root));
  const BkvNodeT* cache = FindBkv(root, "cache");
  CHECK0(cache != nullptr);
  if (cache) {
    const BkvNodeT* crcNode = FindBkv(cache->kids, "crc");
    CHECK0(crcNode && crcNode->u32 == crc);
    const BkvNodeT* s5 = FindBkv(cache->kids, "5");
    const BkvNodeT* s5data = s5 ? FindBkv(s5->kids, "data") : nullptr;
    CHECK0(s5data && s5data->u32 == 50);
    const BkvNodeT* s9 = FindBkv(cache->kids, "9");
    const BkvNodeT* s9data = s9 ? FindBkv(s9->kids, "data") : nullptr;
    CHECK0(s9data && s9data->u32 == (1u << 2));
    const BkvNodeT* times = s9 ? FindBkv(s9->kids, "AchievementTimes") : nullptr;
    const BkvNodeT* t2 = times ? FindBkv(times->kids, "2") : nullptr;
    CHECK0(t2 && t2->u32 == 777000);
  }
  CHECK0(ReadBytes(SteamStatsDir() / "UserGameStatsSchema_777.bin") == schema);
  EndTest();
}

void TestEligibilityGatesDeliveryNotArchive() {
  BeginTest("elig");
  g_h.eligibleApps = {999}; // 777 is NOT eligible for delivery
  WriteBytes(SteamStatsDir() / "UserGameStats_4242_777.bin", BuildNativeBkv(2, 222, 77));

  CaptureNativeUnlocks(777); // gated out before any import
  CHECK0(!std::filesystem::exists(StatsFile(777)));

  // Archive persistence is not gated: an explicit save still lands on disk...
  AppStats st{};
  st.playtime.minutesForever = 50;
  st.playtime.playtimeLinux = 50;
  SaveAppStats(777, st);
  CHECK0(std::filesystem::exists(StatsFile(777)));
  (void)Snapshot(777); // populate cache (imports native behind the scenes)

  // ...but delivery-side enumeration skips ineligible apps.
  CHECK0(GetTrackedApps().empty());
  g_h.eligibleApps.insert(777);
  auto tracked = GetTrackedApps();
  CHECK0(tracked.size() == 1 && tracked[0] == 777);
  EndTest();
}

void TestRetryNativeImportsAfterLogin() {
  BeginTest("retryimport");
  g_h.namespaceApps = {777};
  WriteBytes(SteamStatsDir() / "UserGameStatsSchema_777.bin", BuildSchemaBkv());
  WriteBytes(SteamStatsDir() / "UserGameStats_4242_777.bin", BuildNativeBkv(2, 222, 77));

  RetryNativeImportsAfterLogin();
  // The boot sweep that ran pre-login would have skipped this; the retry
  // imports and persists the native stats.
  auto content = ReadText(StatsFile(777));
  CHECK0(!content.empty());
  if (!content.empty()) {
    auto root = Parse(content);
    const auto* se = FindStat(root, 10);
    CHECK0(se && U32(*se, "value") == 77);
  }
  EndTest();
}


void TestLegacyPlaytimeListSkipsAbsentPulls() {
  const std::string bin =
      "{\"Playtime\":\"120\",\"LastPlayed\":\"1700000000\",\"Playtime2wks\":\"30\"}";
  auto marker = [](uint32_t acct) {
    return g_h.storage / "stats" / std::to_string(acct) / ".legacy_pt_cloud_v2" / "777";
  };
  int pulls = 0;
  auto setProvider = [&](bool listed) {
    StatsStore::SetCloudProvider(
        [](std::unordered_map<uint32_t, std::string>&) { return true; },
        [](const std::unordered_map<uint32_t, std::string>&) { return true; },
        nullptr,
        [&](uint32_t) { ++pulls; return bin; },
        [listed] { return listed ? std::vector<uint32_t>{777} : std::vector<uint32_t>{}; });
  };

  BeginTest("legacylist");
  setProvider(false);
  SeedApps({777});
  CHECK0(pulls == 0);  // absent from listing: no per-app cloud GET
  CHECK0(ReadText(marker(g_h.account)) == "1");  // one empty try burned; retry next seed
  EndTest();

  BeginTest("legacylist2");
  pulls = 0;
  setProvider(true);
  SeedApps({777});
  CHECK0(pulls == 1);  // listed: exactly one pull, then recovered
  CHECK0(ReadText(marker(g_h.account)) == "done");
  auto snap = Snapshot(777);
  CHECK0(snap.playtime.minutesForever == 120);
  EndTest();
}


void TestLegacyBlobMarkersBoundPulls() {
  const std::string legacy = BuildJson("[]", "[]",
      "{\"minutes_forever\":42,\"minutes_2weeks\":0,\"last_played\":500,"
      "\"windows\":0,\"mac\":0,\"linux\":42,"
      "\"per_device\":{\"devA\":{\"windows\":0,\"mac\":0,\"linux\":42}}}");
  auto marker = [](uint32_t acct) {
    return g_h.storage / "stats" / std::to_string(acct) / ".legacy_blobs_v1" / "777";
  };
  int pulls = 0;
  auto setProvider = [&](const std::string& body) {
    StatsStore::SetCloudProvider(
        [](std::unordered_map<uint32_t, std::string>&) { return true; },
        [](const std::unordered_map<uint32_t, std::string>&) { return true; },
        [&, body](uint32_t) { ++pulls; return body; });
  };

  // Absent blob: one pull per seed until tries exhaust, then never again.
  BeginTest("legacymarkers");
  setProvider("");
  for (int seed = 0; seed < 9; ++seed) SeedApps({777});
  CHECK0(pulls == 8);
  CHECK0(ReadText(marker(g_h.account)) == "done");
  // Markers are per-account: a second account must not inherit "done".
  CHECK0(ResetForAccountSwitch(9999));
  SeedApps({777});
  CHECK0(pulls == 9);
  CHECK0(ReadText(marker(9999)) == "1");
  EndTest();

  // Present blob: pulled once, migrated, marked done.
  BeginTest("legacymarkers2");
  pulls = 0;
  setProvider(legacy);
  SeedApps({777});
  CHECK0(pulls == 1);
  CHECK0(ReadText(marker(g_h.account)) == "done");
  auto snap = Snapshot(777);
  CHECK0(snap.playtime.minutesForever == 42);
  EndTest();
}


void TestDiskWriteFailureRetriedOnNextFlush() {
  BeginTest("diskfailretry");
  AppStats st{};
  st.stats.push_back(StatEntry{1, 10, StatMerge::Overwrite});
  SaveAppStats(777, st);
  CHECK0(std::filesystem::exists(StatsFile(777)));

  // Make the account dir unwritable: ResetStats' drain cannot land its
  // write, so the app must stay dirty instead of being marked clean.
  std::error_code ec;
  std::filesystem::permissions(AccountDir(),
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
      std::filesystem::perm_options::replace, ec);
  CHECK0(!ec);
  ResetStats(777);

  std::filesystem::permissions(AccountDir(),
      std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
  FlushAll();  // retries the failed write from the cache

  auto content = ReadText(StatsFile(777));
  CHECK0(!content.empty());
  if (!content.empty()) {
    auto root = Parse(content);
    CHECK0(FindStat(root, 1) == nullptr);  // cleared stats finally landed
  }
  EndTest();
}


void TestConcurrentMutationsNeverLost() {
  BeginTest("concurrent");
  // Hammer SetStat from two threads while FlushAll drains off-lock. The
  // generation check must keep the newest value durable: a stale snapshot
  // clearing dirty during the fsync would silently drop the update.
  std::atomic<bool> stop{false};
  std::thread a([&] { while (!stop.load()) SetStat(777, 1, 11); });
  std::thread b([&] { while (!stop.load()) SetStat(777, 1, 22); });
  std::thread flusher([&] {
    for (int i = 0; i < 200 && !stop.load(); ++i) {
      FlushAll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  stop.store(true);
  a.join(); b.join(); flusher.join();
  FlushAll();
  // Final write must be one of the two values, and the file must parse.
  auto content = ReadText(StatsFile(777));
  CHECK0(!content.empty());
  if (!content.empty()) {
    auto root = Parse(content);
    const auto* se = FindStat(root, 1);
    CHECK0(se != nullptr);
    if (se) CHECK0(U32(*se, "value") == 11 || U32(*se, "value") == 22);
  }
  // Cache and disk agree after the last flush.
  auto snap = Snapshot(777);
  const auto* cse = FindStatE(snap, 1);
  CHECK0(cse != nullptr);
  if (content.empty() || !cse) { EndTest(); return; }
  auto root2 = Parse(content);
  const auto* dse = FindStat(root2, 1);
  CHECK0(dse && cse->value == U32(*dse, "value"));
  EndTest();
}

} // namespace

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : nullptr;
  auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
  StatsStore::ResetForTesting();
  if (run("TestDegenerateSides")) TestDegenerateSides();
  if (run("TestPlaytimeMonotonicUnion")) TestPlaytimeMonotonicUnion();
  if (run("TestLegacyDiscount")) TestLegacyDiscount();
  if (run("TestReconcileOwnedNeverAdopted")) TestReconcileOwnedNeverAdopted();
  if (run("TestDayBucketsDeriveTwoWeeks")) TestDayBucketsDeriveTwoWeeks();
  if (run("TestAchievementsUnion")) TestAchievementsUnion();
  if (run("TestStatMergeStrategies")) TestStatMergeStrategies();
  if (run("TestCrcRecomputedAndIdempotent")) TestCrcRecomputedAndIdempotent();
  if (run("TestPlaytimeClamp")) TestPlaytimeClamp();
  if (run("TestLoadSaveRoundTrip")) TestLoadSaveRoundTrip();
  if (run("TestLoadMissingEmptyAndGarbage")) TestLoadMissingEmptyAndGarbage();
  if (run("TestSetStatAchievementCrc")) TestSetStatAchievementCrc();
  if (run("TestResetStatsPreservesPlaytime")) TestResetStatsPreservesPlaytime();
  if (run("TestHollowEntryReloadsAfterLogin")) TestHollowEntryReloadsAfterLogin();
  if (run("TestMigrateUnscopedFiles")) TestMigrateUnscopedFiles();
  if (run("TestAccountSwitchFlushesAndClears")) TestAccountSwitchFlushesAndClears();
  if (run("TestSeedAppsMergesCloudAndNative")) TestSeedAppsMergesCloudAndNative();
  if (run("TestSeedAppsDecontaminatesNonNamespace")) TestSeedAppsDecontaminatesNonNamespace();
  if (run("TestRefreshFromCloudReportsAdvanced")) TestRefreshFromCloudReportsAdvanced();
  if (run("TestPushFailureRetriedOnNextFlush")) TestPushFailureRetriedOnNextFlush();
  if (run("TestNativeImportMalformed")) TestNativeImportMalformed();
  if (run("TestNativeExportRoundTrip")) TestNativeExportRoundTrip();
  if (run("TestEligibilityGatesDeliveryNotArchive")) TestEligibilityGatesDeliveryNotArchive();
  if (run("TestRetryNativeImportsAfterLogin")) TestRetryNativeImportsAfterLogin();
  if (run("TestDiskWriteFailureRetriedOnNextFlush")) TestDiskWriteFailureRetriedOnNextFlush();
  if (run("TestLegacyPlaytimeListSkipsAbsentPulls")) TestLegacyPlaytimeListSkipsAbsentPulls();
  if (run("TestLegacyBlobMarkersBoundPulls")) TestLegacyBlobMarkersBoundPulls();
  if (run("TestConcurrentMutationsNeverLost")) TestConcurrentMutationsNeverLost();

  if (g_failures == 0) { std::printf("stats_store_tests: all tests passed\n"); return 0; }
  std::printf("stats_store_tests: %d failure(s)\n", g_failures);
  return 1;
}

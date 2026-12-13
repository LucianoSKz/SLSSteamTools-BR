// stats_store merge/parse tested through the public MergeAppStatsJson.
// Real stats_store.cpp; only Log/FileUtil edges are faked (merge is pure).
#include "stats_store.h"
#include "json.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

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

  if (g_failures == 0) { std::printf("stats_store_tests: all tests passed\n"); return 0; }
  std::printf("stats_store_tests: %d failure(s)\n", g_failures);
  return 1;
}

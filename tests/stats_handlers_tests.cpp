// stats_handlers_tests.cpp -- StatsHandlers (RPC + legacy EMsg paths) against a
// real StatsStore in a tmpdir. Namespace predicate: only kNsApp is "owned" by
// the handler layer; kRealApp must always pass through untouched.
#include "stats_handlers.h"
#include "stats_store.h"
#include "metadata_sync.h"
#include "rpc_handlers.h"

#include <filesystem>
#include <iostream>
#include <string>

namespace Log { void Write(const char*, ...) {} }
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; } } while (0)

static const uint32_t kNsApp = 424242;
static const uint32_t kRealApp = 123456;

static std::filesystem::path g_base;
static int g_counter = 0;

static void Reset() {
    namespace fs = std::filesystem;
    StatsHandlers::Shutdown();
    StatsStore::ResetForTesting();
    g_base = fs::temp_directory_path() / ("cr_handlers_" + std::to_string(g_counter++));
    std::error_code ec;
    fs::remove_all(g_base, ec);
    fs::create_directories(g_base / "steam" / "appcache" / "stats", ec);
    MetadataSync::syncAchievements.store(false);
    StatsStore::Init((g_base / "storage").string(), (g_base / "steam").string());
    StatsStore::SetAccountIdProvider([] { return 4242; });
    auto isNs = [](uint32_t id) { return id == kNsApp; };
    StatsStore::SetNamespacePredicate(isNs);
    StatsStore::SetEligibilityPredicate(isNs); // Linux IsEligible requires non-null pred
    StatsHandlers::SetNamespacePredicate(isNs);
    StatsStore::SetCloudProvider(
        [](std::unordered_map<uint32_t, std::string>& out) { out.clear(); return true; },
        [](const std::unordered_map<uint32_t, std::string>&) { return true; },
        [](uint32_t) { return std::string{}; });
}

static StatsStore::AppStats SeedBase(uint32_t appId) {
    // Mutate through the cache reference: SaveAppStats only persists to disk,
    // Snapshot reads g_cache.
    auto& st = StatsStore::GetOrCreate(appId);
    st.crcStats = 777;
    st.schema = {'S', 'C', 'H'};
    st.stats = {{10, 0x1}, {20, 5}};
    StatsStore::AchievementBlock ach{};
    ach.statId = 10;
    ach.bits = 0x2;
    ach.unlockTimes[1] = 1111;
    ach.unlockTimes[3] = 3333;
    st.achievements = {ach};
    StatsStore::SaveAppStats(appId, st);
    return st;
}

static std::vector<PB::Field> ReqWithCrc(uint64_t crc) {
    PB::Writer w;
    w.WriteVarint(4, crc);
    auto b = w.Data();
    return PB::Parse(b.data(), b.size());
}

// ---------------------------------------------------------------- RPC path

static void TestGetUserStatsNonNamespace() {
    Reset();
    SeedBase(kRealApp);
    auto r = StatsHandlers::HandleGetUserStats(kRealApp, ReqWithCrc(0));
    CHECK(r.body.Data().empty());
}

static void TestGetUserStatsCrcMatch() {
    Reset();
    SeedBase(kNsApp);
    auto r = StatsHandlers::HandleGetUserStats(kNsApp, ReqWithCrc(777));
    auto f = PB::Parse(r.body.Data().data(), r.body.Data().size());
    auto* crc = PB::FindField(f, 2);
    CHECK(crc && crc->varintVal == 777);
    CHECK(PB::FindField(f, 3) == nullptr); // no schema on crc-only
    CHECK(PB::FindField(f, 4) == nullptr); // no stats on crc-only
}

static void TestGetUserStatsFull() {
    Reset();
    SeedBase(kNsApp);
    auto r = StatsHandlers::HandleGetUserStats(kNsApp, ReqWithCrc(0));
    auto bytes = r.body.Data();
    auto f = PB::Parse(bytes.data(), bytes.size());
    auto* crc = PB::FindField(f, 2);
    CHECK(crc && crc->varintVal == 777);
    auto* schema = PB::FindField(f, 3);
    CHECK(schema && schema->dataLen == 3);
    // stats: two field-4 submessages
    int n = 0;
    for (auto& fld : f) if (fld.fieldNum == 4) {
        auto sub = PB::Parse(fld.data, fld.dataLen);
        auto* sid = PB::FindField(sub, 1);
        auto* sval = PB::FindField(sub, 2);
        CHECK(sid && sval);
        if (sid && sid->varintVal == 10) {
            CHECK(sval->varintVal == 0x1); // RPC path does NOT OR ach bits
            // unlock_times for bits 1 and 3 only
            int unlocks = 0;
            for (auto& u : sub) if (u.fieldNum == 3) {
                ++unlocks;
                auto um = PB::Parse(u.data, u.dataLen);
                auto* bit = PB::FindField(um, 1);
                auto* tim = PB::FindField(um, 2);
                CHECK(bit && tim);
                if (bit && tim) {
                    if (bit->varintVal == 1) CHECK(tim->varintVal == 1111);
                    if (bit->varintVal == 3) CHECK(tim->varintVal == 3333);
                }
            }
            CHECK(unlocks == 2);
        }
        ++n;
    }
    CHECK(n == 2);
}

static void TestGetUserStatsStatsWithoutSchema() {
    Reset();
    auto& st = StatsStore::GetOrCreate(kNsApp);
    st.crcStats = 42;
    st.schema.clear();
    st.stats = {{1, 9}};
    StatsStore::SaveAppStats(kNsApp, st);
    auto r = StatsHandlers::HandleGetUserStats(kNsApp, ReqWithCrc(0));
    auto bytes = r.body.Data();
    auto f = PB::Parse(bytes.data(), bytes.size());
    CHECK(PB::FindField(f, 2) != nullptr);
    CHECK(PB::FindField(f, 4) == nullptr); // crc-only: schema-less stats withheld
}

static void TestGetLastPlayedTimes() {
    Reset();
    {   // namespace app with playtime
        auto& st = StatsStore::GetOrCreate(kNsApp);
        st.playtime.lastPlayedTime = 1000;
        st.playtime.minutesForever = 50;
        st.playtime.minutesLastTwoWeeks = 7;
        st.playtime.playtimeWindows = 5;
        StatsStore::SaveAppStats(kNsApp, st);
    }
    {   // real app with playtime: never emitted
        auto& st = StatsStore::GetOrCreate(kRealApp);
        st.playtime.lastPlayedTime = 1000;
        st.playtime.minutesForever = 99;
        StatsStore::SaveAppStats(kRealApp, st);
    }
    PB::Writer req;
    req.WriteVarint(1, 0); // min_last_played = 0 (no watermark)
    auto rb = req.Data();
    auto r = StatsHandlers::HandleGetLastPlayedTimes(PB::Parse(rb.data(), rb.size()));
    auto bytes = r.body.Data();
    auto f = PB::Parse(bytes.data(), bytes.size());
    int games = 0;
    for (auto& fld : f) if (fld.fieldNum == 1) {
        ++games;
        auto g = PB::Parse(fld.data, fld.dataLen);
        auto* app = PB::FindField(g, 1);
        auto* last = PB::FindField(g, 2);
        auto* two = PB::FindField(g, 3);
        auto* forever = PB::FindField(g, 4);
        auto* win = PB::FindField(g, 6);
        CHECK(app && app->varintVal == kNsApp);
        CHECK(last && last->varintVal == 1000);
        CHECK(two && two->varintVal == 7);
        CHECK(forever && forever->varintVal == 50);
        CHECK(win && win->varintVal == 5);
    }
    CHECK(games == 1);

    // Watermark ahead of the stamp -> skipped.
    PB::Writer req2;
    req2.WriteVarint(1, 2000);
    auto rb2 = req2.Data();
    auto r2 = StatsHandlers::HandleGetLastPlayedTimes(PB::Parse(rb2.data(), rb2.size()));
    CHECK(r2.body.Data().empty());
}

static void TestBuildLastPlayedNotification() {
    Reset();
    auto& st = StatsStore::GetOrCreate(kNsApp);
    st.playtime.minutesForever = 3;
    StatsStore::SaveAppStats(kNsApp, st);
    auto body = StatsHandlers::BuildLastPlayedNotificationBody({kNsApp, kRealApp, 999999});
    auto bytes = body.Data();
    auto f = PB::Parse(bytes.data(), bytes.size());
    int games = 0;
    for (auto& fld : f) if (fld.fieldNum == 1) ++games;
    CHECK(games == 1); // only the namespace app with playtime
}

// ---------------------------------------------------------------- legacy

static void TestLegacyGetUserStatsPassThrough() {
    Reset();
    PB::Writer req;
    req.WriteFixed64(1, 0); // appId 0
    auto b = req.Data();
    CHECK(!StatsHandlers::HandleLegacyGetUserStats(b.data(), b.size(), 1).has_value());

    // schemaVersion absent (-1) and store has no schema -> pass through
    auto& st = StatsStore::GetOrCreate(kNsApp);
    st.schema.clear();
    StatsStore::SaveAppStats(kNsApp, st);
    PB::Writer req2;
    req2.WriteFixed64(1, kNsApp);
    auto b2 = req2.Data();
    CHECK(!StatsHandlers::HandleLegacyGetUserStats(b2.data(), b2.size(), 1).has_value());
}

static void TestLegacyGetUserStatsFull() {
    Reset();
    SeedBase(kNsApp);
    PB::Writer req;
    req.WriteFixed64(1, kNsApp);
    req.WriteVarint(2, 0); // client crc differs / none
    // field 3 (schema version) absent -> -1, schema sent because crc==0 too
    auto b = req.Data();
    auto resp = StatsHandlers::HandleLegacyGetUserStats(b.data(), b.size(), 1);
    CHECK(resp.has_value());
    if (!resp) return;
    auto f = PB::Parse(resp->data(), resp->size());
    auto* gid = PB::FindField(f, 1);
    CHECK(gid && gid->varintVal == kNsApp);
    auto* er = PB::FindField(f, 2);
    CHECK(er && er->varintVal == 1);
    auto* crc = PB::FindField(f, 3);
    CHECK(crc && crc->varintVal == 777);
    auto* schema = PB::FindField(f, 4);
    CHECK(schema && schema->dataLen == 3);
    // stats field 5: stat 10 value OR'd with ach bits (0x1 | 0x2 = 0x3)
    bool saw10 = false;
    for (auto& fld : f) if (fld.fieldNum == 5) {
        auto s = PB::Parse(fld.data, fld.dataLen);
        auto* sid = PB::FindField(s, 1);
        auto* sval = PB::FindField(s, 2);
        if (sid && sid->varintVal == 10) { saw10 = true; CHECK(sval && sval->varintVal == 0x3); }
    }
    CHECK(saw10);
    // achievement_blocks field 6: 32 unlock_time entries (zeros included)
    bool sawAch = false;
    for (auto& fld : f) if (fld.fieldNum == 6) {
        sawAch = true;
        auto a = PB::Parse(fld.data, fld.dataLen);
        auto* sid = PB::FindField(a, 1);
        CHECK(sid && sid->varintVal == 10);
        int times = 0;
        uint32_t t1 = 0, t3 = 0;
        int idx = 0;
        for (auto& t : a) if (t.fieldNum == 2) {
            if (idx == 1) t1 = (uint32_t)t.varintVal;
            if (idx == 3) t3 = (uint32_t)t.varintVal;
            ++idx; ++times;
        }
        CHECK(times == 32);
        CHECK(t1 == 1111);
        CHECK(t3 == 3333);
    }
    CHECK(sawAch);
}

static void TestLegacyStoreUserStats2() {
    Reset();
    SeedBase(kNsApp);
    PB::Writer req;
    req.WriteFixed64(1, kNsApp);
    PB::Writer s1; s1.WriteVarint(1, 7); s1.WriteVarint(2, 70);
    req.WriteSubmessage(6, s1);
    PB::Writer s2; s2.WriteVarint(1, 8); s2.WriteVarint(2, 80);
    req.WriteSubmessage(6, s2);
    auto b = req.Data();
    auto resp = StatsHandlers::HandleLegacyStoreUserStats2(b.data(), b.size(), 1);
    CHECK(resp.has_value());
    if (!resp) return;
    auto f = PB::Parse(resp->data(), resp->size());
    auto* er = PB::FindField(f, 2);
    CHECK(er && er->varintVal == 1);
    auto snap = StatsStore::Snapshot(kNsApp);
    bool v7 = false, v8 = false;
    for (auto& s : snap.stats) {
        if (s.statId == 7 && s.value == 70) v7 = true;
        if (s.statId == 8 && s.value == 80) v8 = true;
    }
    CHECK(v7 && v8);
    auto* crc = PB::FindField(f, 3);
    CHECK(crc && crc->varintVal == snap.crcStats);

    // explicit reset clears previous entries first
    PB::Writer req2;
    req2.WriteFixed64(1, kNsApp);
    req2.WriteVarint(5, 1);
    PB::Writer s3; s3.WriteVarint(1, 9); s3.WriteVarint(2, 90);
    req2.WriteSubmessage(6, s3);
    auto b2 = req2.Data();
    auto resp2 = StatsHandlers::HandleLegacyStoreUserStats2(b2.data(), b2.size(), 1);
    CHECK(resp2.has_value());
    auto snap2 = StatsStore::Snapshot(kNsApp);
    CHECK(snap2.stats.size() == 1);
    if (!snap2.stats.empty()) CHECK(snap2.stats[0].statId == 9 && snap2.stats[0].value == 90);

    // appId 0 -> nullopt
    PB::Writer req3;
    req3.WriteFixed64(1, 0);
    auto b3 = req3.Data();
    CHECK(!StatsHandlers::HandleLegacyStoreUserStats2(b3.data(), b3.size(), 1).has_value());
}

// ---------------------------------------------------------------- sessions

static std::vector<uint8_t> GamesPlayedBody(std::initializer_list<uint64_t> gameIds) {
    PB::Writer w;
    for (uint64_t gid : gameIds) {
        PB::Writer g;
        g.WriteFixed64(2, gid);
        w.WriteSubmessage(1, g);
    }
    return w.Data();
}

static void TestObserveGamesPlayed() {
    Reset();
    auto b1 = GamesPlayedBody({kNsApp, kRealApp, 0});
    auto ended1 = StatsHandlers::ObserveGamesPlayed(b1.data(), b1.size());
    CHECK(ended1.empty()); // session started, nothing ended
    auto empty = GamesPlayedBody({});
    auto ended2 = StatsHandlers::ObserveGamesPlayed(empty.data(), empty.size());
    CHECK(ended2.size() == 1 && ended2[0] == kNsApp);
    // already ended: no double-report
    auto ended3 = StatsHandlers::ObserveGamesPlayed(empty.data(), empty.size());
    CHECK(ended3.empty());
}

static void TestObserveStoreUserStatsGate() {
    Reset();
    SeedBase(kNsApp);
    PB::Writer w;
    w.WriteFixed64(1, kNsApp);
    auto b = w.Data();
    MetadataSync::syncAchievements.store(false);
    StatsHandlers::ObserveStoreUserStats(b.data(), b.size()); // gated off: no-op
    MetadataSync::syncAchievements.store(true);
    StatsHandlers::ObserveStoreUserStats(b.data(), b.size()); // native tree empty: safe no-op
    MetadataSync::syncAchievements.store(false);
    PB::Writer w2;
    w2.WriteFixed64(1, 0);
    auto b2 = w2.Data();
    StatsHandlers::ObserveStoreUserStats(b2.data(), b2.size()); // appId 0: no-op
}

static void TestShutdownEndsSessions() {
    Reset();
    auto b1 = GamesPlayedBody({kNsApp});
    StatsHandlers::ObserveGamesPlayed(b1.data(), b1.size());
    StatsHandlers::Shutdown();
    auto empty = GamesPlayedBody({});
    auto ended = StatsHandlers::ObserveGamesPlayed(empty.data(), empty.size());
    CHECK(ended.empty()); // Shutdown already ended and cleared the session
}

int main() {
    TestGetUserStatsNonNamespace();
    TestGetUserStatsCrcMatch();
    TestGetUserStatsFull();
    TestGetUserStatsStatsWithoutSchema();
    TestGetLastPlayedTimes();
    TestBuildLastPlayedNotification();
    TestLegacyGetUserStatsPassThrough();
    TestLegacyGetUserStatsFull();
    TestLegacyStoreUserStats2();
    TestObserveGamesPlayed();
    TestObserveStoreUserStatsGate();
    TestShutdownEndsSessions();
    std::error_code ec;
    std::filesystem::remove_all(g_base, ec);
    std::cout << (g_failures ? "FAILED " : "PASSED ") << (g_checks - g_failures)
              << "/" << g_checks << " checks\n";
    return g_failures ? 1 : 0;
}

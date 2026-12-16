extern "C" void CR_SetCrashContext(const char* hook, const char* method, unsigned int appId);

#include "stats_store.h"
#include "json.h"
#include "vdf.h"
#include "log.h"
#include "file_util.h"
#include "metadata_sync.h"

#include <fstream>
#include <sstream>
#include <filesystem>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <condition_variable>
#include <memory>

namespace fs = std::filesystem;

namespace StatsStore {

static std::string g_storageRoot;
static std::string g_cloudRoot;   // CR root; legacy Playtime/*.bin live under <root>/storage/<acct>/0/Playtime
static std::string g_steamPath;   // e.g. "C:\Games\Steam\" (used to locate native blobs)
static std::mutex g_mutex;

// Caller holds g_mutex.
uint32_t ComputeCrcLocked(const AppStats& stats);
// Used above its definition.
static bool ParseAppStatsJson(const std::string& content, AppStats& out);
// Used above its definition.
static size_t CountUnlockedAchievements(const std::vector<AchievementBlock>& a);
static bool ReconcileAchievementBits(std::vector<StatEntry>& stats,
                                     std::vector<AchievementBlock>& achievements);
static std::unordered_map<uint32_t, AppStats> g_cache;
static std::unordered_map<uint32_t, bool> g_dirty;

// Cloud-backing provider (installed by the platform layer; see SetCloudProvider).
// Account-wide blob: one network read for every app, not one per app.
static CloudPullAllFn g_cloudPullAll;
static CloudPushAllFn g_cloudPushAll;
// Reads a single legacy per-app stats blob, for one-time migration into the
// consolidated account blob. May be null on platforms that never wrote per-app.
static CloudPullLegacyFn g_cloudPullLegacy;
// Reads a single first-format playtime blob (Playtime/<appId>.bin) from the cloud.
static CloudPullLegacyPlaytimeFn g_cloudPullLegacyPlaytime;
// Lists appIds with a legacy playtime blob present; null = per-app pulls only.
static CloudListLegacyPlaytimeFn g_cloudListLegacyPlaytime;

// Cached account blob (appId -> stats JSON). Guarded by g_mutex.
static std::unordered_map<uint32_t, std::string> g_cloudBlobByApp;
// Apps already merged with account blob this fetch cycle. g_mutex.
static std::unordered_set<uint32_t> g_cloudBlobMerged;
// True when the account blob needs re-upload. g_mutex.
static bool g_accountBlobDirty = false;
// Incremented on every mutation; the push worker only clears dirty when its
// snapshot is still current. g_mutex.
static uint64_t g_accountBlobGeneration = 0;
static bool g_accountBlobPushInFlight = false; // g_mutex

// Caller holds g_mutex.
static void MarkAccountBlobDirtyLocked() {
    g_accountBlobDirty = true;
    ++g_accountBlobGeneration;
}

// Apps whose native import was attempted. g_mutex.
static std::unordered_map<uint32_t, bool> g_importAttempted;

// Last seen accountId for switch detection. 0 = none. g_mutex.
static uint32_t g_lastSeenAccountId = 0;
// accountId for on-disk path scoping. Set on first account seen.
static uint32_t g_diskAccountId = 0;

// Active play sessions: appId -> session start (unix time). Guarded by g_mutex.
static std::unordered_map<uint32_t, uint32_t> g_activeSessions;

// Seconds left over from the last session's minute conversion, per app, so the
// truncation doesn't discard them. Process-local by design: persisting it would
// mean a new blob field and merge rule for at most 59 seconds. g_mutex.
static std::unordered_map<uint32_t, uint32_t> g_carrySeconds;

// Apps reset this session; push replaces (not merges) these. g_mutex.
static std::unordered_set<uint32_t> g_resetApps;

// Apps whose cache entry was created before the account was resolved, so the
// on-disk stats could not be loaded yet. These hollow entries must be reloaded
// from disk once g_diskAccountId is known -- reconcile and reads consult this so
// they never trust an empty perDevice and double-count real on-disk playtime. g_mutex.
static std::unordered_set<uint32_t> g_diskLoadPending;

// Resolves the current Steam accountId for locating native UserGameStats blobs.
static AccountIdProvider g_accountIdProvider;
// Fired when an import finds no schema for an app (platform requests it).
static SchemaMissingCallback g_schemaMissingCb;
// True for apps we manage; reconcile seeds their playtime from localconfig.vdf.
static NamespacePredicate g_isNamespaceApp;
static std::mutex g_eligMutex;
static NamespacePredicate g_isEligible;
static bool IsEligible(uint32_t appId) {
    NamespacePredicate pred;
    {
        std::lock_guard<std::mutex> lock(g_eligMutex);
        pred = g_isEligible;
    }
#ifdef __linux__
    return pred && pred(appId);
#else
    return !pred || pred(appId);
#endif
}

// Seed completion signal: set true once SeedApps finishes loading cloud blob + stats.
static std::atomic<bool> g_seedDone{false};
static std::mutex g_seedMutex;
static std::condition_variable g_seedCv;

// Persist to disk + cache the cloud JSON; pushCloud=false writes locally only
// (used by startup reconcile). Called WITHOUT g_mutex held (per-app write
// mutex only): it does file and JSON I/O, which must not stall game-facing
// store calls. `acct` is the account the snapshot was taken under.
static bool WriteAppStats(uint32_t appId, const AppStats& stats, bool pushCloud,
                          bool bypassDiskMerge, uint32_t acct);
// Caller holds g_mutex (seed/reconcile under the lock): enqueues the write
// instead of fsyncing under the lock. Defined below near LoadAppStats.
static bool LoadAppStatsLocked(uint32_t appId, AppStats& out);

// One pending disk write per app, queued under g_mutex by the mutators and
// drained off-lock by FlushPendingWriteLocked callers. A FIFO queue keeps every
// snapshot durable in order and bounds any single write to its own payload.
// g_mutex.
struct PendingWrite {
    AppStats stats;
    bool pushCloud;
    bool bypassDiskMerge;
    uint64_t dirtyGen;   // g_dirtyGeneration[appId] at enqueue
    bool clearDirty;     // clear g_dirty[appId] after a successful write (EndSession et al.)
    uint32_t accountId;  // account the snapshot belongs to; dropped if stale
    uint64_t seq;        // enqueue order (g_mutex); a stale seq never overwrites a newer write
};
static std::unordered_map<uint32_t, std::vector<PendingWrite>> g_pendingWrites;
static uint64_t g_enqueueSeq = 0;   // g_mutex; QueueWriteLocked assigns ++seq in enqueue order
// Newest seq actually written per app (g_writeMutex). Two concurrent drains
// can dequeue out of order; the per-app mutex alone does not fix that, so a
// drain skips any item whose seq is not newer than the last write. g_writeMutex.
static std::unordered_map<uint32_t, uint64_t> g_lastWrittenSeq;
// Monotonic per-app generation, bumped by every cache mutation. A concurrent
// Set* can land while a write is in flight; comparing generations (either
// side) keeps a stale snapshot from clearing newer dirty state. g_mutex.
static std::unordered_map<uint32_t, uint64_t> g_dirtyGeneration;
// Per-app write serializability: two off-lock writers for the same app (e.g. a
// deferred GetOrCreate write racing a save) cannot reorder. Distinct apps
// never block each other.
static std::mutex g_writeMutex;
static std::unordered_map<uint32_t, std::unique_ptr<std::mutex>> g_writeMutexByApp;

// Enqueue a write of a snapshot already taken under g_mutex. Caller holds g_mutex.
static void QueueWriteLocked(uint32_t appId, AppStats stats, bool pushCloud,
                             bool bypassDiskMerge, bool clearDirty = false) {
    uint64_t gen = 0;
    auto git = g_dirtyGeneration.find(appId);
    if (git != g_dirtyGeneration.end()) gen = git->second;
    auto& queue = g_pendingWrites[appId];
    // Coalesce on enqueue: a burst of Set* calls queues full AppStats copies,
    // which only the next drain would collapse. Replacing same-kind entries in
    // place keeps the queue bounded. clearDirty is part of the key so a queued
    // clear intent is never swapped out for a plain snapshot.
    for (auto& item : queue) {
        if (item.pushCloud == pushCloud && item.bypassDiskMerge == bypassDiskMerge &&
            item.clearDirty == clearDirty) {
            item.stats = std::move(stats);
            item.dirtyGen = gen;
            item.accountId = g_diskAccountId;
            item.seq = ++g_enqueueSeq;
            return;
        }
    }
    queue.push_back(PendingWrite{
        std::move(stats), pushCloud, bypassDiskMerge, gen, clearDirty, g_diskAccountId,
        ++g_enqueueSeq});
}

// Bump the mutation generation. Caller holds g_mutex.
static void BumpGenerationLocked(uint32_t appId) {
    ++g_dirtyGeneration[appId];
}

// Drain queued writes for one app. Must be called WITHOUT g_mutex held; brief
// g_mutex re-entry only re-validates the account snapshot and the dirty state.
static std::mutex& WriteMutexFor(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_writeMutex);
    auto& slot = g_writeMutexByApp[appId];
    if (!slot) slot = std::make_unique<std::mutex>();
    return *slot;
}
static void DrainPendingWrites(uint32_t appId);

// allowShrink: migration repair can lower double-counted buckets.
static void RecomputePlaytimeTotals(PlaytimeData& pt, bool allowShrink = false);
static bool EndSessionLocked(uint32_t appId);
static AppStats& GetOrCreateLocked(uint32_t appId);
static std::mutex& g_pushInFlightMutex = *new std::mutex();

void SetCloudProvider(CloudPullAllFn pullAll, CloudPushAllFn pushAll,
                      CloudPullLegacyFn pullLegacy,
                      CloudPullLegacyPlaytimeFn pullLegacyPlaytime,
                      CloudListLegacyPlaytimeFn listLegacyPlaytime) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cloudPullAll = std::move(pullAll);
    g_cloudPushAll = std::move(pushAll);
    g_cloudPullLegacy = std::move(pullLegacy);
    g_cloudPullLegacyPlaytime = std::move(pullLegacyPlaytime);
    g_cloudListLegacyPlaytime = std::move(listLegacyPlaytime);
}

// Pull account blob into g_cloudBlobByApp. Caller must NOT hold g_mutex.
static bool RefreshCloudBlobCache() {
    CloudPullAllFn pull;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        pull = g_cloudPullAll;
    }
    if (!pull) return false;

    std::unordered_map<uint32_t, std::string> fetched;
    if (!pull(fetched)) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_isNamespaceApp) {
        size_t before = fetched.size();
        for (auto it = fetched.begin(); it != fetched.end(); ) {
            if (!g_isNamespaceApp(it->first))
                it = fetched.erase(it);
            else
                ++it;
        }
        if (fetched.size() != before)
            LOG("[Stats] Cloud blob decontamination: %zu -> %zu app(s)", before, fetched.size());
    }
    static bool firstRefresh = true;
    size_t prevCount = g_cloudBlobByApp.size();
    g_cloudBlobByApp = std::move(fetched);
    g_cloudBlobMerged.clear();
    if (firstRefresh || g_cloudBlobByApp.size() != prevCount)
        LOG("[Stats] Cloud blob refreshed: %zu app(s)", g_cloudBlobByApp.size());
    if (firstRefresh) {
        size_t appsWithData = 0;
        for (const auto& [appId, json] : g_cloudBlobByApp) {
            AppStats cs;
            if (!ParseAppStatsJson(json, cs)) continue;
            if (!cs.achievements.empty() || !cs.stats.empty() || cs.playtime.minutesForever)
                appsWithData++;
        }
        if (appsWithData)
            LOG("[Stats] Cloud blob: %zu/%zu app(s) have stats/playtime data",
                appsWithData, g_cloudBlobByApp.size());
        firstRefresh = false;
    }
    return true;
}

// Return the cached cloud JSON for one app (from the last account-blob pull).
// Caller holds g_mutex. Empty string if the app has no cloud stats.
static std::string CloudJsonForAppLocked(uint32_t appId) {
    auto it = g_cloudBlobByApp.find(appId);
    return it != g_cloudBlobByApp.end() ? it->second : std::string();
}

void SetAccountIdProvider(AccountIdProvider provider) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_accountIdProvider = std::move(provider);
}

void SetSchemaMissingCallback(SchemaMissingCallback cb) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_schemaMissingCb = std::move(cb);
}

void SetNamespacePredicate(NamespacePredicate pred) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_isNamespaceApp = std::move(pred);
}

void SetEligibilityPredicate(NamespacePredicate pred) {
    std::lock_guard<std::mutex> lock(g_eligMutex);
    g_isEligible = std::move(pred);
}

// ── Native UserGameStats (BKV) reader ────────────────────────────────────
// Binary-KV tree: cache > <statId> > data + AchievementTimes.
namespace {

enum BkvType : uint8_t {
    BKV_SECTION = 0x00,
    BKV_STRING  = 0x01,
    BKV_INT     = 0x02,
    BKV_FLOAT   = 0x03,
    BKV_UINT64  = 0x07,
    BKV_END     = 0x08,
    BKV_INT64   = 0x0A,
};

struct BkvNode {
    BkvType type{};
    std::string name;
    uint32_t intVal = 0;
    float    floatVal = 0.0f;
    uint64_t uint64Val = 0;
    int64_t  int64Val = 0;
    std::string strVal;
    std::vector<BkvNode> children;
};

constexpr int    BKV_MAX_DEPTH = 128;
constexpr size_t BKV_MAX_NODES = 100000;

bool BkvRead(const uint8_t* data, size_t len, size_t& pos,
             std::vector<BkvNode>& out, int depth, size_t& totalNodes) {
    if (depth > BKV_MAX_DEPTH) return false;
    while (pos < len) {
        uint8_t tag = data[pos++];
        if (tag == BKV_END) return true;

        BkvNode node;
        node.type = static_cast<BkvType>(tag);

        const char* nameStart = reinterpret_cast<const char*>(data + pos);
        size_t nameEnd = pos;
        while (nameEnd < len && data[nameEnd] != 0) nameEnd++;
        if (nameEnd >= len) return false;
        node.name.assign(nameStart, nameEnd - pos);
        pos = nameEnd + 1;

        switch (node.type) {
        case BKV_SECTION:
            if (!BkvRead(data, len, pos, node.children, depth + 1, totalNodes))
                return false;
            break;
        case BKV_STRING: {
            const char* s = reinterpret_cast<const char*>(data + pos);
            size_t end = pos;
            while (end < len && data[end] != 0) end++;
            if (end >= len) return false;
            node.strVal.assign(s, end - pos);
            pos = end + 1;
            break;
        }
        case BKV_INT:
        case BKV_FLOAT:
            if (pos + 4 > len) return false;
            if (node.type == BKV_INT) std::memcpy(&node.intVal, data + pos, 4);
            else                      std::memcpy(&node.floatVal, data + pos, 4);
            pos += 4;
            break;
        case BKV_UINT64:
            if (pos + 8 > len) return false;
            std::memcpy(&node.uint64Val, data + pos, 8);
            pos += 8;
            break;
        case BKV_INT64:
            if (pos + 8 > len) return false;
            std::memcpy(&node.int64Val, data + pos, 8);
            pos += 8;
            break;
        default:
            return false;
        }
        if (++totalNodes > BKV_MAX_NODES) return false;
        out.push_back(std::move(node));
    }
    return depth == 0;
}

const BkvNode* BkvFind(const std::vector<BkvNode>& nodes, const std::string& name) {
    for (const auto& n : nodes)
        if (n.name == name) return &n;
    return nullptr;
}

// Coerce a "data" node's numeric value to uint32 (stat values and achievement
// bitfields are stored as INT; we only need the 32-bit payload for the wire).
uint32_t BkvDataAsU32(const BkvNode& dataNode) {
    switch (dataNode.type) {
        case BKV_INT:    return dataNode.intVal;
        case BKV_UINT64: return (uint32_t)dataNode.uint64Val;
        case BKV_INT64:  return (uint32_t)dataNode.int64Val;
        case BKV_FLOAT: { uint32_t v; std::memcpy(&v, &dataNode.floatVal, 4); return v; }
        default:         return 0;
    }
}

// Map (statId,bit) -> display name from schema BKV. Prefers English display name.
std::unordered_map<uint64_t, std::string>
ParseSchemaAchievementNames(const std::vector<BkvNode>& schemaRoot) {
    std::unordered_map<uint64_t, std::string> names;

    // Root is a single <appId> section; descend to "stats".
    const BkvNode* statsSec = nullptr;
    for (const auto& top : schemaRoot) {
        if (top.type != BKV_SECTION) continue;
        if (auto* s = BkvFind(top.children, "stats")) { statsSec = s; break; }
        if (top.name == "stats") { statsSec = &top; break; }
    }
    if (!statsSec) return names;

    for (const auto& stat : statsSec->children) {
        if (stat.type != BKV_SECTION) continue;
        bool numeric = !stat.name.empty();
        for (char c : stat.name) { if (c < '0' || c > '9') { numeric = false; break; } }
        if (!numeric) continue;
        uint32_t statId = (uint32_t)strtoul(stat.name.c_str(), nullptr, 10);

        const BkvNode* bits = BkvFind(stat.children, "bits");
        if (!bits) continue;

        for (const auto& bitSec : bits->children) {
            if (bitSec.type != BKV_SECTION) continue;
            bool bnum = !bitSec.name.empty();
            for (char c : bitSec.name) { if (c < '0' || c > '9') { bnum = false; break; } }
            if (!bnum) continue;
            uint32_t bit = (uint32_t)strtoul(bitSec.name.c_str(), nullptr, 10);
            if (bit >= 32) continue;

            std::string display;
            if (const BkvNode* disp = BkvFind(bitSec.children, "display")) {
                if (const BkvNode* nameSec = BkvFind(disp->children, "name")) {
                    if (const BkvNode* eng = BkvFind(nameSec->children, "english"))
                        display = eng->strVal;
                    // Fall back to the first localized string if no english.
                    if (display.empty() && !nameSec->children.empty())
                        display = nameSec->children.front().strVal;
                }
            }
            if (display.empty()) {
                if (const BkvNode* apiName = BkvFind(bitSec.children, "name"))
                    display = apiName->strVal;
            }
            if (!display.empty())
                names[((uint64_t)statId << 32) | bit] = display;
        }
    }
    return names;
}

// Parse merge strategy from schema (type_int + resolution_method).
std::unordered_map<uint32_t, StatMerge>
ParseSchemaMergeMethods(const std::vector<BkvNode>& schemaRoot) {
    std::unordered_map<uint32_t, StatMerge> out;

    const BkvNode* statsSec = nullptr;
    for (const auto& top : schemaRoot) {
        if (top.type != BKV_SECTION) continue;
        if (auto* s = BkvFind(top.children, "stats")) { statsSec = s; break; }
        if (top.name == "stats") { statsSec = &top; break; }
    }
    if (!statsSec) return out;

    for (const auto& stat : statsSec->children) {
        if (stat.type != BKV_SECTION) continue;
        bool numeric = !stat.name.empty();
        for (char c : stat.name) { if (c < '0' || c > '9') { numeric = false; break; } }
        if (!numeric) continue;
        uint32_t statId = (uint32_t)strtoul(stat.name.c_str(), nullptr, 10);

        int typeInt = 0, resMeth = 0;
        if (const BkvNode* ti = BkvFind(stat.children, "type_int"))
            typeInt = (int)ti->intVal;
        if (const BkvNode* rm = BkvFind(stat.children, "resolution_method"))
            resMeth = (int)rm->intVal;

        if (typeInt == 4) {
            out[statId] = StatMerge::BitwiseOr;
        } else if (resMeth == 1) {
            out[statId] = StatMerge::BitwiseOr;
        } else if (resMeth == 2) {
            // type_int: 1=INT (signed), 2=FLOAT, 3=AVGRATE (float)
            out[statId] = (typeInt >= 2) ? StatMerge::MaxFloat : StatMerge::MaxInt;
        } else {
            out[statId] = StatMerge::Overwrite;
        }
    }
    return out;
}

} // namespace


static uint32_t NowUnix() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Per-account directory: stats/<accountId>/. Returns empty if no account is
// known yet; callers must not perform disk I/O with an empty path.
static std::string AccountStatsDir() {
    if (g_diskAccountId != 0)
        return g_storageRoot + "/" + std::to_string(g_diskAccountId);
    LOG("[Stats] WARNING: AccountStatsDir called with g_diskAccountId=0");
    return std::string();
}

static std::string StatsPath(uint32_t appId) {
    std::string dir = AccountStatsDir();
    if (dir.empty()) return std::string();
    return dir + "/" + std::to_string(appId) + ".json";
}

static std::string SchemaPath(uint32_t appId) {
    std::string dir = AccountStatsDir();
    if (dir.empty()) return std::string();
    return dir + "/schemas/" + std::to_string(appId) + ".bin";
}

static uint32_t Crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc >> 1) ^ (0xEDB88320 & (-(int32_t)(crc & 1)));
        }
    }
    return ~crc;
}

// Seed playtime from localconfig.vdf (catches sessions without CR loaded).
static void ReconcileLocalConfig(const std::string& steamPath) {
    std::error_code ec;
    fs::path userdataDir = fs::path(steamPath) / "userdata";
    if (!fs::exists(userdataDir, ec)) return;

    // Only reconcile current account to prevent cross-account contamination.
    uint32_t currentAcct = g_accountIdProvider ? g_accountIdProvider() : 0;
    if (currentAcct == 0) return;
    std::string acctIdStr = std::to_string(currentAcct);

    int reconciled = 0;
    fs::path acctDir = userdataDir / acctIdStr;
    if (!fs::is_directory(acctDir, ec)) return;

    fs::path lcPath = acctDir / "config" / "localconfig.vdf";
    if (!fs::exists(lcPath, ec)) return;

    std::ifstream f(lcPath);
    if (!f.good()) return;
    std::string vdf((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
    f.close();
    if (vdf.empty()) return;

    // Find the apps section: UserLocalConfigStore > Software > Valve > Steam > {Apps|apps}.
    // Steam has shipped both casings of the leaf key across builds.
    const char* appsKey = "apps";
    const char* basePath[] = {"UserLocalConfigStore", "Software", "Valve", "Steam", appsKey};
    size_t appsStart = 0, appsEnd = 0;
    if (!VdfUtil::FindVdfSectionRange(vdf, basePath, 5, appsStart, appsEnd)) {
        appsKey = "Apps";
        basePath[4] = appsKey;
        if (!VdfUtil::FindVdfSectionRange(vdf, basePath, 5, appsStart, appsEnd)) {
            LOG("[Stats] Reconcile: apps section not found in %s", lcPath.string().c_str());
            return;
        }
    }
    // Enumerate child sections (each is an appid)
    VdfUtil::ForEachChildInSection(vdf, basePath, 5, [&](std::string_view name) -> bool {
            uint32_t appId = 0;
            // Parse appid from section name
            for (char c : name) {
                if (c < '0' || c > '9') return true; // skip non-numeric
                appId = appId * 10 + (c - '0');
            }
            if (appId == 0) return true;

            // We only manage namespace apps. Real owned games keep their native,
            // server-tracked playtime and are never reconciled or synced.
            bool isNs = g_isNamespaceApp && g_isNamespaceApp(appId);
            if (!isNs || !IsEligible(appId)) return true;
            LOG("[Stats] Reconcile: considering app %u (ns=1)", appId);

            std::string appIdStr = std::to_string(appId);
            const char* appPath[] = {"UserLocalConfigStore", "Software", "Valve", "Steam", appsKey, appIdStr.c_str()};
            uint32_t vdfLastPlayed = 0;
            uint32_t vdfPlaytime = 0;
            uint32_t vdfPlaytime2wks = 0;

            VdfUtil::ForEachFieldInSection(vdf, appPath, 6, [&](const VdfUtil::FieldInfo& fi) -> bool {
                if (fi.key == "LastPlayed")
                    try { vdfLastPlayed = (uint32_t)std::stoul(std::string(fi.value)); } catch (...) {}
                else if (fi.key == "Playtime")
                    try { vdfPlaytime = (uint32_t)std::stoul(std::string(fi.value)); } catch (...) {}
                else if (fi.key == "Playtime2wks")
                    try { vdfPlaytime2wks = (uint32_t)std::stoul(std::string(fi.value)); } catch (...) {}
                return true;
            });
            if (vdfLastPlayed == 0 && vdfPlaytime == 0) return true;

            auto cacheIt = g_cache.find(appId);
            if (cacheIt == g_cache.end()) {
                LoadAppStatsLocked(appId, g_cache[appId]);
                cacheIt = g_cache.find(appId);
            } else if (g_diskLoadPending.count(appId)) {
                // A cached-but-hollow entry from a pre-login access (before the
                // account was resolved) never loaded its on-disk playtime. The
                // shortfall math below would treat real playtime as zero and
                // double-count it. Reload from disk now that the account is known.
                if (LoadAppStatsLocked(appId, cacheIt->second))
                    g_diskLoadPending.erase(appId);
            }
            AppStats& stats = cacheIt->second;

            bool changed = false;
            if (vdfLastPlayed > stats.playtime.lastPlayedTime) {
                stats.playtime.lastPlayedTime = vdfLastPlayed;
                changed = true;
            }

            // Recompute migrated bucket shortfall (repairs double-counted totals).
            static const std::string kMigratedBucket = "__migrated_localconfig";
            if (vdfPlaytime > 0) {
                uint64_t otherTotal = 0;
                for (const auto& [dev, dp] : stats.playtime.perDevice) {
                    if (dev == kMigratedBucket) {
                        // Include other platforms' fields from the migrated bucket
                        // to prevent double-counting across platforms.
#ifdef _WIN32
                        otherTotal += (uint64_t)dp.mac + dp.lin;
#elif defined(__APPLE__)
                        otherTotal += (uint64_t)dp.windows + dp.lin;
#else
                        otherTotal += (uint64_t)dp.windows + dp.mac;
#endif
                    } else {
                        otherTotal += (uint64_t)dp.windows + dp.mac + dp.lin;
                    }
                }
                uint32_t shortfall = (vdfPlaytime > otherTotal)
                    ? (uint32_t)(vdfPlaytime - otherTotal) : 0u;
                LOG("[Stats] Reconcile app=%u: vdfPlaytime=%u otherTotal=%llu shortfall=%u (perDevice=%zu, forever_before=%u)",
                    appId, vdfPlaytime, (unsigned long long)otherTotal, shortfall,
                    stats.playtime.perDevice.size(), stats.playtime.minutesForever);
                if (shortfall > 0) {
                    DevicePlaytime& mig = stats.playtime.perDevice[kMigratedBucket];
#ifdef _WIN32
                    mig.windows = shortfall;
#elif defined(__APPLE__)
                    mig.mac = shortfall;
#else
                    mig.lin = shortfall;
#endif
                } else {
                    // No shortfall: real device buckets already cover the vdf
                    // playtime. Don't leave (or create) an empty synthetic bucket.
                    stats.playtime.perDevice.erase(kMigratedBucket);
                }
                // Only a floor while we have no day buckets of our own. Steam
                // leaves Playtime2wks at 0 for namespace apps (its server never
                // sees them), so this is a no-op there -- and once day tracking
                // is live the derived value must stay free to shrink.
                if (!stats.playtime.daysTracked)
                    stats.playtime.minutesLastTwoWeeks =
                        (std::max)(stats.playtime.minutesLastTwoWeeks, vdfPlaytime2wks);
                RecomputePlaytimeTotals(stats.playtime, /*allowShrink=*/true);
                changed = true;
            }

            if (!changed) return true;

            RecomputePlaytimeTotals(stats.playtime, /*allowShrink=*/true);

            QueueWriteLocked(appId, stats, /*pushCloud=*/false, /*bypassDiskMerge=*/true);
            reconciled++;
            return true;
        });
    if (reconciled > 0) {
        LOG("[Stats] Reconciled %d apps from localconfig.vdf", reconciled);
    }
}

void Init(const std::string& storageRoot, const std::string& steamPath) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_storageRoot = storageRoot + "/stats";
    g_cloudRoot = storageRoot;
    g_steamPath = steamPath;
    fs::create_directories(g_storageRoot);
    fs::create_directories(g_storageRoot + "/schemas");

    LOG("[Stats] Store initialized at %s", g_storageRoot.c_str());
}

// Migrate unscoped stats files to account-scoped directory. Caller holds g_mutex.
static void MigrateUnscopedFiles(uint32_t accountId) {
    std::error_code ec;
    fs::path rootDir = FileUtil::Utf8ToPath(g_storageRoot);
    fs::path acctDir = rootDir / std::to_string(accountId);
    fs::create_directories(acctDir, ec);
    fs::create_directories(acctDir / "schemas", ec);

    size_t moved = 0;
    // Move top-level .json files (stats/<appId>.json -> stats/<accountId>/<appId>.json)
    for (const auto& entry : fs::directory_iterator(rootDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".json") continue;
        fs::path dest = acctDir / entry.path().filename();
        if (!fs::exists(dest, ec)) {
            fs::rename(entry.path(), dest, ec);
            ++moved;
        } else {
            fs::remove(entry.path(), ec); // account dir already has data; discard stale
        }
    }
    // Move schemas (stats/schemas/<appId>.bin -> stats/<accountId>/schemas/<appId>.bin)
    fs::path oldSchemas = rootDir / "schemas";
    if (fs::is_directory(oldSchemas, ec)) {
        for (const auto& entry : fs::directory_iterator(oldSchemas, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() != ".bin") continue;
            fs::path dest = acctDir / "schemas" / entry.path().filename();
            if (!fs::exists(dest, ec)) {
                fs::rename(entry.path(), dest, ec);
                ++moved;
            } else {
                fs::remove(entry.path(), ec);
            }
        }
    }
    if (moved)
        LOG("[Stats] Migrated %zu unscoped stats file(s) into account dir %u", moved, accountId);
}

// Ensure the per-account disk directory exists. Called under g_mutex.
static void EnsureAccountDir() {
    if (g_diskAccountId == 0) return;
    std::error_code ec;
    std::string dir = AccountStatsDir();
    fs::create_directories(FileUtil::Utf8ToPath(dir), ec);
    fs::create_directories(FileUtil::Utf8ToPath(dir + "/schemas"), ec);
}

bool ResetForAccountSwitch(uint32_t newAccountId) {
    std::unique_lock<std::mutex> lock(g_mutex);
    // First account seen this process: record it, nothing to wipe. A genuine
    // switch is only newAccountId != g_lastSeenAccountId with a prior non-zero
    // value. accountId 0 (not-yet-resolved) must never be treated as a switch.
    if (newAccountId == 0) return false;
    if (g_lastSeenAccountId == 0) {
        g_lastSeenAccountId = newAccountId;
        g_diskAccountId = newAccountId;
        EnsureAccountDir();
        // Migrate any leftover non-scoped files from prior versions into the
        // per-account directory so existing users don't lose their stats history.
        MigrateUnscopedFiles(newAccountId);
        LOG("[Stats] First account seen: %u (disk path: %s)", newAccountId, AccountStatsDir().c_str());
        return false;
    }
    if (newAccountId == g_lastSeenAccountId) return false;

    // Genuine account switch: drain active sessions so in-flight playtime is not
    // silently lost, push the old account's blob, then hard-clear everything.
    LOG("[Stats] Account switch %u -> %u: clearing %zu cached app(s), %zu dirty, "
        "%zu active session(s)", g_lastSeenAccountId, newAccountId,
        g_cache.size(), g_dirty.size(), g_activeSessions.size());

    // Drain active sessions: accrue elapsed minutes into cache + cloud blob.
    // Copy keys first -- EndSessionLocked erases from g_activeSessions.
    std::vector<uint32_t> activeApps;
    activeApps.reserve(g_activeSessions.size());
    for (const auto& [appId, _] : g_activeSessions)
        activeApps.push_back(appId);
    for (uint32_t appId : activeApps)
        EndSessionLocked(appId);

    // Drain queued writes (fsync off-lock) so the outgoing blob snapshot below
    // includes session-end updates. g_diskAccountId is still the old account,
    // so the drained items are not dropped as stale.
    {
        std::vector<uint32_t> drainApps;
        drainApps.reserve(g_pendingWrites.size());
        for (const auto& [pendingApp, queue] : g_pendingWrites)
            if (!queue.empty()) drainApps.push_back(pendingApp);
        lock.unlock();
        for (uint32_t appId : drainApps) DrainPendingWrites(appId);
        lock.lock();
    }

    // Push the old account's blob synchronously before clearing state.
    // g_accountIdProvider already returns newAccountId, so bypass the normal
    // push path and use the old account ID directly.
    if (g_accountBlobDirty && g_cloudPushAll) {
        auto snapshot = g_cloudBlobByApp;
        auto push = g_cloudPushAll;
        uint32_t oldAccountId = g_lastSeenAccountId;
        LOG("[Stats] Account switch: flushing blob for outgoing account %u (%zu app(s))",
            oldAccountId, snapshot.size());
        g_accountBlobDirty = false;
        // Release g_mutex for the blocking push, then re-acquire.
        lock.unlock();
        bool pushed = false;
        {
            std::lock_guard<std::mutex> pushLock(g_pushInFlightMutex);
            pushed = push(snapshot);
        }
        lock.lock();
        if (!pushed)
            LOG("[Stats] Account switch: outgoing account %u blob push FAILED",
                oldAccountId);
    }

    g_cache.clear();
    g_importAttempted.clear();
    g_cloudBlobByApp.clear();
    g_cloudBlobMerged.clear();
    g_dirty.clear();
    g_dirtyGeneration.clear();
    g_pendingWrites.clear();
    {
        std::lock_guard<std::mutex> wlock(g_writeMutex);
        g_lastWrittenSeq.clear();
    }
    g_activeSessions.clear();
    g_carrySeconds.clear();
    g_resetApps.clear();
    g_diskLoadPending.clear();
    g_accountBlobDirty = false;
    g_seedDone.store(false, std::memory_order_release);
    g_lastSeenAccountId = newAccountId;
    g_diskAccountId = newAccountId;
    EnsureAccountDir();
    // No need to wipe the old account's disk files -- they're in a separate
    // directory (stats/<oldAccountId>/) and won't be read by the new account.
    return true;
}

void ResetForTesting() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cache.clear();
    g_importAttempted.clear();
    g_cloudBlobByApp.clear();
    g_cloudBlobMerged.clear();
    g_dirty.clear();
    g_dirtyGeneration.clear();
    g_pendingWrites.clear();
    {
        std::lock_guard<std::mutex> wlock(g_writeMutex);
        g_lastWrittenSeq.clear();
    }
    g_activeSessions.clear();
    g_carrySeconds.clear();
    g_resetApps.clear();
    g_diskLoadPending.clear();
    g_accountBlobDirty = false;
    g_accountBlobPushInFlight = false;
    g_accountBlobGeneration = 0;
    g_lastSeenAccountId = 0;
    g_diskAccountId = 0;
}

// Import native UserGameStats + schema blobs. Caller holds g_mutex.
static bool ImportNativeStats(uint32_t appId, AppStats& out,
                              uint32_t nativeAppId = 0) {
    if (g_steamPath.empty() || !g_accountIdProvider) return false;
    uint32_t accountId = g_accountIdProvider();
    if (accountId == 0) return false;

    // Schema: appcache/stats/UserGameStatsSchema_<appId>.bin
    {
        fs::path schemaPath = FileUtil::Utf8ToPath(g_steamPath) / "appcache" / "stats"
            / ("UserGameStatsSchema_" + std::to_string(appId) + ".bin");
        std::ifstream sf(schemaPath, std::ios::binary);
        if (sf.good()) {
            out.schema.assign(std::istreambuf_iterator<char>(sf),
                              std::istreambuf_iterator<char>());
        }
        // Refresh schema from Steam's server (picks up newly-added achievements).
        if (g_schemaMissingCb)
            g_schemaMissingCb(appId);
    }

    // Stats: appcache/stats/UserGameStats_<accountId>_<nativeAppId>.bin
    // The native key normally equals appId, but FakeAppID hosts can keep the
    // real schema/cloud namespace while Steam writes under a different key.
    if (nativeAppId == 0) nativeAppId = appId;
    fs::path statsPath = FileUtil::Utf8ToPath(g_steamPath) / "appcache" / "stats"
        / ("UserGameStats_" + std::to_string(accountId) + "_" + std::to_string(nativeAppId) + ".bin");
    std::ifstream f(statsPath, std::ios::binary);
    if (!f.good())
        return !out.schema.empty();
    std::vector<uint8_t> blob((std::istreambuf_iterator<char>(f)),
                              std::istreambuf_iterator<char>());
    f.close();
    if (blob.empty())
        return !out.schema.empty();

    size_t pos = 0, nodeCount = 0;
    std::vector<BkvNode> root;
    if (!BkvRead(blob.data(), blob.size(), pos, root, 0, nodeCount))
        return !out.schema.empty();

    const BkvNode* cache = BkvFind(root, "cache");
    if (!cache)
        return !out.schema.empty();

    // Parse the schema (if present) for human-readable achievement names and
    // per-stat merge strategies (type_int / resolution_method).
    std::unordered_map<uint64_t, std::string> achNames;
    std::unordered_map<uint32_t, StatMerge> mergeMethods;
    if (!out.schema.empty()) {
        size_t spos = 0, snodes = 0;
        std::vector<BkvNode> sroot;
        if (BkvRead(out.schema.data(), out.schema.size(), spos, sroot, 0, snodes)) {
            achNames = ParseSchemaAchievementNames(sroot);
            mergeMethods = ParseSchemaMergeMethods(sroot);
        }
    }

    size_t importedStats = 0;
    for (const auto& stat : cache->children) {
        if (stat.type != BKV_SECTION) continue;       // skip crc / PendingChanges
        // Section name is the decimal stat id.
        uint32_t statId = 0;
        bool numeric = !stat.name.empty();
        for (char c : stat.name) { if (c < '0' || c > '9') { numeric = false; break; } }
        if (!numeric) continue;
        statId = (uint32_t)strtoul(stat.name.c_str(), nullptr, 10);

        const BkvNode* dataNode = BkvFind(stat.children, "data");
        if (!dataNode) continue;
        uint32_t value = BkvDataAsU32(*dataNode);

        StatMerge mm = StatMerge::Overwrite;
        auto mmIt = mergeMethods.find(statId);
        if (mmIt != mergeMethods.end()) mm = mmIt->second;
        out.stats.push_back(StatEntry{statId, value, mm});
        ++importedStats;

        // Achievement unlock times -> AchievementBlock. The 'data' INT is the
        // unlocked-bit bitfield; AchievementTimes holds per-bit timestamps.
        const BkvNode* achTimes = BkvFind(stat.children, "AchievementTimes");
        if (achTimes) {
            AchievementBlock blk{};
            blk.statId = statId;
            blk.bits = value;
            for (const auto& bitNode : achTimes->children) {
                if (bitNode.type != BKV_INT) continue;
                uint32_t bit = (uint32_t)strtoul(bitNode.name.c_str(), nullptr, 10);
                if (bit < 32) blk.unlockTimes[bit] = bitNode.intVal;
            }
            // Attach human-readable names from the schema (for all 32 bits that
            // have one, not just unlocked -- the UI may show locked ones too).
            if (!achNames.empty()) {
                for (uint32_t bit = 0; bit < 32; bit++) {
                    auto it = achNames.find(((uint64_t)statId << 32) | bit);
                    if (it != achNames.end()) blk.names[bit] = it->second;
                }
            }
            out.achievements.push_back(blk);
        }
    }

    ReconcileAchievementBits(out.stats, out.achievements);
    return importedStats > 0 || !out.schema.empty();
}

// Writes UserGameStats .bin for SLSsteam's NO_CONNECTION fallback.
// Format: cache { crc; PendingChanges; <statId> { data; AchievementTimes { <bit>=ts } } }

namespace {

class BkvWriter {
public:
    void BeginSection(const char* name) {
        m_buf.push_back(BKV_SECTION);
        WriteCStr(name);
    }
    void EndSection() { m_buf.push_back(BKV_END); }

    void WriteInt(const char* name, uint32_t val) {
        m_buf.push_back(BKV_INT);
        WriteCStr(name);
        WriteU32(val);
    }

    const std::vector<uint8_t>& Data() const { return m_buf; }

private:
    void WriteCStr(const char* s) {
        while (*s) m_buf.push_back(static_cast<uint8_t>(*s++));
        m_buf.push_back(0);
    }
    void WriteU32(uint32_t v) {
        m_buf.push_back(v & 0xFF);
        m_buf.push_back((v >> 8) & 0xFF);
        m_buf.push_back((v >> 16) & 0xFF);
        m_buf.push_back((v >> 24) & 0xFF);
    }

    std::vector<uint8_t> m_buf;
};

} // anon namespace

// Caller holds g_mutex.
static bool ExportNativeStats(uint32_t appId, const AppStats& stats) {
    if (g_steamPath.empty() || !g_accountIdProvider) return false;
    uint32_t accountId = g_accountIdProvider();
    if (accountId == 0) return false;

    if (stats.stats.empty() && stats.achievements.empty()) return false;

    std::unordered_map<uint32_t, const AchievementBlock*> achMap;
    for (const auto& a : stats.achievements)
        achMap[a.statId] = &a;

    std::unordered_set<uint32_t> emittedAch;

    BkvWriter bkv;
    bkv.BeginSection("cache");
    bkv.WriteInt("crc", stats.crcStats);
    bkv.WriteInt("PendingChanges", 0);

    for (const auto& s : stats.stats) {
        char statName[16];
        snprintf(statName, sizeof(statName), "%u", s.statId);

        bkv.BeginSection(statName);
        bkv.WriteInt("data", s.value);

        auto achIt = achMap.find(s.statId);
        if (achIt != achMap.end()) {
            emittedAch.insert(s.statId);
            const AchievementBlock& blk = *achIt->second;
            bkv.BeginSection("AchievementTimes");
            for (uint32_t bit = 0; bit < 32; bit++) {
                if (blk.unlockTimes[bit] != 0) {
                    char bitName[8];
                    snprintf(bitName, sizeof(bitName), "%u", bit);
                    bkv.WriteInt(bitName, blk.unlockTimes[bit]);
                }
            }
            bkv.EndSection(); // AchievementTimes
        }
        bkv.EndSection(); // stat section
    }

    // Orphan AchievementBlocks (no matching StatEntry, e.g. cross-device merge).
    for (const auto& a : stats.achievements) {
        if (emittedAch.count(a.statId)) continue;
        char statName[16];
        snprintf(statName, sizeof(statName), "%u", a.statId);
        bkv.BeginSection(statName);
        bkv.WriteInt("data", a.bits);  // bitfield is the stat value for achievement stats
        bkv.BeginSection("AchievementTimes");
        for (uint32_t bit = 0; bit < 32; bit++) {
            if (a.unlockTimes[bit] != 0) {
                char bitName[8];
                snprintf(bitName, sizeof(bitName), "%u", bit);
                bkv.WriteInt(bitName, a.unlockTimes[bit]);
            }
        }
        bkv.EndSection(); // AchievementTimes
        bkv.EndSection(); // stat section
    }

    bkv.EndSection(); // cache
    bkv.EndSection(); // root terminator

    fs::path statsDir = FileUtil::Utf8ToPath(g_steamPath) / "appcache" / "stats";
    std::error_code ec;
    fs::create_directories(statsDir, ec);

    fs::path statsPath = statsDir /
        ("UserGameStats_" + std::to_string(accountId) + "_" + std::to_string(appId) + ".bin");
    if (!FileUtil::AtomicWriteBinary(FileUtil::PathToUtf8(statsPath),
                                     bkv.Data().data(), bkv.Data().size())) {
        LOG("[Stats] ExportNativeStats app=%u: failed to write %s",
            appId, FileUtil::PathToUtf8(statsPath).c_str());
        return false;
    }

    // Schema too, if available (Steam needs it for achievement names/icons).
    if (!stats.schema.empty()) {
        fs::path schemaPath = statsDir /
            ("UserGameStatsSchema_" + std::to_string(appId) + ".bin");
        if (!FileUtil::AtomicWriteBinary(FileUtil::PathToUtf8(schemaPath),
                                         stats.schema.data(), stats.schema.size()))
            LOG("[Stats] ExportNativeStats app=%u: failed to write %s",
                appId, FileUtil::PathToUtf8(schemaPath).c_str());
    }

    LOG("[Stats] ExportNativeStats app=%u: wrote %zu bytes (%zu stats, %zu ach blocks)",
        appId, bkv.Data().size(), stats.stats.size(), stats.achievements.size());
    return true;
}

// Parse the JSON document (stats/achievements/playtime) into `out`.
// Does NOT touch the separate on-disk schema blob.
static bool ParseAppStatsJson(const std::string& content, AppStats& out) {
    auto root = Json::Parse(content);
    if (root.isNull()) return false;

    out.crcStats = (uint32_t)root["crc_stats"].integer();
    out.stats.clear();
    out.achievements.clear();
    out.playtime = {};

    const auto& statsArr = root["stats"];
    if (statsArr.type == Json::Type::Array) {
        for (size_t i = 0; i < statsArr.size(); i++) {
            const auto& item = statsArr[i];
            StatEntry e;
            e.statId = (uint32_t)item["id"].integer();
            e.value = (uint32_t)item["value"].integer();
            const auto& mf = item["merge"];
            if (mf.type == Json::Type::Number)
                e.merge = static_cast<StatMerge>((uint8_t)mf.integer());
            out.stats.push_back(e);
        }
    }

    const auto& achArr = root["achievements"];
    if (achArr.type == Json::Type::Array) {
        for (size_t i = 0; i < achArr.size(); i++) {
            const auto& item = achArr[i];
            AchievementBlock blk = {};
            blk.statId = (uint32_t)item["stat_id"].integer();
            blk.bits = (uint32_t)item["bits"].integer();
            const auto& times = item["unlock_times"];
            if (times.type == Json::Type::Array) {
                for (size_t j = 0; j < times.size() && j < 32; j++) {
                    blk.unlockTimes[j] = (uint32_t)times[j].integer();
                }
            }
            const auto& names = item["names"];
            if (names.type == Json::Type::Array) {
                for (size_t j = 0; j < names.size() && j < 32; j++)
                    blk.names[j] = names[j].str();
            }
            out.achievements.push_back(blk);
        }
    }

    ReconcileAchievementBits(out.stats, out.achievements);

    const auto& pt = root["playtime"];
    if (pt.type == Json::Type::Object) {
        out.playtime.minutesForever = (uint32_t)pt["minutes_forever"].integer();
        out.playtime.minutesLastTwoWeeks = (uint32_t)pt["minutes_2weeks"].integer();
        out.playtime.lastPlayedTime = (uint32_t)pt["last_played"].integer();
        out.playtime.playtimeWindows = (uint32_t)pt["windows"].integer();
        out.playtime.playtimeMac = (uint32_t)pt["mac"].integer();
        out.playtime.playtimeLinux = (uint32_t)pt["linux"].integer();

        // Per-device sub-totals (authoritative). Object: deviceId -> {windows,mac,linux}.
        const auto& pd = pt["per_device"];
        if (pd.type == Json::Type::Object) {
            for (const auto& [dev, v] : pd.objVal) {
                if (v.type != Json::Type::Object) continue;
                DevicePlaytime dp;
                dp.windows = (uint32_t)v["windows"].integer();
                dp.mac     = (uint32_t)v["mac"].integer();
                dp.lin     = (uint32_t)v["linux"].integer();
                // Day buckets for the rolling two-week window. Absent in blobs
                // written before day tracking; those keep the legacy merge.
                const auto& days = v["days"];
                if (days.type == Json::Type::Object) {
                    out.playtime.daysTracked = true;
                    for (const auto& [dayStr, mins] : days.objVal) {
                        try {
                            dp.days[(uint32_t)std::stoul(dayStr)] =
                                (uint32_t)mins.integer();
                        } catch (...) {}
                    }
                }
                out.playtime.perDevice[dev] = dp;
            }
        }
        // Empty perDevice with real platform totals (legacy blob or off-playtime
        // push): shim totals into synthetic legacy buckets so they aren't zeroed.
        if (out.playtime.perDevice.empty()) {
            if (out.playtime.playtimeWindows)
                out.playtime.perDevice["__legacy_windows"].windows = out.playtime.playtimeWindows;
            if (out.playtime.playtimeMac)
                out.playtime.perDevice["__legacy_mac"].mac = out.playtime.playtimeMac;
            if (out.playtime.playtimeLinux)
                out.playtime.perDevice["__legacy_linux"].lin = out.playtime.playtimeLinux;
        }
        RecomputePlaytimeTotals(out.playtime);
    }

    return true;
}

// Serialize the stats document (everything except the raw schema blob) to JSON.
static std::string BuildAppStatsJson(const AppStats& stats) {
    Json::Value root = Json::Object();
    root.objVal["crc_stats"] = Json::Number(stats.crcStats);

    Json::Value statsArr = Json::Array();
    for (auto& s : stats.stats) {
        Json::Value item = Json::Object();
        item.objVal["id"] = Json::Number(s.statId);
        item.objVal["value"] = Json::Number(s.value);
        if (s.merge != StatMerge::Overwrite)
            item.objVal["merge"] = Json::Number((uint32_t)s.merge);
        statsArr.arrVal.push_back(std::move(item));
    }
    root.objVal["stats"] = std::move(statsArr);

    Json::Value achArr = Json::Array();
    for (auto& a : stats.achievements) {
        Json::Value item = Json::Object();
        item.objVal["stat_id"] = Json::Number(a.statId);
        item.objVal["bits"] = Json::Number(a.bits);
        Json::Value times = Json::Array();
        for (int i = 0; i < 32; i++) {
            times.arrVal.push_back(Json::Number(a.unlockTimes[i]));
        }
        item.objVal["unlock_times"] = std::move(times);
        // Human-readable per-bit names from the schema (may be empty strings).
        bool anyName = false;
        for (int i = 0; i < 32; i++) if (!a.names[i].empty()) { anyName = true; break; }
        if (anyName) {
            Json::Value namesArr = Json::Array();
            for (int i = 0; i < 32; i++)
                namesArr.arrVal.push_back(Json::String(a.names[i]));
            item.objVal["names"] = std::move(namesArr);
        }
        achArr.arrVal.push_back(std::move(item));
    }
    root.objVal["achievements"] = std::move(achArr);

    Json::Value pt = Json::Object();
    pt.objVal["minutes_forever"] = Json::Number(stats.playtime.minutesForever);
    pt.objVal["minutes_2weeks"] = Json::Number(stats.playtime.minutesLastTwoWeeks);
    pt.objVal["last_played"] = Json::Number(stats.playtime.lastPlayedTime);
    pt.objVal["windows"] = Json::Number(stats.playtime.playtimeWindows);
    pt.objVal["mac"] = Json::Number(stats.playtime.playtimeMac);
    pt.objVal["linux"] = Json::Number(stats.playtime.playtimeLinux);
    // Authoritative per-device sub-totals (the merge source of truth).
    Json::Value perDev = Json::Object();
    for (const auto& [dev, dp] : stats.playtime.perDevice) {
        Json::Value d = Json::Object();
        d.objVal["windows"] = Json::Number(dp.windows);
        d.objVal["mac"] = Json::Number(dp.mac);
        d.objVal["linux"] = Json::Number(dp.lin);
        // Only when populated: an older build ignores the key, and a device with
        // nothing in the window writes the same shape it always did.
        if (!dp.days.empty()) {
            Json::Value days = Json::Object();
            for (const auto& [day, mins] : dp.days)
                days.objVal[std::to_string(day)] = Json::Number(mins);
            d.objVal["days"] = std::move(days);
        }
        perDev.objVal[dev] = std::move(d);
    }
    pt.objVal["per_device"] = std::move(perDev);
    root.objVal["playtime"] = std::move(pt);

    return Json::Stringify(root);
}

// Hostname matches Steam's machine_names convention; stable across restarts.
static const std::string& ThisDeviceId() {
    static const std::string id = [] {
#ifdef _WIN32
        char buf[256]; DWORD len = sizeof(buf);
        if (GetComputerNameA(buf, &len) && len > 0) return std::string(buf, len);
#else
        char buf[256];
        if (gethostname(buf, sizeof(buf)) == 0) return std::string(buf);
#endif
        return std::string("UNKNOWN");
    }();
    return id;
}

// A single device+platform sub-total can never plausibly exceed continuous
// wall-clock playtime since Steam launched (Sept 2003, ~22 yrs ≈ 11.6M minutes).
// Anything above this is corruption (a double-count/feedback loop), not real
// playtime. Clamping each bucket here is defense-in-depth: it caps pathological
// values from ANY merge path -- present or future -- before they enter the sum,
// independent of the specific bug that produced them.
static constexpr uint32_t kMaxPlausiblePlaytimeMinutes = 13u * 1000u * 1000u; // ~24.7 yrs

static constexpr uint32_t kSecondsPerDay = 24u * 60 * 60;
static constexpr uint32_t kTwoWeekDays = 14;

// Day bucket index in LOCAL time (Steam buckets by local day; UTC put BRT
// evenings into the next day). Days-from-civil, exact across DST.
static uint32_t LocalDayIndex(uint32_t nowUnix) {
    time_t t = (time_t)nowUnix;
    struct tm lt = {};
    if (!localtime_r(&t, &lt)) return nowUnix / kSecondsPerDay;
    int y = lt.tm_year + 1900;
    unsigned m = (unsigned)(lt.tm_mon + 1);
    unsigned d = (unsigned)lt.tm_mday;
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days > 0 ? (uint32_t)days : 0;
}

// Drop day buckets outside the rolling two-week window and sum what remains. A
// day survives while any part of it is inside the window, so the total is never
// short by a partial day. Returns the surviving minutes.
//
// Future days are dropped too, not just expired ones: a device with a wrong
// clock (dead RTC, dual-boot offset) would otherwise write a bucket that never
// reaches the cutoff, pinning the two-week total forever and growing the map
// without bound -- the exact failure this derivation exists to avoid. One day of
// slack absorbs timezone and rounding skew.
static uint32_t PruneAndSumRecentDays(PlaytimeData& pt) {
    const uint32_t today = LocalDayIndex(NowUnix());
    const uint32_t minDay = today >= kTwoWeekDays ? today - kTwoWeekDays : 0;
    const uint32_t maxDay = today + 1;   // one day of slack, as before
    uint64_t total = 0;
    for (auto& [dev, dp] : pt.perDevice) {
        for (auto it = dp.days.begin(); it != dp.days.end(); ) {
            if (it->first < minDay || it->first > maxDay) {
                it = dp.days.erase(it);
            } else {
                total += it->second;
                ++it;
            }
        }
    }
    return total > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)total;
}

// Recompute the derived totals from the authoritative per-device sub-totals.
static void RecomputePlaytimeTotals(PlaytimeData& pt, bool allowShrink) {
    // Clamp each per-device platform bucket to a physically plausible ceiling so
    // one corrupt sub-total cannot inflate the aggregate. This mutates perDevice
    // (the merge source of truth) so the cap also survives the next round-trip.
    for (auto& [dev, dp] : pt.perDevice) {
        dp.windows = (std::min)(dp.windows, kMaxPlausiblePlaytimeMinutes);
        dp.mac     = (std::min)(dp.mac,     kMaxPlausiblePlaytimeMinutes);
        dp.lin     = (std::min)(dp.lin,     kMaxPlausiblePlaytimeMinutes);
    }
    // Prune the rolling window before the totals below, so an expired day cannot
    // be counted. Applied to minutesLastTwoWeeks at each exit (it must be floored
    // by minutesForever, which is only final further down).
    uint32_t recentDays = PruneAndSumRecentDays(pt);
    uint64_t win = 0, mac = 0, lin = 0;
    for (const auto& [dev, dp] : pt.perDevice) {
        win += dp.windows; mac += dp.mac; lin += dp.lin;
    }
    auto clamp32 = [](uint64_t v) -> uint32_t {
        return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)v;
    };
    if (allowShrink) {
        // Migration repair: the bucket sum is now authoritative and may be lower
        // than before (a double-count was removed).
        pt.playtimeWindows = clamp32(win);
        pt.playtimeMac     = clamp32(mac);
        pt.playtimeLinux   = clamp32(lin);
        pt.minutesForever  = clamp32(win + mac + lin);
        if (pt.daysTracked)
            pt.minutesLastTwoWeeks = (std::min)(recentDays, pt.minutesForever);
        return;
    }
    // Floor at prior value -- playtime only goes up.
    pt.playtimeWindows = (std::max)(pt.playtimeWindows, clamp32(win));
    pt.playtimeMac     = (std::max)(pt.playtimeMac,     clamp32(mac));
    pt.playtimeLinux   = (std::max)(pt.playtimeLinux,   clamp32(lin));
    pt.minutesForever  = (std::max)(pt.minutesForever,  clamp32(win + mac + lin));

    // When we have authoritative per-device buckets (already clamped above), the
    // derived totals can never exceed their sum. This defeats a corrupt derived
    // field that was parsed in from a bad blob and would otherwise survive the
    // monotonic floor forever (the old feedback-loop failure mode).
    if (!pt.perDevice.empty()) {
        pt.playtimeWindows = (std::min)(pt.playtimeWindows, clamp32(win));
        pt.playtimeMac     = (std::min)(pt.playtimeMac,     clamp32(mac));
        pt.playtimeLinux   = (std::min)(pt.playtimeLinux,   clamp32(lin));
        pt.minutesForever  = (std::min)(pt.minutesForever,  clamp32(win + mac + lin));
    }

    // Authoritative once day buckets exist: assigned, not max-merged, so the
    // window can decay back to zero when nothing was played for two weeks.
    if (pt.daysTracked)
        pt.minutesLastTwoWeeks = (std::min)(recentDays, pt.minutesForever);
}

// Accrue minutes onto THIS device's own per-device sub-total for this platform.
static void AccrueLocalPlaytime(PlaytimeData& pt, uint32_t minutes) {
    DevicePlaytime& mine = pt.perDevice[ThisDeviceId()];
#ifdef _WIN32
    mine.windows += minutes;
#elif defined(__APPLE__)
    mine.mac += minutes;
#else
    mine.lin += minutes;
#endif
    // Same minutes, bucketed by today, so the two-week window can be derived and
    // aged out later. Attributed to the day the session ended; a session spanning
    // midnight lands wholly on the later day, which the window tolerates.
    if (minutes > 0) {
        uint32_t today = LocalDayIndex(NowUnix());
        uint64_t sum = (uint64_t)mine.days[today] + minutes;
        mine.days[today] = sum > kMaxPlausiblePlaytimeMinutes
            ? kMaxPlausiblePlaytimeMinutes : (uint32_t)sum;
        pt.daysTracked = true;
    }
    RecomputePlaytimeTotals(pt);
}

static bool IsLegacyDeviceKey(const std::string& key) {
    return key.rfind("__legacy_", 0) == 0;
}

// Recomputed each launch from localconfig; never max-merge from external sources.
static bool IsReconcileOwnedKey(const std::string& key) {
    return key == "__migrated_localconfig";
}

static bool IsSyntheticKey(const std::string& key) {
    return IsLegacyDeviceKey(key) || IsReconcileOwnedKey(key);
}

// Union-merge playtime (max per device+platform). Legacy-only blobs are discounted
// by real-device totals; reconcile-owned buckets are never adopted from src.
static void MergePlaytime(PlaytimeData& dst, const PlaytimeData& src) {
    bool srcHasRealKeys = false;
    for (const auto& [dev, sdp] : src.perDevice) {
        if (!IsSyntheticKey(dev)) { srcHasRealKeys = true; break; }
    }
    bool srcLegacyOnly = !src.perDevice.empty() && !srcHasRealKeys;

    // Union real device keys first (so the discount below sees all of them).
    for (const auto& [dev, sdp] : src.perDevice) {
        if (IsSyntheticKey(dev)) continue;
        DevicePlaytime& ddp = dst.perDevice[dev];
        ddp.windows = (std::max)(ddp.windows, sdp.windows);
        ddp.mac     = (std::max)(ddp.mac,     sdp.mac);
        ddp.lin     = (std::max)(ddp.lin,     sdp.lin);
        // Union the day buckets, max per day. Days are namespaced by device key,
        // so two devices never contend; max makes a same-device replay idempotent
        // under the last-writer-wins blob.
        for (const auto& [day, mins] : sdp.days)
            ddp.days[day] = (std::max)(ddp.days[day], mins);
    }

    // Per-platform sums of already-attributed minutes, for the legacy discount.
    // Includes both real device keys AND the __migrated_localconfig bucket: a
    // legacy blob's raw platform total is a SUBSET of the localconfig migration
    // for the same device, so failing to discount against the migrated bucket
    // double-counts (e.g. 51033 migrated + 17011 legacy = 68044 phantom minutes).
    uint64_t realWin = 0, realMac = 0, realLin = 0;
    if (srcLegacyOnly) {
        for (const auto& [dev, ddp] : dst.perDevice) {
            if (IsLegacyDeviceKey(dev)) continue;   // don't discount legacy vs legacy
            realWin += ddp.windows; realMac += ddp.mac; realLin += ddp.lin;
        }
    }
    auto discounted = [](uint32_t legacyVal, uint64_t realSum) -> uint32_t {
        return legacyVal > realSum ? (uint32_t)(legacyVal - realSum) : 0u;
    };

    for (const auto& [dev, sdp] : src.perDevice) {
        if (IsReconcileOwnedKey(dev)) continue;   // never adopt from external source
        if (!IsLegacyDeviceKey(dev)) continue;
        DevicePlaytime eff = sdp;
        if (srcLegacyOnly) {
            eff.windows = discounted(sdp.windows, realWin);
            eff.mac     = discounted(sdp.mac,     realMac);
            eff.lin     = discounted(sdp.lin,     realLin);
        }
        DevicePlaytime& ddp = dst.perDevice[dev];
        ddp.windows = (std::max)(ddp.windows, eff.windows);
        ddp.mac     = (std::max)(ddp.mac,     eff.mac);
        ddp.lin     = (std::max)(ddp.lin,     eff.lin);
    }

    // Legacy floor only while neither side has day buckets; once one does,
    // RecomputePlaytimeTotals derives the value and a max here would pin it high
    // forever (the old value could never age out).
    dst.daysTracked = dst.daysTracked || src.daysTracked;
    if (!dst.daysTracked)
        dst.minutesLastTwoWeeks = (std::max)(dst.minutesLastTwoWeeks, src.minutesLastTwoWeeks);
    dst.lastPlayedTime = (std::max)(dst.lastPlayedTime, src.lastPlayedTime);
    RecomputePlaytimeTotals(dst);
}

// Union-merge achievements (monotonic unlocks). Returns true if dst changed.
static bool MergeAchievements(std::vector<AchievementBlock>& dst,
                              const std::vector<AchievementBlock>& src) {
    bool changed = false;
    for (const auto& s : src) {
        AchievementBlock* d = nullptr;
        for (auto& a : dst) { if (a.statId == s.statId) { d = &a; break; } }
        if (!d) {
            dst.push_back(s);
            changed = true;
            continue;
        }
        if ((d->bits | s.bits) != d->bits) { d->bits |= s.bits; changed = true; }
        for (int bit = 0; bit < 32; ++bit) {
            if (d->unlockTimes[bit] == 0 && s.unlockTimes[bit] != 0) {
                d->unlockTimes[bit] = s.unlockTimes[bit];
                changed = true;
            }
            if (d->names[bit].empty() && !s.names[bit].empty())
                d->names[bit] = s.names[bit];
        }
    }
    return changed;
}

// Count individual unlocked achievement bits across all blocks. For diagnostics:
// "9 vs 8" cloud/native mismatches are about unlocked bits, not block count.
static size_t CountUnlockedAchievements(const std::vector<AchievementBlock>& a) {
    size_t n = 0;
    for (const auto& blk : a)
        for (int bit = 0; bit < 32; ++bit)
            if (blk.unlockTimes[bit] != 0) ++n;
    return n;
}

// OR each achievement block's `bits` into the matching stat value (MergeAchievements
// updates bits but not stats[].value). Only `a.bits`, so revoked unlocks stay cleared.
static bool ReconcileAchievementBits(std::vector<StatEntry>& stats,
                                     std::vector<AchievementBlock>& achievements) {
    bool changed = false;
    for (auto& a : achievements) {
        // Promote unlock times → bits only when the bit is already set (not orphaned).
        // But DO promote bits → stat_val unconditionally (the actual bug fix).
        for (auto& s : stats) {
            if (s.statId == a.statId) {
                if ((s.value | a.bits) != s.value) { s.value |= a.bits; changed = true; }
                break;
            }
        }
    }
    return changed;
}

// Resolve the effective merge method for two entries (prefer the one that has a
// non-default method; if both are set they should agree since they come from the
// same schema -- pick the more protective one).
static StatMerge EffectiveMerge(StatMerge a, StatMerge b) {
    if (a != StatMerge::Overwrite) return a;
    return b;
}

// Apply schema-aware merge for a single stat value. Returns the merged value.
static uint32_t MergedValue(uint32_t dst, uint32_t src, StatMerge method) {
    switch (method) {
        case StatMerge::BitwiseOr:
            return dst | src;
        case StatMerge::MaxInt: {
            int32_t d, s;
            std::memcpy(&d, &dst, 4);
            std::memcpy(&s, &src, 4);
            return (s > d) ? src : dst;
        }
        case StatMerge::MaxFloat: {
            float df, sf;
            std::memcpy(&df, &dst, 4);
            std::memcpy(&sf, &src, 4);
            return (sf > df) ? src : dst;
        }
        default: // Overwrite: source wins
            return src;
    }
}

// Merge src into dst per-stat: Overwrite for authoritative native reimport, OR/MAX
// for cloud merge (regression-safe). Returns true if dst changed.
static bool MergeStatValues(std::vector<StatEntry>& dst,
                            const std::vector<StatEntry>& src) {
    bool changed = false;
    for (const auto& s : src) {
        bool found = false;
        for (auto& d : dst) {
            if (d.statId == s.statId) {
                StatMerge method = EffectiveMerge(d.merge, s.merge);
                // Adopt the merge method from src if dst didn't have one.
                if (d.merge == StatMerge::Overwrite && s.merge != StatMerge::Overwrite)
                    d.merge = s.merge;
                uint32_t merged = MergedValue(d.value, s.value, method);
                if (d.value != merged) { d.value = merged; changed = true; }
                found = true;
                break;
            }
        }
        if (!found) { dst.push_back(s); changed = true; }
    }
    return changed;
}

// Fold `incoming` onto `base` (same app) with the in-store monotonic rules:
// union playtime, union achievements, stat-value merge. Pure function.
std::string MergeAppStatsJson(const std::string& base, const std::string& incoming) {
    AppStats baseStats, incomingStats;
    bool haveBase = !base.empty() && ParseAppStatsJson(base, baseStats);
    bool haveIncoming = !incoming.empty() && ParseAppStatsJson(incoming, incomingStats);

    // Degenerate cases: if only one side parses, it is the answer. If neither
    // parses, prefer the caller's own outgoing copy.
    if (!haveBase && !haveIncoming) return incoming;
    if (!haveBase) return incoming;
    if (!haveIncoming) return base;

    // Union/max both sides; order-independent for monotonic fields.
    MergePlaytime(baseStats.playtime, incomingStats.playtime);
    MergeAchievements(baseStats.achievements, incomingStats.achievements);
    MergeStatValues(baseStats.stats, incomingStats.stats);
    ReconcileAchievementBits(baseStats.stats, baseStats.achievements);
    // Recompute crc over the merged result, not either side's stale token.
    baseStats.crcStats = ComputeCrcLocked(baseStats);
    return BuildAppStatsJson(baseStats);
}

// No network; safe under g_mutex. Returns true if local data existed.
static bool LoadAppStatsLocalOnly(uint32_t appId, AppStats& out) {
    if (g_diskAccountId == 0) return false;   // no account yet; skip disk I/O
    std::string path = StatsPath(appId);
    bool haveLocal = false;

    std::ifstream f(path);
    if (f.good()) {
        std::string local((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
        f.close();
        if (!local.empty() && ParseAppStatsJson(local, out))
            haveLocal = true;
    }
    if (haveLocal) {
        std::string schemaPath = SchemaPath(appId);
        std::ifstream sf(schemaPath, std::ios::binary);
        if (sf.good()) {
            out.schema.assign(std::istreambuf_iterator<char>(sf),
                              std::istreambuf_iterator<char>());
        }
    }
    return haveLocal;
}

// Merge cached cloud blob for one app. Caller holds g_mutex.
static bool MergeCloudBlobLocked(uint32_t appId, AppStats& out, bool haveLocal) {
    if (g_resetApps.count(appId)) return false;
    std::string cloud = CloudJsonForAppLocked(appId);
    if (cloud.empty()) return false;
    AppStats cloudStats;
    if (!ParseAppStatsJson(cloud, cloudStats)) return false;
    size_t localHad = CountUnlockedAchievements(out.achievements);
    size_t cloudHad = CountUnlockedAchievements(cloudStats.achievements);
    if (!haveLocal) {
        out = std::move(cloudStats);
    } else {
        MergePlaytime(out.playtime, cloudStats.playtime);
        // Union-merge achievements (unlocks are monotonic -- never let a local copy
        // hide another device's unlock) and stat values, so cloud progress is
        // preserved instead of clobbered on next push.
        MergeAchievements(out.achievements, cloudStats.achievements);
        MergeStatValues(out.stats, cloudStats.stats);
        ReconcileAchievementBits(out.stats, out.achievements);
        // Schema is descriptive; adopt cloud's only when we hold none.
        if (out.schema.empty() && !cloudStats.schema.empty())
            out.schema = std::move(cloudStats.schema);
    }
    g_cloudBlobMerged.insert(appId);
    size_t haveAfter = CountUnlockedAchievements(out.achievements);
    if (haveAfter != localHad || cloudHad > localHad)
        LOG("[Stats] CloudBlob merge app=%u: local=%zu cloud=%zu -> %zu unlocked%s",
            appId, localHad, cloudHad, haveAfter,
            cloudHad > localHad ? " (cloud had more)" : "");
    return true;
}

// Disk read + cloud merge into the caller-owned `out`. Call WITHOUT g_mutex
// held: only the cloud-merge consult is brief-locked; the merged snapshot is
// persisted off-lock. `acct`/`root` are the snapshot's.
static bool LoadAppStatsImpl(uint32_t appId, AppStats& out, uint32_t acct,
                             const std::string& root) {
    if (acct == 0) return false;   // no account yet; skip disk I/O
    std::string dir = root + "/" + std::to_string(acct);
    std::string path = dir + "/" + std::to_string(appId) + ".json";
    bool haveLocal = false;

    std::ifstream f(path);
    if (f.good()) {
        std::string local((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
        f.close();
        if (!local.empty() && ParseAppStatsJson(local, out))
            haveLocal = true;
    }

    // Consult the cached account blob (pulled once by SeedApps/RefreshFromCloud).
    // No per-app network read -- the whole account blob was fetched in one shot.
    bool mergedCloud = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        mergedCloud = MergeCloudBlobLocked(appId, out, haveLocal);
    }
    if (mergedCloud) {
        haveLocal = true;
        std::lock_guard<std::mutex> wm(WriteMutexFor(appId));
        WriteAppStats(appId, out, false, /*bypassDiskMerge=*/false, acct);
    }

    if (!haveLocal) return false;

    // Load schema blob if exists (separate binary sidecar).
    std::string schemaPath = dir + "/schemas/" + std::to_string(appId) + ".bin";
    std::ifstream sf(schemaPath, std::ios::binary);
    if (sf.good()) {
        out.schema.assign(std::istreambuf_iterator<char>(sf),
                          std::istreambuf_iterator<char>());
    }
    return true;
}

bool LoadAppStats(uint32_t appId, AppStats& out) {
    uint32_t acct;
    std::string root;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        acct = g_diskAccountId;
        root = g_storageRoot;
    }
    return LoadAppStatsImpl(appId, out, acct, root);
}

// Caller holds g_mutex: the queue-out is enqueued (not written), so the fsync
// still leaves the lock on the next drain. Disk reads stay under the lock
// only on this legacy seed path; ReconcileLocalConfig/GetOrCreateLocked are
// the remaining holders.
static bool LoadAppStatsLocked(uint32_t appId, AppStats& out) {
    if (g_diskAccountId == 0) return false;
    AppStats tmp = out;
    bool haveLocal = false;
    std::string dir = g_storageRoot + "/" + std::to_string(g_diskAccountId);
    std::string path = dir + "/" + std::to_string(appId) + ".json";
    std::ifstream f(path);
    if (f.good()) {
        std::string local((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());
        f.close();
        if (!local.empty() && ParseAppStatsJson(local, tmp))
            haveLocal = true;
    }
    if (MergeCloudBlobLocked(appId, tmp, haveLocal)) {
        haveLocal = true;
        QueueWriteLocked(appId, tmp, /*pushCloud=*/false, /*bypassDiskMerge=*/false);
    }
    if (!haveLocal) return false;
    std::string schemaPath = dir + "/schemas/" + std::to_string(appId) + ".bin";
    std::ifstream sf(schemaPath, std::ios::binary);
    if (sf.good()) {
        tmp.schema.assign(std::istreambuf_iterator<char>(sf),
                          std::istreambuf_iterator<char>());
    }
    out = std::move(tmp);
    return true;
}

// Persist locally and, when pushCloud, queue a cloud upload. Reconcile writes
// locally only; the cloud is written on session end, when playtime accrues.
// Called WITHOUT g_mutex held (per-app write mutex only): file/JSON I/O must
// not stall game-facing calls. `acct` is the snapshot's account.
static bool WriteAppStats(uint32_t appId, const AppStats& stats, bool pushCloud,
                          bool bypassDiskMerge, uint32_t acct) {
    // Private archive persistence is NOT delivery to Steam. Keep migrations
    // durable even while license evidence is unavailable; capture/delivery
    // gates prevent this history from overriding an official game's stats.
    std::string root;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        root = g_storageRoot;
    }
    if (acct == 0) return false;   // no account yet; skip disk I/O
    std::string dir = root + "/" + std::to_string(acct);
    std::string path = dir + "/" + std::to_string(appId) + ".json";

    // Max-merge on-disk playtime so partial writes never regress minutes.
    // bypassDiskMerge: migration repair needs to shrink a bucket.
    AppStats merged = stats;
    if (!bypassDiskMerge) {
        std::ifstream rf(path);
        if (rf.good()) {
            std::string existing((std::istreambuf_iterator<char>(rf)),
                                 std::istreambuf_iterator<char>());
            rf.close();
            AppStats prior;
            if (!existing.empty() && ParseAppStatsJson(existing, prior))
                MergePlaytime(merged.playtime, prior.playtime);
        }
    }

    // Max-merge the cached cloud playtime so an achievement-path push carrying
    // empty playtime can't regress account-wide minutes. Skipped on bypassDiskMerge.
    if (pushCloud && !bypassDiskMerge) {
        std::string cloudJson;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_cloudBlobByApp.find(appId);
            if (it != g_cloudBlobByApp.end()) cloudJson = it->second;
        }
        if (!cloudJson.empty()) {
            AppStats cloudPrior;
            if (ParseAppStatsJson(cloudJson, cloudPrior))
                MergePlaytime(merged.playtime, cloudPrior.playtime);
        }
    }

    std::string json = BuildAppStatsJson(merged);

    bool ok = FileUtil::AtomicWriteText(path, json);
    if (!ok)
        LOG("[Stats] WriteAppStats app %u: failed to write %s", appId, path.c_str());

    if (!merged.schema.empty()) {
        std::string schemaPath = dir + "/schemas/" + std::to_string(appId) + ".bin";
        if (!FileUtil::AtomicWriteBinary(schemaPath, merged.schema.data(),
                                         merged.schema.size())) {
            LOG("[Stats] WriteAppStats app %u: failed to write schema %s",
                appId, schemaPath.c_str());
            ok = false;
        }
    }

    if (pushCloud) {
        // Flag account blob for coalesced push.
        std::lock_guard<std::mutex> lock(g_mutex);
        g_cloudBlobByApp[appId] = json;
        MarkAccountBlobDirtyLocked();
    }
    return ok;
}

// Drain this app's queued writes off g_mutex. Per-app mutex serializes two
// drains for the same app (deferred GetOrCreate write vs. a direct save), but
// lock acquisition order need not match dequeue order, so each item also
// carries an enqueue seq: an item whose seq is not newer than the last write
// for the app is skipped instead of overwriting fresher data. Within one
// batch only the newest item per (pushCloud, bypassDiskMerge) tuple is
// written; clearDirty is OR-merged across the tuple (the kept item's
// generation check still gates the actual clear). A snapshot queued for
// account N is dropped once the disk account has moved on.
static void DrainPendingWrites(uint32_t appId) {
    for (;;) {
        std::vector<PendingWrite> batch;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto qit = g_pendingWrites.find(appId);
            if (qit == g_pendingWrites.end() || qit->second.empty()) return;
            batch = std::move(qit->second);
            g_pendingWrites.erase(qit);
            std::vector<PendingWrite> kept;
            kept.reserve(batch.size());
            for (auto& item : batch) {
                if (item.accountId != g_diskAccountId) continue;   // stale snapshot
                bool merged = false;
                for (auto& k : kept) {
                    if (k.pushCloud == item.pushCloud &&
                        k.bypassDiskMerge == item.bypassDiskMerge) {
                        k.stats = std::move(item.stats);
                        k.dirtyGen = item.dirtyGen;
                        k.seq = item.seq;
                        k.clearDirty = k.clearDirty || item.clearDirty;
                        merged = true;
                        break;
                    }
                }
                if (!merged) kept.push_back(std::move(item));
            }
            batch = std::move(kept);
        }
        if (batch.empty()) continue;
        // A coalesced entry keeps its original slot but carries the newest seq,
        // so the batch can be out of enqueue order. Sort so the per-app seq
        // guard (skip items not newer than the last write) never drops a newer
        // tuple that merely appeared earlier in the queue.
        std::sort(batch.begin(), batch.end(),
                  [](const PendingWrite& a, const PendingWrite& b) { return a.seq < b.seq; });

        std::mutex& wm = WriteMutexFor(appId);
        std::lock_guard<std::mutex> wlock(wm);
        for (auto& item : batch) {
            bool fresh = false;
            {
                std::lock_guard<std::mutex> lock(g_writeMutex);
                uint64_t& last = g_lastWrittenSeq[appId];
                if (item.seq > last) {
                    last = item.seq;
                    fresh = true;
                }
            }
            if (!fresh) continue;   // a newer snapshot already landed
            bool wrote = WriteAppStats(appId, item.stats, item.pushCloud,
                                      item.bypassDiskMerge, item.accountId);

            // Only clear dirty when the write landed and no mutation landed
            // after the snapshot. A failed write stays dirty so the next
            // FlushAll retries it from the cache instead of losing it.
            if (!wrote) {
                std::lock_guard<std::mutex> lock(g_mutex);
                g_dirty[appId] = true;
            } else if (item.clearDirty && item.dirtyGen != 0) {
                std::lock_guard<std::mutex> lock(g_mutex);
                uint64_t cur = 0;
                auto git = g_dirtyGeneration.find(appId);
                if (git != g_dirtyGeneration.end()) cur = git->second;
                if (cur == item.dirtyGen) g_dirty[appId] = false;
            }
        }
    }
}

// Push account blob if dirty. Serialized, detached worker (curl blocks).
// Dirty is cleared only after the provider confirms the upload, and only when
// no newer mutation landed while the snapshot was in flight.
static void PushAccountBlobIfDirty() {
    CloudPushAllFn push;
    std::unordered_map<uint32_t, std::string> snapshot;
    uint32_t snapshotAccountId;
    uint64_t snapshotGeneration;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_accountBlobDirty || !g_cloudPushAll) return;
        if (g_accountBlobPushInFlight) return;
        if (!g_accountIdProvider) return;
        snapshotAccountId = g_accountIdProvider();
        if (snapshotAccountId == 0) return;
        push = g_cloudPushAll;
        snapshot = g_cloudBlobByApp;     // copy under lock
        snapshotGeneration = g_accountBlobGeneration;
        g_accountBlobPushInFlight = true;
    }
    try {
        std::thread([push = std::move(push), snapshot = std::move(snapshot),
                     snapshotAccountId, snapshotGeneration]() {
            CR_SetCrashContext("BgStatsPush", "", snapshotAccountId);
            bool pushed = false;
            {
                std::lock_guard<std::mutex> pushLock(g_pushInFlightMutex);
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    uint32_t currentAcct = g_accountIdProvider ? g_accountIdProvider() : 0;
                    if (currentAcct != snapshotAccountId) {
                        LOG("[Stats] PushAccountBlob ABORTED: account switched %u -> %u between snapshot and push",
                            snapshotAccountId, currentAcct);
                        g_accountBlobPushInFlight = false;
                        return;
                    }
                }
                try {
                    pushed = push(snapshot);
                } catch (...) {
                    LOG("[Stats] PushAccountBlob: provider threw for account %u",
                        snapshotAccountId);
                    pushed = false;
                }
            }

            bool retry = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (pushed) {
                    if (snapshotGeneration == g_accountBlobGeneration)
                        g_accountBlobDirty = false;
                    else
                        retry = true;   // a newer mutation landed while uploading
                }
                g_accountBlobPushInFlight = false;
            }
            if (!pushed) {
                LOG("[Stats] PushAccountBlob: upload failed for account %u; keeping dirty for retry",
                    snapshotAccountId);
            }
            if (retry) PushAccountBlobIfDirty();
        }).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_accountBlobPushInFlight = false;
        LOG("[Stats] PushAccountBlob: failed to spawn push worker");
    }
}

void SaveAppStats(uint32_t appId, const AppStats& stats) {
    AppStats copy = stats;   // caller-owned snapshot; copied before locking
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        QueueWriteLocked(appId, std::move(copy), /*pushCloud=*/true,
                         /*bypassDiskMerge=*/false);
    }
    DrainPendingWrites(appId);
}

// Import native stats if absent. Retries until accountId is ready. Caller holds mutex.
static void EnsureNativeImportLocked(uint32_t appId, AppStats& stats) {
    // Also retry if we have data but no schema (required to serve achievements).
    if (!stats.stats.empty() && !stats.schema.empty()) return;
    // Retry if schema is still missing (may have been written after first try).
    if (g_importAttempted.count(appId) && !stats.schema.empty()) return;
    if (!g_accountIdProvider || g_accountIdProvider() == 0) {
        // accountId not ready yet (not logged in) -- don't mark attempted; retry later.
        return;
    }

    AppStats native;
    native.playtime = stats.playtime; // preserve any playtime already loaded
    bool imported = ImportNativeStats(appId, native);
    g_importAttempted[appId] = true; // accountId was valid; this is a definitive attempt
    if (imported) {
        // Adopt the schema even on a schema-only import (no native stats blob).
        bool schemaAdopted = false;
        if (!native.schema.empty()) {
            stats.schema = std::move(native.schema);
            schemaAdopted = true;
        }
        // Merge (not overwrite) -- cloud may hold more unlocks than native.
        size_t haveBefore = CountUnlockedAchievements(stats.achievements);
        bool merged = false;
        if (!native.achievements.empty())
            merged |= MergeAchievements(stats.achievements, native.achievements);
        if (!native.stats.empty())
            merged |= MergeStatValues(stats.stats, native.stats);
        merged |= ReconcileAchievementBits(stats.stats, stats.achievements);
        size_t haveAfter = CountUnlockedAchievements(stats.achievements);
        // If cloud (haveBefore) held more than native, the merge must keep the
        // superset -- haveAfter dropping below haveBefore means an unlock was lost.
        if (haveAfter < haveBefore)
            LOG("[Stats] NativeImport merge app=%u: unlock regressed (%zu -> %zu)",
                appId, haveBefore, haveAfter);
        if (merged || schemaAdopted) {
            stats.crcStats = ComputeCrcLocked(stats);
            g_dirty[appId] = true;
    BumpGenerationLocked(appId);
            QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
        }
    }
}

// Re-import native blob, merging new unlocks. Caller holds mutex.
static bool ReimportNativeStatsLocked(uint32_t appId, AppStats& stats,
                                      uint32_t nativeAppId = 0) {
    if (!g_accountIdProvider || g_accountIdProvider() == 0) return false;

    AppStats native;
    if (!ImportNativeStats(appId, native, nativeAppId)) return false;

    bool changed = MergeStatValues(stats.stats, native.stats);
    if (MergeAchievements(stats.achievements, native.achievements)) changed = true;
    if (ReconcileAchievementBits(stats.stats, stats.achievements)) changed = true;
    if (stats.schema.empty() && !native.schema.empty()) {
        stats.schema = std::move(native.schema);
        changed = true;
    }
    if (changed) stats.crcStats = ComputeCrcLocked(stats);
    return changed;
}

void CaptureNativeUnlocks(uint32_t appId) {
    CaptureNativeUnlocksFrom(appId, appId);
}

void CaptureNativeUnlocksFrom(uint32_t appId, uint32_t nativeAppId) {
    if (!IsEligible(appId)) return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        AppStats& stats = GetOrCreateLocked(appId);
        size_t beforeCount = CountUnlockedAchievements(stats.achievements);
        if (ReimportNativeStatsLocked(appId, stats, nativeAppId)) {
            size_t afterCount = CountUnlockedAchievements(stats.achievements);
            g_dirty[appId] = true;
            BumpGenerationLocked(appId);
            QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false,
                             /*clearDirty=*/true);
            changed = true;
            LOG("[Stats] Captured native unlocks for app %u from native app %u "
                "(crc=%u) %zu->%zu unlocked",
                appId, nativeAppId, stats.crcStats, beforeCount, afterCount);
        }
    }
    if (!changed) return;
    DrainPendingWrites(appId);   // fsync off-lock
    // A genuine unlock just landed -- push the account blob now (off-lock).
    PushAccountBlobIfDirty();
}

// Caller MUST hold g_mutex.
static AppStats& GetOrCreateLocked(uint32_t appId) {
    auto it = g_cache.find(appId);
    if (it != g_cache.end()) {
        // A hollow entry created pre-login: now that the account is known, load
        // the real on-disk stats into it before anything reads/merges it.
        if (g_diskLoadPending.count(appId) && g_diskAccountId != 0) {
            if (LoadAppStatsLocked(appId, it->second))
                g_diskLoadPending.erase(appId);
        }
        // Late-merge cloud blob if not yet absorbed this fetch cycle.
        if (!g_cloudBlobMerged.count(appId)) {
            uint32_t crcBefore = it->second.crcStats;
            if (MergeCloudBlobLocked(appId, it->second, /*haveLocal=*/true)) {
                it->second.crcStats = ComputeCrcLocked(it->second);
                QueueWriteLocked(appId, it->second, /*pushCloud=*/false,
                                 /*bypassDiskMerge=*/false);
                if (it->second.crcStats != crcBefore)
                    LOG("[Stats] Late-merged app %u from cloud blob (%zu ach block(s), schema=%zu)",
                        appId, it->second.achievements.size(), it->second.schema.size());
            }
        }
        // Ensure native stats are imported on first actual stats access (and on
        // later retries once accountId is ready).
        EnsureNativeImportLocked(appId, it->second);
        return it->second;
    }

    AppStats& stats = g_cache[appId];
    bool loaded = LoadAppStatsLocked(appId, stats);
    if (!loaded) {
        stats.crcStats = 0;
        stats.playtime = {};
        // Mark entries created before the account was resolved (disk load could
        // not run) as not-yet-loaded, so a later access -- and reconcile -- knows
        // to reload from disk instead of trusting this hollow struct.
        if (g_diskAccountId == 0)
            g_diskLoadPending.insert(appId);
    } else {
        g_diskLoadPending.erase(appId);
    }
    EnsureNativeImportLocked(appId, stats);
    return stats;
}

AppStats& GetOrCreate(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return GetOrCreateLocked(appId);
}

// Thread-safe copy under the lock for read handlers. The seed's queued
// writes drain after the copy, off-lock.
AppStats Snapshot(uint32_t appId) {
    AppStats out;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        out = GetOrCreateLocked(appId);
    }
    DrainPendingWrites(appId);
    return out;
}

// Clears stats/achievements only (playtime/schema survive).
void ResetStats(uint32_t appId) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        AppStats& stats = GetOrCreateLocked(appId);
        stats.stats.clear();
        stats.achievements.clear();
        stats.crcStats = 0;
        g_dirty[appId] = true;
    BumpGenerationLocked(appId);
        g_resetApps.insert(appId);
        QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false,
                         /*clearDirty=*/true);
    }
    DrainPendingWrites(appId);   // fsync off-lock
}

// Migrate legacy per-app blobs into the consolidated account blob.
static void MigrateLegacyBlobs(const std::vector<uint32_t>& appIds) {
    CloudPullLegacyFn pullLegacy;
    std::vector<uint32_t> missing;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_cloudPullLegacy) return;
        pullLegacy = g_cloudPullLegacy;
        for (uint32_t appId : appIds) {
            if (appId == 0) continue;
            if (g_cloudBlobByApp.find(appId) == g_cloudBlobByApp.end())
                missing.push_back(appId);
        }
    }
    if (missing.empty()) return;
    // Per-app done/tries markers, same ladder as the legacy playtime pass:
    // the per-app format is frozen, so an absent blob will never appear --
    // without markers every boot pays a serial cloud GET per missing app.
    // A root List was tried and measured at ~95s on Drive (recursive walk);
    // markers bound the cost to kMaxTries boots instead. Marker contents:
    // "done" = recovered or exhausted; a number = empty pulls so far.
    // Per-account markers: the blobs they gate live under stats/<accountId>/,
    // so a global "done" would silently skip another account's legacy data.
    std::string acctDir = AccountStatsDir();
    if (acctDir.empty()) {
        LOG("[Stats] legacy blob migration skipped: no account yet");
        return;
    }
    fs::path markerDir = FileUtil::Utf8ToPath(acctDir) / ".legacy_blobs_v1";
    std::error_code ec;
    fs::create_directories(markerDir, ec);
    if (ec) {
        LOG("[Stats] legacy blob marker dir unavailable (%s); skipping migration",
            ec.message().c_str());
        return;
    }
    static const int kMaxTries = 8;
    for (uint32_t appId : missing) {
        fs::path mk = markerDir / std::to_string(appId);
        int tries = 0;
        {
            std::ifstream mf(mk);
            if (mf.good()) {
                std::string s((std::istreambuf_iterator<char>(mf)),
                              std::istreambuf_iterator<char>());
                if (s == "done") continue;          // recovered or exhausted
                try { tries = std::stoi(s); } catch (...) {}
            }
        }
        std::string legacy = pullLegacy(appId);   // network, off-lock
        AppStats parsed;
        if (legacy.empty() || !ParseAppStatsJson(legacy, parsed)) {
            if (++tries >= kMaxTries)
                std::ofstream(mk.string(), std::ios::trunc) << "done";  // give up
            else
                std::ofstream(mk.string(), std::ios::trunc) << tries;   // retry next seed
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            // Re-check: another path may have populated it while we were off-lock.
            if (g_cloudBlobByApp.find(appId) == g_cloudBlobByApp.end()) {
                g_cloudBlobByApp[appId] = legacy;
                MarkAccountBlobDirtyLocked();
                LOG("[Stats] Migrated legacy per-app blob for app %u (forever=%u)",
                    appId, parsed.playtime.minutesForever);
            }
        }
        std::ofstream(mk.string(), std::ios::trunc) << "done";          // recovered
    }
}

// Parse the first-format playtime JSON ({"LastPlayed","Playtime","Playtime2wks"}).
static bool ParseLegacyPlaytimeBin(const std::string& content, uint32_t& mins,
                                   uint32_t& lastPlayed, uint32_t& twoWks) {
    Json::Value root = Json::Parse(content);
    if (root.type != Json::Type::Object) return false;
    mins = lastPlayed = twoWks = 0;
    try { mins       = (uint32_t)std::stoul(root["Playtime"].str()); } catch (...) {}
    try { lastPlayed = (uint32_t)std::stoul(root["LastPlayed"].str()); } catch (...) {}
    try { twoWks     = (uint32_t)std::stoul(root["Playtime2wks"].str()); } catch (...) {}
    return true;
}

// Fold legacy playtime (shortfall above existing buckets). No g_mutex.
static void ApplyLegacyPlaytime(uint32_t appId, uint32_t mins,
                                uint32_t lastPlayed, uint32_t twoWks) {
    static const std::string kMigratedBucket = "__migrated_localconfig";
    if (mins == 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    AppStats& stats = GetOrCreateLocked(appId);

    // Total already represented by every bucket OTHER than the migrated one.
    // Includes other platforms' fields from the migrated bucket to prevent double-counting.
    uint64_t otherTotal = 0;
    for (const auto& [dev, dp] : stats.playtime.perDevice) {
        if (dev == kMigratedBucket) {
#ifdef _WIN32
            otherTotal += (uint64_t)dp.mac + dp.lin;
#elif defined(__APPLE__)
            otherTotal += (uint64_t)dp.windows + dp.lin;
#else
            otherTotal += (uint64_t)dp.windows + dp.mac;
#endif
        } else {
            otherTotal += (uint64_t)dp.windows + dp.mac + dp.lin;
        }
    }
    // Only the part of the .bin total not already covered elsewhere.
    uint32_t shortfall = (mins > otherTotal) ? (uint32_t)(mins - otherTotal) : 0u;

    DevicePlaytime& mig = stats.playtime.perDevice[kMigratedBucket];
    // Set the bucket to the shortfall (recomputed each run, not a running max) so the
    // v2 repair can shrink a previously double-counted bucket (402 -> 0).
#ifdef _WIN32
    mig.windows = shortfall;
#elif defined(__APPLE__)
    mig.mac = shortfall;
#else
    mig.lin = shortfall;
#endif
    stats.playtime.minutesLastTwoWeeks =
        (std::max)(stats.playtime.minutesLastTwoWeeks, twoWks);
    if (lastPlayed > stats.playtime.lastPlayedTime)
        stats.playtime.lastPlayedTime = lastPlayed;
    RecomputePlaytimeTotals(stats.playtime, /*allowShrink=*/true);
    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    // bypassDiskMerge: this write must be allowed to shrink __migrated_localconfig.
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/true);
    LOG("[Stats] Migrated legacy playtime app %u: .bin=%u, other=%llu -> +%u (forever now %u)",
        appId, mins, (unsigned long long)otherTotal, shortfall, stats.playtime.minutesForever);
    // lock_guard releases on exit; drain happens in FlushAll/EndSession.
}

// Migrate 2.2.x Playtime/*.bin format. Done-marker prevents reruns.
static void MigrateLegacyPlaytimeBins(const std::vector<uint32_t>& appIds) {
    std::error_code ec;

    // Pass 1: per-account marker for the local scan. Pass 2: per-app cloud
    // markers, also per-account (the .bin data is account-scoped).
    std::string acctDir = AccountStatsDir();
    if (acctDir.empty()) {
        LOG("[Stats] legacy playtime migration skipped: no account yet");
        return;
    }
    fs::path donePath = FileUtil::Utf8ToPath(acctDir) / ".legacy_playtime_migrated_v2";
    fs::path cloudMarkerDir = FileUtil::Utf8ToPath(acctDir) / ".legacy_pt_cloud_v2";
    bool pass1Done = fs::exists(donePath, ec);

    // Pass 1: local .bin files (fast, no network). Only process the CURRENT
    // account's directory to avoid cross-account contamination.
    if (!pass1Done && !g_cloudRoot.empty()) {
        uint32_t currentAcct = g_accountIdProvider ? g_accountIdProvider() : 0;
        if (currentAcct != 0) {
            fs::path ptDir = FileUtil::Utf8ToPath(g_cloudRoot) / "storage"
                / std::to_string(currentAcct) / "0" / "Playtime";
            if (fs::exists(ptDir, ec)) {
                for (auto& entry : fs::directory_iterator(ptDir, ec)) {
                    if (!entry.is_regular_file()) continue;
                    const std::string fn = entry.path().filename().string();
                    bool isBin = entry.path().extension() == ".bin";
                    bool isV1  = fn.size() > 13 &&
                                 fn.compare(fn.size() - 13, 13, ".bin.migrated") == 0;
                    if (!isBin && !isV1) continue;
                    std::string num = fn.substr(0, fn.find('.'));
                    uint32_t appId = 0;
                    try { appId = (uint32_t)std::stoul(num); } catch (...) {}
                    if (appId == 0) continue;
                    std::ifstream f(entry.path());
                    if (!f.good()) continue;
                    std::string content((std::istreambuf_iterator<char>(f)),
                                        std::istreambuf_iterator<char>());
                    f.close();
                    uint32_t mins, lastPlayed, twoWks;
                    if (ParseLegacyPlaytimeBin(content, mins, lastPlayed, twoWks))
                        ApplyLegacyPlaytime(appId, mins, lastPlayed, twoWks);
                    std::error_code renEc;
                    fs::path v2 = ptDir / (num + ".bin.migrated.v2");
                    fs::rename(entry.path(), v2, renEc);
                }
            }
        }
    }

    // Mark pass 1 done so the whole-disk scan never repeats.
    if (!pass1Done)
        std::ofstream(donePath.string(), std::ios::trunc) << "1";

    // Pass 2: cloud copies (the .bin may exist only in the cloud). Per-app guarded:
    // skip apps already recovered, retry the rest. Max-merge prefers higher local/cloud.
    CloudPullLegacyPlaytimeFn pullPt;
    CloudListLegacyPlaytimeFn listPt;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        pullPt = g_cloudPullLegacyPlaytime;
        listPt = g_cloudListLegacyPlaytime;
    }
    if (!pullPt) return;
    ec.clear();   // ec was threaded through pass-1 fs calls; only trust it fresh
    fs::create_directories(cloudMarkerDir, ec);
    if (ec) {
        // Can't persist per-app counters -> a sync network pull would run every
        // launch with no way to give up. Bail rather than spin.
        LOG("[Stats] legacy pt cloud marker dir unavailable (%s); skipping cloud pass",
            ec.message().c_str());
        return;
    }
    // Marker contents: "done" once recovered/given up; a number = empty-pull attempts
    // so far (retry next launch). After kMaxTries empties we stop -- the format is
    // frozen, so a missing bin won't appear.
    static const int kMaxTries = 8;
    // Pending retries first: apps already recovered/exhausted skip all I/O.
    std::unordered_map<uint32_t, int> pending;
    for (uint32_t appId : appIds) {
        if (appId == 0) continue;
        std::ifstream mf(cloudMarkerDir / std::to_string(appId));
        if (!mf.good()) { pending[appId] = 0; continue; }
        std::string s((std::istreambuf_iterator<char>(mf)),
                      std::istreambuf_iterator<char>());
        if (s == "done") continue;                  // recovered or exhausted
        int tries = 0;
        try { tries = std::stoi(s); } catch (...) {}
        pending[appId] = tries;
    }
    // One listing marks every known-absent app without a per-app cloud GET;
    // absent still burns a try below, exactly like an empty pull.
    std::unordered_set<uint32_t> listedPt;
    bool haveList = false;
    if (listPt && !pending.empty()) {
        for (uint32_t listedApp : listPt()) listedPt.insert(listedApp);
        haveList = true;
    }
    for (auto& [appId, tries] : pending) {
        fs::path mk = cloudMarkerDir / std::to_string(appId);
        std::string json;
        if (!haveList || listedPt.count(appId))
            json = pullPt(appId);          // network, off-lock
        if (json.empty()) {
            if (++tries >= kMaxTries)
                std::ofstream(mk.string(), std::ios::trunc) << "done";  // give up
            else
                std::ofstream(mk.string(), std::ios::trunc) << tries;   // retry later
            continue;
        }
        uint32_t mins, lastPlayed, twoWks;
        if (ParseLegacyPlaytimeBin(json, mins, lastPlayed, twoWks))
            ApplyLegacyPlaytime(appId, mins, lastPlayed, twoWks);
        std::ofstream(mk.string(), std::ios::trunc) << "done";          // recovered
        LOG("[Stats] Cloud legacy playtime recovered app %u (%u min)", appId, mins);
    }
}

void SeedApps(const std::vector<uint32_t>& appIds) {
    auto seedT = std::chrono::steady_clock::now();
    auto seedMark = [&](const char* phase) {
        auto now = std::chrono::steady_clock::now();
        LOG("[Stats] SeedApps %s: %lld ms", phase,
            (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now - seedT).count());
        seedT = now;
    };
    seedMark("enter");
    // Wait for g_diskAccountId so disk I/O is account-scoped (bg thread, safe to block).
    if (g_diskAccountId == 0) {
        uint32_t acct = 0;
        for (int i = 0; i < 60; ++i) {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_accountIdProvider) acct = g_accountIdProvider();
            }
            if (acct != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (acct == 0) {
            LOG("[Stats] SeedApps: no accountId after 30 s, aborting");
            g_seedDone.store(true, std::memory_order_release);
            g_seedCv.notify_all();
            return;
        }
        ResetForAccountSwitch(acct);
    }
    seedMark("account ready");
    // Reconcile playtime from localconfig.vdf for the CURRENT account only.
    // Deferred from Init (where accountId is unknown) to here (post-login).
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ReconcileLocalConfig(g_steamPath);
    }    seedMark("reconcile localconfig");
    // One network read for the whole account, not one per app. GetOrCreate then
    // reads each app's entry from the cached blob (no further network).
    RefreshCloudBlobCache();
    seedMark("cloud blob pull");
    // Recover stats stranded under the old per-app cloud layout.
    std::vector<uint32_t> eligible;
    for (uint32_t appId : appIds)
        if (appId && IsEligible(appId)) eligible.push_back(appId);
    MigrateLegacyBlobs(eligible);
    seedMark("legacy blobs");
    // Recover playtime from the very first 2.2.x per-app .bin format (local+cloud).
    MigrateLegacyPlaytimeBins(eligible);
    seedMark("legacy playtime");
    for (uint32_t appId : eligible) {
        if (!IsEligible(appId)) continue;
        GetOrCreate(appId);  // merges cached cloud blob + imports native + loads local
    }
    seedMark("get-or-create+imports");
    // Write .bin files for SLSsteam's NO_CONNECTION fallback.
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (uint32_t appId : appIds) {
            if (appId == 0) continue;
            auto it = g_cache.find(appId);
            if (it != g_cache.end())
                ExportNativeStats(appId, it->second);
        }
    }
    seedMark("export native");
    // Drain every write queued during seeding (fsync off-lock, per app).
    for (uint32_t appId : appIds)
        if (appId) DrainPendingWrites(appId);
    seedMark("drain writes");
    // SeedApps also materializes imported native stats; flush the account blob
    // once so newly-seeded local stats reach the cloud.
    PushAccountBlobIfDirty();
    seedMark("push account blob");

    // Signal waiters (HandleGetUserStats blocks until seed completes).
    g_seedDone.store(true, std::memory_order_release);
    g_seedCv.notify_all();
    LOG("[Stats] SeedApps complete (%zu app(s)); waiters released", appIds.size());
}

bool WaitForSeed(uint32_t timeoutMs) {
    if (g_seedDone.load(std::memory_order_acquire)) return true;
    std::unique_lock<std::mutex> lock(g_seedMutex);
    return g_seedCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [] { return g_seedDone.load(std::memory_order_acquire); });
}

void RetryNativeImportsAfterLogin() {
    // Needs a resolved accountId; the whole point is to run AFTER login so the
    // import that the boot-time sweep skipped (accountReady=0) can succeed.
    std::string steamPath;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_accountIdProvider || g_accountIdProvider() == 0) {
            LOG("[Stats] RetryNativeImports: accountId not ready, skipping");
            return;
        }
        if (g_steamPath.empty() || !g_isNamespaceApp) {
            LOG("[Stats] RetryNativeImports: steamPath/namespace predicate unset, skipping");
            return;
        }
        steamPath = g_steamPath;
    }

    // Enumerate native schema blobs: appcache/stats/UserGameStatsSchema_<appId>.bin.
    // Each such app has a schema on disk; a namespace app among them that never
    // imported (boot sweep ran pre-login) is exactly what we want to retry.
    std::error_code ec;
    fs::path statsDir = FileUtil::Utf8ToPath(steamPath) / "appcache" / "stats";
    if (!fs::is_directory(statsDir, ec)) {
        LOG("[Stats] RetryNativeImports: %s not a directory, skipping", statsDir.string().c_str());
        return;
    }

    const std::string kPrefix = "UserGameStatsSchema_";
    int considered = 0, imported = 0;
    std::vector<uint32_t> consideredApps;
    for (const auto& entry : fs::directory_iterator(statsDir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::string fname = entry.path().filename().string();
        if (fname.rfind(kPrefix, 0) != 0) continue;
        // Strip prefix and ".bin" suffix to recover the appId.
        size_t dot = fname.rfind(".bin");
        if (dot == std::string::npos || dot <= kPrefix.size()) continue;
        std::string idStr = fname.substr(kPrefix.size(), dot - kPrefix.size());
        if (idStr.empty()) continue;
        uint32_t appId = 0;
        bool numeric = true;
        for (char c : idStr) {
            if (c < '0' || c > '9') { numeric = false; break; }
            appId = appId * 10 + (uint32_t)(c - '0');
        }
        if (!numeric || appId == 0) continue;
        if (!g_isNamespaceApp(appId) || !IsEligible(appId)) continue;
        ++considered;
        consideredApps.push_back(appId);
        // Sample emptiness before/after the import under one lock hold so only an
        // empty->populated transition counts as a genuine new import.
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto preIt = g_cache.find(appId);
            bool hadData = preIt != g_cache.end() &&
                           (!preIt->second.stats.empty() || !preIt->second.schema.empty());
            AppStats& s = GetOrCreateLocked(appId);
            bool hasData = !s.stats.empty() || !s.schema.empty();
            if (!hadData && hasData) ++imported;
        }
        DrainPendingWrites(appId);   // fsync off-lock
    }
    LOG("[Stats] RetryNativeImports: considered %d namespace app(s) with schema, %d have data",
        considered, imported);
    // Deliberately NO PushAccountBlobIfDirty() here: the sweep only flags dirty;
    // the next natural push (unlock capture / EndSession / FlushAll) uploads.
}

std::vector<uint32_t> RefreshFromCloud(const std::vector<uint32_t>& appIds) {
    std::vector<uint32_t> changed;
    // One network read for the whole account, then iterate from the cache.
    if (!RefreshCloudBlobCache()) return changed;
    for (uint32_t appId : appIds) {
        if (appId == 0 || !IsEligible(appId)) continue;

        std::unique_lock<std::mutex> lock(g_mutex);
        if (g_resetApps.count(appId)) continue;
        AppStats cloudStats;
        std::string cloud = CloudJsonForAppLocked(appId);
        if (cloud.empty() || !ParseAppStatsJson(cloud, cloudStats)) continue;
        // Hydrate from disk first -- operator[] would default-construct empty and wipe on push.
        auto cacheIt = g_cache.find(appId);
        if (cacheIt == g_cache.end()) {
            // Hydrate from DISK only -- the cloud blob is already in `cloudStats`
            // and is merged below. LoadAppStats would do a second network pull
            // while holding g_mutex, stalling game-facing store calls.
            AppStats fresh;
            LoadAppStatsLocalOnly(appId, fresh);
            cacheIt = g_cache.emplace(appId, std::move(fresh)).first;
        }
        AppStats& cur = cacheIt->second;

        PlaytimeData before = cur.playtime;
        MergePlaytime(cur.playtime, cloudStats.playtime);
        // Achievements/stats are monotonic across devices -- union-merge them too,
        // not just playtime, or a cloud unlock is dropped and the next local push
        // overwrites it on the cloud.
        bool achChanged = MergeAchievements(cur.achievements, cloudStats.achievements);
        bool statChanged = MergeStatValues(cur.stats, cloudStats.stats);
        if (ReconcileAchievementBits(cur.stats, cur.achievements)) { achChanged = true; statChanged = true; }
        bool playtimeChanged = (cur.playtime.minutesForever != before.minutesForever ||
                                cur.playtime.lastPlayedTime != before.lastPlayedTime);
        // Another device advanced this app -> persist locally and report.
        if (playtimeChanged || achChanged || statChanged) {
            // The crc is the sync token Steam echoes; recompute it when the data
            // changed or it stops matching what we serve.
            if (achChanged || statChanged)
                cur.crcStats = ComputeCrcLocked(cur);
            QueueWriteLocked(appId, cur, /*pushCloud=*/false, /*bypassDiskMerge=*/false);
            if (achChanged || statChanged)
                ExportNativeStats(appId, cur);
            changed.push_back(appId);
            LOG("[Stats] Cloud advanced app %u: forever %u -> %u (win=%u mac=%u linux=%u) ach=%d stat=%d",
                appId, before.minutesForever, cur.playtime.minutesForever,
                cur.playtime.playtimeWindows, cur.playtime.playtimeMac,
                cur.playtime.playtimeLinux, achChanged ? 1 : 0, statChanged ? 1 : 0);
        }
        lock.unlock();
        DrainPendingWrites(appId);   // fsync off-lock
    }
    return changed;
}

// Deterministic CRC over stats + achievements (opaque sync token; client echoes it verbatim).
static void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(v & 0xFF);
    buf.push_back((v >> 8) & 0xFF);
    buf.push_back((v >> 16) & 0xFF);
    buf.push_back((v >> 24) & 0xFF);
}

uint32_t ComputeCrcLocked(const AppStats& stats) {
    // Sort stat ids so insertion order can't change the token.
    std::vector<const StatEntry*> sortedStats;
    sortedStats.reserve(stats.stats.size());
    for (auto& s : stats.stats) sortedStats.push_back(&s);
    std::sort(sortedStats.begin(), sortedStats.end(),
              [](const StatEntry* a, const StatEntry* b) { return a->statId < b->statId; });

    std::vector<uint8_t> buf;
    for (auto* s : sortedStats) {
        AppendU32(buf, s->statId);
        AppendU32(buf, s->value);
    }

    // Fold achievement unlock times (sorted by statId, then bit).
    std::vector<const AchievementBlock*> sortedAch;
    sortedAch.reserve(stats.achievements.size());
    for (auto& a : stats.achievements) sortedAch.push_back(&a);
    std::sort(sortedAch.begin(), sortedAch.end(),
              [](const AchievementBlock* a, const AchievementBlock* b) { return a->statId < b->statId; });
    for (auto* a : sortedAch) {
        AppendU32(buf, a->statId);
        AppendU32(buf, a->bits);
        for (int bit = 0; bit < 32; ++bit)
            if (a->unlockTimes[bit]) { AppendU32(buf, (uint32_t)bit); AppendU32(buf, a->unlockTimes[bit]); }
    }

    return buf.empty() ? 0 : Crc32(buf.data(), buf.size());
}

uint32_t SetStat(uint32_t appId, uint32_t statId, uint32_t value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    // Seed before mutating, else a first-touch Set builds a near-empty record the
    // push would publish over cross-device data.
    AppStats& stats = GetOrCreateLocked(appId);

    bool found = false;
    for (auto& s : stats.stats) {
        if (s.statId == statId) {
            s.value = value;
            found = true;
            break;
        }
    }
    if (!found) {
        stats.stats.push_back({statId, value});
    }

    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    stats.crcStats = ComputeCrcLocked(stats);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
    return stats.crcStats;
}

uint32_t SetStats(uint32_t appId, const std::vector<StatEntry>& entries) {
    std::lock_guard<std::mutex> lock(g_mutex);
    AppStats& stats = GetOrCreateLocked(appId);   // seed before mutate+push

    for (auto& e : entries) {
        bool found = false;
        for (auto& s : stats.stats) {
            if (s.statId == e.statId) {
                s.value = e.value;
                found = true;
                break;
            }
        }
        if (!found) {
            stats.stats.push_back(e);
        }
    }

    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    stats.crcStats = ComputeCrcLocked(stats);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
    return stats.crcStats;
}

uint32_t SetAchievement(uint32_t appId, uint32_t statId, uint32_t bit, uint32_t unlockTime) {
    std::lock_guard<std::mutex> lock(g_mutex);
    AppStats& stats = GetOrCreateLocked(appId);   // seed before mutate+push

    AchievementBlock* blk = nullptr;
    for (auto& a : stats.achievements) {
        if (a.statId == statId) { blk = &a; break; }
    }
    if (!blk) {
        stats.achievements.push_back({});
        blk = &stats.achievements.back();
        blk->statId = statId;
        blk->bits = 0;
        memset(blk->unlockTimes, 0, sizeof(blk->unlockTimes));
    }

    if (bit < 32) {
        blk->bits |= (1u << bit);
        blk->unlockTimes[bit] = unlockTime;
    }

    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    stats.crcStats = ComputeCrcLocked(stats);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
    return stats.crcStats;
}

void SetSchema(uint32_t appId, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(g_mutex);
    AppStats& stats = GetOrCreateLocked(appId);   // seed before mutate+push
    stats.schema.assign(data, data + len);
    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
}

std::vector<uint8_t> GetSchema(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return GetOrCreateLocked(appId).schema;  // seed; returns by-value under lock
}

static bool EndSessionLocked(uint32_t appId);

void StartSession(uint32_t appId) {
    if (!IsEligible(appId)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    // Flush any open session first: native Steam resumes the existing per-app
    // timer rather than re-arming, so a duplicate GamesPlayed can't drop minutes.
    EndSessionLocked(appId);
    g_activeSessions[appId] = NowUnix();
    AppStats& stats = GetOrCreateLocked(appId);   // seed before mutate+push
    stats.playtime.lastPlayedTime = NowUnix();
    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false);
    LOG("[Stats] Session started for app %u", appId);
}

// Accrue + persist the in-flight session for `appId`, erasing it from
// g_activeSessions. Caller holds g_mutex. Returns false if no session was open.
// Shared by EndSession and the re-entrant-StartSession flush.
static bool EndSessionLocked(uint32_t appId) {
    if (!IsEligible(appId)) { g_activeSessions.erase(appId); return false; }
    auto it = g_activeSessions.find(appId);
    if (it == g_activeSessions.end()) return false;

    uint32_t now = NowUnix();
    uint32_t elapsed = (now > it->second) ? (now - it->second) : 0;
    // Wall-clock sanity cap: a forward clock jump (NTP correction, suspend/
    // resume) must not over-count a session. Backward jumps already clamp to 0.
    const uint32_t kMaxSessionSecs = 24u * 60 * 60;
    if (elapsed > kMaxSessionSecs) elapsed = kMaxSessionSecs;
    // Add the seconds the previous session's truncation left over and keep this
    // one's remainder for the next. Without the carry, minute conversion discards
    // up to 59 s per session -- a bias that is always downward and adds up over
    // many short sessions (five 5:59 sessions counted 25 min instead of 29).
    uint32_t total = elapsed + g_carrySeconds[appId];
    uint32_t minutes = total / 60;
    g_carrySeconds[appId] = total % 60;
    g_activeSessions.erase(it);

    // Seed first so the cloud blob's cross-device unlocks are in the record we
    // build+push (else EndSession drops another device's achievements).
    AppStats& stats = GetOrCreateLocked(appId);
    // Accrue onto THIS device's own per-device sub-total (keyed by device id), so
    // a session here can never overwrite another device's contribution -- even a
    // same-platform device's -- under the last-writer-wins cloud blob.
    // Also records the minutes in today's bucket, from which minutesLastTwoWeeks
    // is derived. Steam's own Playtime2wks (via ReconcileLocalConfig) stays 0 for
    // namespace apps -- its server never sees them -- so it cannot be the source.
    AccrueLocalPlaytime(stats.playtime, minutes);
    stats.playtime.lastPlayedTime = now;

    // Steam flushes the native blob on game close; merge any new unlocks (also
    // catches another device's). Gated on sync_achievements, not sync_playtime
    // (EndSession runs under the latter).
    if (MetadataSync::syncAchievements.load(std::memory_order_relaxed) &&
        ReimportNativeStatsLocked(appId, stats))
        LOG("[Stats] Session end: merged new native achievements/stats for app %u (crc=%u)",
            appId, stats.crcStats);

    g_dirty[appId] = true;
    BumpGenerationLocked(appId);
    QueueWriteLocked(appId, stats, /*pushCloud=*/true, /*bypassDiskMerge=*/false,
                     /*clearDirty=*/true);
    ExportNativeStats(appId, stats);
    LOG("[Stats] Session ended for app %u: +%u min (total %u)",
        appId, minutes, stats.playtime.minutesForever);
    return true;
}

void EndSession(uint32_t appId) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!EndSessionLocked(appId)) return;
    }
    DrainPendingWrites(appId);   // fsync off-lock
    // Push the account blob off-lock (the platform pushAll queues it async, so
    // this never blocks the net thread at game close).
    PushAccountBlobIfDirty();
}

PlaytimeData GetPlaytime(uint32_t appId) {
    std::lock_guard<std::mutex> lock(g_mutex);
    AppStats& stats = GetOrCreateLocked(appId);   // seed before read
    PlaytimeData pt = stats.playtime;

    auto it = g_activeSessions.find(appId);
    if (it != g_activeSessions.end()) {
        uint32_t now = NowUnix();
        uint32_t elapsed = (now > it->second) ? (now - it->second) : 0;
        // Wall-clock sanity cap, matching EndSession: a forward clock jump must not
        // over-count the in-progress session's live playtime estimate.
        const uint32_t kMaxSessionSecs = 24u * 60 * 60;
        if (elapsed > kMaxSessionSecs) elapsed = kMaxSessionSecs;
        // Include the carry, matching EndSession, so the live estimate and the
        // value finally stored agree instead of differing by a minute.
        auto carry = g_carrySeconds.find(appId);
        uint32_t minutes = (elapsed + (carry != g_carrySeconds.end() ? carry->second : 0)) / 60;
        pt.minutesForever += minutes;
        pt.minutesLastTwoWeeks += minutes;
#ifdef _WIN32
        pt.playtimeWindows += minutes;
#elif defined(__APPLE__)
        pt.playtimeMac += minutes;
#else
        pt.playtimeLinux += minutes;
#endif
    }
    return pt;
}

uint32_t GetDiskAccountId() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_diskAccountId;
}

std::vector<uint32_t> GetTrackedApps() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> out;
    out.reserve(g_cache.size());
    for (const auto& [appId, stats] : g_cache) {
        if (!IsEligible(appId)) continue;
        if (stats.playtime.minutesForever > 0 || stats.playtime.lastPlayedTime > 0)
            out.push_back(appId);
    }
    return out;
}

std::unordered_set<uint32_t> ConsumeResetApps() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return std::move(g_resetApps);
}

void FlushAll() {
    std::vector<uint32_t> drained;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        int flushed = 0;
        for (auto& [appId, dirty] : g_dirty) {
            if (dirty) {
                auto it = g_cache.find(appId);
                if (it != g_cache.end()) {
                    BumpGenerationLocked(appId);
                    QueueWriteLocked(appId, it->second, /*pushCloud=*/true,
                                     /*bypassDiskMerge=*/false, /*clearDirty=*/true);
                    drained.push_back(appId);
                }
                dirty = false;
                flushed++;
            }
        }
        if (flushed)
            LOG("[Stats] Flushed %d app(s) to disk", flushed);
    }
    for (uint32_t appId : drained) DrainPendingWrites(appId);
    // Push the account blob once for all flushed apps (outside the lock).
    PushAccountBlobIfDirty();
}

} // namespace StatsStore

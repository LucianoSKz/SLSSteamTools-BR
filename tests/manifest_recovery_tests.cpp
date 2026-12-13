// Recovery paths of manifest_store.cpp and app_state.cpp against a fake
// in-memory cloud provider. The implementations under test are the REAL ones;
// only the cloud edges (cloud_storage.cpp metadata helpers, work queue) are
// faked, faithfully mirroring their provider-call semantics.
#include "app_state.h"
#include "manifest_store.h"
#include "local_metadata_store.h"
#include "local_storage.h"
#include "cloud_metadata_paths.h"
#include "cloud_paths.h"
#include "cloud_storage.h"
#include "cloud_work_queue.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

// ---------------- fakes ----------------
namespace Log {
void Write(const char*, ...) {}
}
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}
namespace AutoCloudScan {
bool IsAppInstalled(const std::string&, uint32_t) { return false; }
} // namespace AutoCloudScan

namespace {

struct FakeProvider : ICloudProvider {
    std::unordered_map<std::string, std::vector<uint8_t>> store;
    std::unordered_map<std::string, uint64_t> mtimes;
    bool authenticated = true;
    bool downloadFails = false;
    bool listIncomplete = false;
    bool existsOverrideSet = false;
    ExistsStatus existsOverride = ExistsStatus::Missing;

    void Clear() {
        store.clear();
        mtimes.clear();
        authenticated = true;
        downloadFails = false;
        listIncomplete = false;
        existsOverrideSet = false;
    }
    const char* Name() const override { return "fake"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return authenticated; }
    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        store[path] = len ? std::vector<uint8_t>(data, data + len)
                          : std::vector<uint8_t>{};
        mtimes[path] = 0;
        return true;
    }
    bool Download(const std::string& path, std::vector<uint8_t>& out) override {
        if (downloadFails) return false;
        auto it = store.find(path);
        if (it == store.end()) return false;
        out = it->second;
        return true;
    }
    bool Remove(const std::string& path) override {
        store.erase(path);
        mtimes.erase(path);
        return true;
    }
    ExistsStatus CheckExists(const std::string& path) override {
        if (existsOverrideSet) return existsOverride;
        return store.count(path) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }
    std::vector<FileInfo> List(const std::string& prefix) override {
        std::vector<FileInfo> out;
        for (const auto& [p, data] : store) {
            if (p.compare(0, prefix.size(), prefix) != 0) continue;
            FileInfo fi;
            fi.path = p;
            fi.size = data.size();
            fi.modifiedTime = mtimes[p];
            out.push_back(std::move(fi));
        }
        return out;
    }
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& out,
                     bool* complete) override {
        if (listIncomplete) {
            if (complete) *complete = false;
            out.clear();
            return false;
        }
        out = List(prefix);
        if (complete) *complete = true;
        return true;
    }
    bool Has(const std::string& path) const { return store.count(path) != 0; }
    std::string GetStr(const std::string& path) const {
        auto it = store.find(path);
        if (it == store.end()) return "";
        return std::string(it->second.begin(), it->second.end());
    }
    void Plant(const std::string& path, const std::string& content, uint64_t mtime = 1000) {
        store[path] = std::vector<uint8_t>(content.begin(), content.end());
        mtimes[path] = mtime;
    }
};

FakeProvider g_fake;

} // namespace

namespace CloudStorage {

// Faithful re-implementation of the cloud_storage.cpp metadata helpers on top
// of the fake provider: canonical first, legacy only when canonical is
// definitively Missing.
bool DownloadCloudMetadataWithLegacyFallback(uint32_t accountId, uint32_t appId,
                                             const char* canonicalName,
                                             const char* legacyName,
                                             std::vector<uint8_t>& outData,
                                             bool* outUsedLegacy) {
    outData.clear();
    if (outUsedLegacy) *outUsedLegacy = false;
    if (!g_fake.IsAuthenticated()) return false;
    if (g_fake.Download(CloudMetadataPath(accountId, appId, canonicalName), outData))
        return true;
    if (!legacyName || !*legacyName) return false;
    if (g_fake.CheckExists(CloudMetadataPath(accountId, appId, canonicalName)) !=
        ICloudProvider::ExistsStatus::Missing)
        return false;
    if (!g_fake.Download(CloudMetadataPath(accountId, appId, legacyName), outData))
        return false;
    if (outUsedLegacy) *outUsedLegacy = true;
    return true;
}

bool UploadCloudMetadataText(uint32_t accountId, uint32_t appId,
                             const char* name, const std::string& content) {
    if (!g_fake.IsAuthenticated()) return false;
    const uint8_t* data = content.empty()
        ? nullptr
        : reinterpret_cast<const uint8_t*>(content.data());
    return g_fake.Upload(CloudMetadataPath(accountId, appId, name), data, content.size());
}

void RemoveCloudMetadataIfPresent(uint32_t accountId, uint32_t appId, const char* name) {
    if (!g_fake.IsAuthenticated()) return;
    std::string path = CloudMetadataPath(accountId, appId, name);
    if (g_fake.CheckExists(path) != ICloudProvider::ExistsStatus::Exists) return;
    g_fake.Remove(path);
}

void RemoveLegacyCloudMetadataIfCanonicalExists(uint32_t accountId, uint32_t appId,
                                                const char* canonicalName,
                                                const char* legacyName) {
    if (!g_fake.IsAuthenticated()) return;
    if (g_fake.CheckExists(CloudMetadataPath(accountId, appId, canonicalName)) ==
        ICloudProvider::ExistsStatus::Exists)
        RemoveCloudMetadataIfPresent(accountId, appId, legacyName);
}

bool VerifyAndHealManifestForPublish(uint32_t, uint32_t, CloudAppState&) { return true; }

std::shared_ptr<std::mutex> AcquireAppSyncMutex(uint32_t accountId, uint32_t appId) {
    static std::mutex mapMutex;
    static std::unordered_map<uint64_t, std::shared_ptr<std::mutex>> mtxs;
    std::lock_guard<std::mutex> lk(mapMutex);
    uint64_t key = (static_cast<uint64_t>(accountId) << 32) | appId;
    auto& slot = mtxs[key];
    if (!slot) slot = std::make_shared<std::mutex>();
    return slot;
}

InflightSyncScope::InflightSyncScope() { entered = true; }
InflightSyncScope::~InflightSyncScope() = default;

} // namespace CloudStorage

namespace CloudWorkQueue {
// Inline execution: the final provider state is what the tests assert on.
void EnqueueWork(WorkItem item) {
    if (item.type == WorkItem::Upload)
        g_fake.Upload(item.cloudPath, item.data.data(), item.data.size());
    else
        g_fake.Remove(item.cloudPath);
}
bool DrainQueueForApp(uint32_t, uint32_t) { return true; }
} // namespace CloudWorkQueue

namespace {

constexpr uint32_t kAcct = 4242;
std::string g_root;

std::vector<uint8_t> ShaOf(const std::string& s) {
    return LocalStorage::SHA1(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::string ShaHexOf(const std::string& content) {
    return CloudStorage::ShaToHex(ShaOf(content));
}

std::string Meta(uint32_t app, const char* name) {
    return CloudStorage::CloudMetadataPath(kAcct, app, name);
}

std::string AppDir(uint32_t app) {
    return g_root + "/storage/" + std::to_string(kAcct) + "/" + std::to_string(app);
}

std::string LocalManifestPath(uint32_t app) {
    return AppDir(app) + "/" + CloudIntercept::kManifestFilename;
}

void PlantText(const std::string& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream f(path, std::ios::binary);
    f << content;
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void Reset() {
    CloudStorage::AppState_Shutdown();
    g_fake.Clear();
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);
    std::filesystem::create_directories(g_root + "/storage", ec);
    LocalStorage::Init(g_root + "/storage/");
    LocalMetadataStore::Init(g_root + "/storage/");
    CloudStorage::ManifestStore_Init(g_root + "/", &g_fake);
    CloudStorage::TokenStore_Init(g_root + "/", &g_fake);
    CloudStorage::AppState_Init(&g_fake);
}

bool PlantLocal(uint32_t app, const std::string& name, const std::string& content) {
    return LocalStorage::WriteFileNoIncrement(
        kAcct, app, name, reinterpret_cast<const uint8_t*>(content.data()), content.size());
}

std::string ManifestEntryJson(const std::string& name, const std::string& content,
                              uint64_t ts, uint64_t size) {
    return "\"" + name + "\":{\"sha\":\"" + ShaHexOf(content) + "\",\"ts\":" +
           std::to_string(ts) + ",\"size\":" + std::to_string(size) + "}";
}

CloudStorage::FileEntry FE(const std::string& content, uint64_t ts, uint64_t size) {
    CloudStorage::FileEntry fe;
    fe.sha = ShaOf(content);
    fe.timestamp = ts;
    fe.size = size;
    return fe;
}

// ---------------------------------------------------------------------------
// FetchCloudManifest: status discrimination (Ok / NotFound / FetchFailed /
// ParseFailed) and legacy migration.
// ---------------------------------------------------------------------------
void TestFetchCanonicalOk() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6001;
    std::string json = "{" + ManifestEntryJson("a.sav", "one", 11, 3) + "," +
                       ManifestEntryJson("sub/b.sav", "two!!", 22, 5) + "}";
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename), json);

    auto r = FetchCloudManifest(kAcct, app);
    CHECK0(r.status == ManifestFetchStatus::Ok);
    CHECK0(r.manifest.size() == 2);
    auto it = r.manifest.find("a.sav");
    CHECK0(it != r.manifest.end());
    if (it != r.manifest.end()) {
        CHECK0(it->second.sha == ShaOf("one"));
        CHECK0(it->second.timestamp == 11 && it->second.size == 3);
    }
    CHECK0(r.manifest.count("sub/b.sav") == 1);
}

void TestFetchMissingNotFound() {
    using namespace CloudStorage;
    Reset();
    auto r = FetchCloudManifest(kAcct, 6002);
    CHECK0(r.status == ManifestFetchStatus::NotFound);
    CHECK0(r.manifest.empty());
}

void TestFetchTransientFailed() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6003;
    g_fake.downloadFails = true;
    g_fake.existsOverrideSet = true;
    g_fake.existsOverride = ICloudProvider::ExistsStatus::Exists;
    auto r = FetchCloudManifest(kAcct, app);
    // Download error is NOT "missing": callers must retry, not treat as empty.
    CHECK0(r.status == ManifestFetchStatus::FetchFailed);
}

void TestFetchCorruptParseFailed() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6004;
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename), "not json{");
    CHECK0(FetchCloudManifest(kAcct, app).status == ManifestFetchStatus::ParseFailed);
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename), "[1,2]");
    CHECK0(FetchCloudManifest(kAcct, app).status == ManifestFetchStatus::ParseFailed);
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename), "{}");
    auto r = FetchCloudManifest(kAcct, app);
    CHECK0(r.status == ManifestFetchStatus::Ok && r.manifest.empty());
}

void TestFetchLegacyMigration() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6005;
    std::string json = "{" + ManifestEntryJson("a.sav", "one", 11, 3) + "}";
    g_fake.Plant(Meta(app, CloudIntercept::kLegacyManifestFilename), json);

    auto r = FetchCloudManifest(kAcct, app);
    CHECK0(r.status == ManifestFetchStatus::Ok);
    CHECK0(r.manifest.size() == 1);
    // Migrated: canonical uploaded, legacy removed.
    CHECK0(g_fake.Has(Meta(app, CloudIntercept::kManifestFilename)));
    CHECK0(!g_fake.Has(Meta(app, CloudIntercept::kLegacyManifestFilename)));
}

void TestFetchOversizedParseFailed() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6006;
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename),
                 std::string(16 * 1024 * 1024 + 1, 'x'));
    CHECK0(FetchCloudManifest(kAcct, app).status == ManifestFetchStatus::ParseFailed);
}

// ---------------------------------------------------------------------------
// FetchCloudState: canonical, corrupt, transient, legacy migration (manifest
// and blob-listing rebuild), CN regression refusal.
// ---------------------------------------------------------------------------
void TestFetchStateOkAndCorrupt() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6101;
    CloudAppState st;
    st.cn = 42;
    st.files["a.sav"] = FE("one", 11, 3);
    g_fake.Plant(Meta(app, "state.cloudredirect"), SerializeState(st));

    auto r = FetchCloudState(kAcct, app);
    CHECK0(r.status == StateFetchStatus::Ok);
    CHECK0(r.state.cn == 42);
    CHECK0(r.state.files.size() == 1);
    auto it = r.state.files.find("a.sav");
    CHECK0(it != r.state.files.end() && it->second.sha == ShaOf("one"));

    g_fake.Plant(Meta(app, "state.cloudredirect"), "[1,2]");
    CHECK0(FetchCloudState(kAcct, app).status == StateFetchStatus::ParseFailed);
}

void TestFetchStateMissingAndTransient() {
    using namespace CloudStorage;
    Reset();
    CHECK0(FetchCloudState(kAcct, 6102).status == StateFetchStatus::NotFound);

    g_fake.downloadFails = true;
    g_fake.existsOverrideSet = true;
    g_fake.existsOverride = ICloudProvider::ExistsStatus::Exists;
    CHECK0(FetchCloudState(kAcct, 6103).status == StateFetchStatus::FetchFailed);
}

void TestLegacyMigrationFromManifestAndCN() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6104;
    std::string json = "{" + ManifestEntryJson("a.sav", "one", 11, 3) + "," +
                       ManifestEntryJson("b.sav", "two", 22, 3) + "}";
    g_fake.Plant(Meta(app, CloudIntercept::kManifestFilename), json);
    g_fake.Plant(Meta(app, CloudIntercept::kCNFilename), "77");

    auto r = FetchCloudState(kAcct, app);
    CHECK0(r.status == StateFetchStatus::Ok);
    CHECK0(r.state.cn == 77);
    CHECK0(r.state.files.size() == 2);
    // Canonical state published; legacy pair removed.
    CHECK0(g_fake.Has(Meta(app, "state.cloudredirect")));
    CHECK0(!g_fake.Has(Meta(app, CloudIntercept::kCNFilename)));
    CHECK0(!g_fake.Has(Meta(app, CloudIntercept::kManifestFilename)));
}

void TestLegacyMigrationFromBlobListing() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6105;
    g_fake.Plant(Meta(app, CloudIntercept::kCNFilename), "9");
    // Canonical CAS blob and a legacy filename blob, no manifest at all.
    g_fake.Plant(std::to_string(kAcct) + "/" + std::to_string(app) + "/blobs/save.sav/" +
                     ShaHexOf("DATA"),
                 "DATA", 555);
    g_fake.Plant(std::to_string(kAcct) + "/" + std::to_string(app) + "/blobs/old.sav",
                 "OLD!", 444);

    auto r = FetchCloudState(kAcct, app);
    CHECK0(r.status == StateFetchStatus::Ok);
    CHECK0(r.state.cn == 9);
    CHECK0(r.state.files.size() == 2);
    auto sit = r.state.files.find("save.sav"); // CAS leaf stripped
    CHECK0(sit != r.state.files.end());
    if (sit != r.state.files.end()) {
        CHECK0(sit->second.size == 4 && sit->second.timestamp == 555);
        CHECK0(sit->second.sha == ShaOf("DATA")); // CAS leaf SHA recorded in rebuild
    }
    auto oit = r.state.files.find("old.sav");
    CHECK0(oit != r.state.files.end() && oit->second.size == 4);
    CHECK0(g_fake.Has(Meta(app, "state.cloudredirect")));
}

void TestPublishRefusesCNRegression() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6106;
    CloudAppState cloud;
    cloud.cn = 100;
    g_fake.Plant(Meta(app, "state.cloudredirect"), SerializeState(cloud));

    CloudAppState stale;
    stale.cn = 50;
    CHECK0(!PublishCloudState(kAcct, app, stale));
    CHECK0(FetchCloudState(kAcct, app).state.cn == 100);
}

void TestPublishRefusesInconclusiveFetch() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6107;
    g_fake.downloadFails = true;
    g_fake.existsOverrideSet = true;
    g_fake.existsOverride = ICloudProvider::ExistsStatus::Exists;

    CloudAppState st;
    st.cn = 1;
    // Cannot prove the publish won't regress a newer CN: fail closed.
    CHECK0(!PublishCloudState(kAcct, app, st));
}

void TestDeserializeEdges() {
    using namespace CloudStorage;
    CloudAppState st;
    CHECK0(!DeserializeState("", st));
    CHECK0(!DeserializeState("[]", st));
    CHECK0(DeserializeState("{}", st) && st.cn == 0 && st.files.empty());

    std::string json = "{\"cn\":5,\"files\":{\"a.sav\":42,"
                       "\"b.sav\":{\"sha\":\"zzzz\",\"ts\":7,\"size\":9},"
                       "\"c.sav\":{\"sha\":\"" + std::string(42, 'a') + "\"}}}";
    CHECK0(DeserializeState(json, st));
    CHECK0(st.cn == 5);
    CHECK0(st.files.size() == 2); // non-object entry skipped
    auto bit = st.files.find("b.sav");
    CHECK0(bit != st.files.end());
    if (bit != st.files.end()) {
        CHECK0(bit->second.sha.empty()); // unparseable hex -> empty SHA
        CHECK0(bit->second.timestamp == 7 && bit->second.size == 9);
    }
    auto cit = st.files.find("c.sav");
    CHECK0(cit != st.files.end() && cit->second.sha.empty()); // >40 hex rejected

    std::string good = "{\"files\":{\"x.sav\":{\"sha\":\"" + ShaHexOf("hi") + "\"}}}";
    CHECK0(DeserializeState(good, st));
    CHECK0(st.files["x.sav"].sha == ShaOf("hi"));
}

void TestReleaseCloudSession() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6108;
    CloudAppState st;
    st.cn = 3;
    st.session.clientId = 555;
    st.session.operation = "active";
    g_fake.Plant(Meta(app, "state.cloudredirect"), SerializeState(st));

    ReleaseCloudSession(kAcct, app, 999); // foreign client: untouched
    CHECK0(FetchCloudState(kAcct, app).state.session.clientId == 555);

    ReleaseCloudSession(kAcct, app, 555);
    auto r = FetchCloudState(kAcct, app);
    CHECK0(r.status == StateFetchStatus::Ok);
    CHECK0(r.state.session.clientId == 0);
    CHECK0(r.state.cn == 3);
}

// ---------------------------------------------------------------------------
// Local manifest: missing / corrupt / oversized, entry updates.
// ---------------------------------------------------------------------------
void TestLocalManifestLoadEdges() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6201;
    Manifest m;
    CHECK0(!TryLoadLocalManifest(kAcct, app, m));
    CHECK0(m.empty());
    CHECK0(LoadLocalManifest(kAcct, app).empty());

    PlantText(LocalManifestPath(app), "garbage{");
    // Corrupt local manifest parses to empty (lenient), but the load succeeds.
    CHECK0(TryLoadLocalManifest(kAcct, app, m));
    CHECK0(m.empty());
}

void TestLocalManifestOversized() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6202;
    PlantText(LocalManifestPath(app), std::string(16 * 1024 * 1024 + 1, 'x'));
    Manifest m;
    CHECK0(!TryLoadLocalManifest(kAcct, app, m));
}

void TestUpdateAndRemoveManifestEntry() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6203;
    CHECK0(UpdateManifestEntry(kAcct, app, "a.sav", ShaOf("A"), 10, 1));
    CHECK0(LoadLocalManifest(kAcct, app).count("a.sav") == 1);

    // Reserved names are a silent no-op (returns true, stores nothing).
    CHECK0(UpdateManifestEntry(kAcct, app, CloudIntercept::kCNFilename, ShaOf("x"), 1, 1));
    CHECK0(LoadLocalManifest(kAcct, app).count(CloudIntercept::kCNFilename) == 0);

    CHECK0(RemoveManifestEntry(kAcct, app, "a.sav"));
    CHECK0(LoadLocalManifest(kAcct, app).count("a.sav") == 0);
    CHECK0(RemoveManifestEntry(kAcct, 6299, "x.sav")); // no manifest at all: fine
}

// ---------------------------------------------------------------------------
// BuildManifestFromLocalBlobs
// ---------------------------------------------------------------------------
void TestBuildManifestFromLocalBlobs() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6301;
    CHECK0(PlantLocal(app, "a.sav", "hello"));
    CHECK0(PlantLocal(app, "sub/deep.sav", "x"));
    // Legacy corrupt CAS layout: directory "old.sav" holding the bytes under a
    // 40-hex SHA leaf.
    PlantText(AppDir(app) + "/old.sav/" + ShaHexOf("legacy"), "legacy");
    PlantText(AppDir(app) + "/" + CloudIntercept::kCNFilename, "{}");

    Manifest m = BuildManifestFromLocalBlobs(kAcct, app);
    CHECK0(m.count("a.sav") == 1);
    if (m.count("a.sav")) {
        CHECK0(m["a.sav"].sha == ShaOf("hello"));
        CHECK0(m["a.sav"].size == 5);
    }
    CHECK0(m.count("sub/deep.sav") == 1);
    CHECK0(m.count("old.sav") == 1); // SHA leaf stripped
    if (m.count("old.sav")) CHECK0(m["old.sav"].size == 6);
    CHECK0(m.count(CloudIntercept::kCNFilename) == 0); // reserved skipped
}

// ---------------------------------------------------------------------------
// RepairCloudManifest
// ---------------------------------------------------------------------------
std::string BlobPrefix(uint32_t app) {
    return std::to_string(kAcct) + "/" + std::to_string(app) + "/blobs/";
}

void TestRepairCompleteWhenPresent() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6401;
    Manifest m;
    m["a.sav"] = {ShaOf("A"), 10, 1};
    g_fake.Plant(BlobPrefix(app) + "a.sav/" + ShaHexOf("A"), "A");

    CHECK0(RepairCloudManifest(kAcct, app, m) == ManifestRepairStatus::Complete);
    CHECK0(m.size() == 1 && m.count("a.sav") == 1);
}

void TestRepairRestoresFromLocal() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6402;
    CHECK0(PlantLocal(app, "b.sav", "BEEF"));
    g_fake.Plant(BlobPrefix(app) + "b.sav", "BEEF", 777); // legacy filename blob

    Manifest m;
    CHECK0(RepairCloudManifest(kAcct, app, m) == ManifestRepairStatus::Repaired);
    CHECK0(m.count("b.sav") == 1);
    if (m.count("b.sav")) {
        CHECK0(m["b.sav"].sha == ShaOf("BEEF"));
        CHECK0(m["b.sav"].size == 4);
    }
}

void TestRepairDownloadsLegacyBlob() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6403;
    g_fake.Plant(BlobPrefix(app) + "c.sav", "cloud-bytes", 888);

    Manifest m;
    CHECK0(RepairCloudManifest(kAcct, app, m) == ManifestRepairStatus::Repaired);
    CHECK0(m.count("c.sav") == 1);
    if (m.count("c.sav")) {
        CHECK0(m["c.sav"].sha == ShaOf("cloud-bytes"));
        CHECK0(m["c.sav"].size == 11);
        CHECK0(m["c.sav"].timestamp == 888);
    }
    CHECK0(ReadText(AppDir(app) + "/c.sav") == "cloud-bytes"); // cached locally
}

void TestRepairIncompleteListing() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6404;
    Manifest m;
    m["a.sav"] = {ShaOf("A"), 10, 1};
    g_fake.listIncomplete = true;

    CHECK0(RepairCloudManifest(kAcct, app, m) == ManifestRepairStatus::Incomplete);
    CHECK0(m.size() == 1 && m.count("a.sav") == 1); // untouched
}

void TestRepairPruneAbsentRemote() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6405;
    Manifest m;
    m["ghost.sav"] = {ShaOf("G"), 10, 1};

    // Without pruning, an absent-remote entry is kept as-is.
    CHECK0(RepairCloudManifest(kAcct, app, m, /*pruneAbsentRemote=*/false) ==
           ManifestRepairStatus::Complete);
    CHECK0(m.count("ghost.sav") == 1);

    // With pruning, the same entry is dropped and the repair persisted.
    CHECK0(RepairCloudManifest(kAcct, app, m, /*pruneAbsentRemote=*/true) ==
           ManifestRepairStatus::Repaired);
    CHECK0(m.empty());
    CHECK0(LoadLocalManifest(kAcct, app).empty());
}

void TestRepairNoProvider() {
    using namespace CloudStorage;
    Reset();
    ManifestStore_Init(g_root + "/", nullptr);
    Manifest m;
    m["a.sav"] = {ShaOf("A"), 10, 1};
    CHECK0(RepairCloudManifest(kAcct, 6406, m) == ManifestRepairStatus::Complete);
    CHECK0(m.size() == 1);
}

// ---------------------------------------------------------------------------
// Commit publishes
// ---------------------------------------------------------------------------
void TestPublishFullManifestForCommit() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6501;
    CHECK0(PlantLocal(app, "a.sav", "hello"));

    CHECK0(PublishFullManifestForCommit(kAcct, app));
    auto r = FetchCloudManifest(kAcct, app);
    CHECK0(r.status == ManifestFetchStatus::Ok);
    CHECK0(r.manifest.count("a.sav") == 1);
    if (r.manifest.count("a.sav")) CHECK0(r.manifest["a.sav"].size == 5);
}

void TestPublishManifestDeltaForCommit() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6502;
    Manifest base;
    base["a.sav"] = {ShaOf("old"), 1, 3};
    base["b.sav"] = {ShaOf("bee"), 1, 3};
    CHECK0(SaveManifestLocal(kAcct, app, base));
    CHECK0(PlantLocal(app, "a.sav", "A2"));
    CHECK0(PlantLocal(app, "c.sav", "C3"));

    CHECK0(PublishManifestDeltaForCommit(kAcct, app,
                                         {"a.sav", "c.sav", "missing.sav"},
                                         {"b.sav"}));
    auto r = FetchCloudManifest(kAcct, app);
    CHECK0(r.status == ManifestFetchStatus::Ok);
    CHECK0(r.manifest.count("b.sav") == 0);
    CHECK0(r.manifest.count("missing.sav") == 0); // no local entry: skipped
    auto ait = r.manifest.find("a.sav");
    CHECK0(ait != r.manifest.end() && ait->second.sha == ShaOf("A2"));
    CHECK0(r.manifest.count("c.sav") == 1);
}

// ---------------------------------------------------------------------------
// ComputeManifestDelta
// ---------------------------------------------------------------------------
void TestDeltaServerBehind() {
    using namespace CloudStorage;
    Reset();
    auto d = ComputeManifestDelta(kAcct, 6601, /*clientCN=*/6, /*serverCN=*/5);
    CHECK0(d.serverCN == 5);
    CHECK0(d.files.empty());
}

void TestDeltaEqualCN() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6602;
    // No snapshot: caller must fall back to the full manifest (serverCN = 0).
    auto d = ComputeManifestDelta(kAcct, app, 5, 5);
    CHECK0(d.serverCN == 0 && d.files.empty());

    // Corrupt tiny snapshot is treated as missing too.
    PlantText(AppDir(app) + "/manifest.5.cloudredirect", "x");
    d = ComputeManifestDelta(kAcct, app, 5, 5);
    CHECK0(d.serverCN == 0 && d.files.empty());

    // Valid snapshot at the same CN: already synced, empty delta.
    Manifest m;
    m["a.sav"] = {ShaOf("A"), 1, 1};
    CHECK0(SaveManifestLocal(kAcct, app, m));
    SaveManifestSnapshot(kAcct, app, 5);
    d = ComputeManifestDelta(kAcct, app, 5, 5);
    CHECK0(d.serverCN == 5 && d.files.empty());
}

void TestDeltaNewerWithSnapshot() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 6603;
    Manifest baseline;
    baseline["a.sav"] = {ShaOf("old"), 1, 3};
    baseline["c.sav"] = {ShaOf("see"), 1, 3};
    CHECK0(SaveManifestLocal(kAcct, app, baseline));
    LocalStorage::InitApp(kAcct, app);
    SaveManifestSnapshot(kAcct, app, 5);

    Manifest server;
    server["a.sav"] = {ShaOf("new"), 2, 3};
    server["b.sav"] = {ShaOf("bee"), 2, 3};
    auto d = ComputeManifestDelta(kAcct, app, 5, 6, server);
    CHECK0(d.serverCN == 6);
    CHECK0(d.files.size() == 3);
    int modified = 0, added = 0, deleted = 0;
    for (const auto& fc : d.files) {
        if (fc.filename == "a.sav" && !fc.deleted && fc.sha == ShaOf("new")) modified++;
        if (fc.filename == "b.sav" && !fc.deleted) added++;
        if (fc.filename == "c.sav" && fc.deleted) deleted++;
    }
    CHECK0(modified == 1 && added == 1 && deleted == 1);
}

void TestDeltaNoSnapshotNewer() {
    using namespace CloudStorage;
    Reset();
    Manifest server;
    server["a.sav"] = {ShaOf("A"), 1, 1};
    auto d = ComputeManifestDelta(kAcct, 6604, 5, 6, server);
    CHECK0(d.serverCN == 0 && d.files.empty()); // can't compute deletions
}

// ---------------------------------------------------------------------------
// TokenStore (cloud-aware root/file token persistence over LocalMetadataStore)
// ---------------------------------------------------------------------------

void TestTokenSaveRootUploads() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7001;
    CHECK0(SaveRootTokens(kAcct, app, {"tokA", "tokB"}));
    auto local = LocalMetadataStore::LoadRootTokens(kAcct, app);
    CHECK0(local.size() == 2 && local.count("tokA") == 1 && local.count("tokB") == 1);
    auto cloud = g_fake.GetStr(Meta(app, CloudIntercept::kRootTokenFilename));
    CHECK0(cloud.find("tokA") != std::string::npos);
    CHECK0(cloud.find("tokB") != std::string::npos);
}

void TestTokenSaveRootUnchangedSkipsUpload() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7002;
    CHECK0(SaveRootTokens(kAcct, app, {"tokA"}));
    // Corrupt the cloud copy out-of-band; an unchanged save must not rewrite it.
    g_fake.Plant(Meta(app, CloudIntercept::kRootTokenFilename), "corrupted\n");
    CHECK0(SaveRootTokens(kAcct, app, {"tokA"}));
    CHECK0(g_fake.GetStr(Meta(app, CloudIntercept::kRootTokenFilename)) == "corrupted\n");
}

void TestTokenLoadRootCloudFallback() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7003;
    g_fake.Plant(Meta(app, CloudIntercept::kRootTokenFilename), "tokC\ntokD\n");
    auto toks = LoadRootTokens(kAcct, app);
    CHECK0(toks.size() == 2 && toks.count("tokC") == 1 && toks.count("tokD") == 1);
    CHECK0(LocalMetadataStore::LoadRootTokens(kAcct, app) == toks); // persisted locally
}

void TestTokenLoadRootLegacyMigration() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7004;
    g_fake.Plant(Meta(app, CloudIntercept::kLegacyRootTokenFilename), "tokL\n");
    auto toks = LoadRootTokens(kAcct, app);
    CHECK0(toks.size() == 1 && toks.count("tokL") == 1);
    CHECK0(g_fake.Has(Meta(app, CloudIntercept::kRootTokenFilename)));
    CHECK0(!g_fake.Has(Meta(app, CloudIntercept::kLegacyRootTokenFilename)));
}

void TestTokenLoadRootLocalWins() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7005;
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, {"tokLocal"}));
    g_fake.Plant(Meta(app, CloudIntercept::kRootTokenFilename), "tokCloud\n");
    auto toks = LoadRootTokens(kAcct, app);
    CHECK0(toks.size() == 1 && toks.count("tokLocal") == 1);
}

void TestTokenLoadRootNoProvider() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7006;
    g_fake.Plant(Meta(app, CloudIntercept::kRootTokenFilename), "tokC\n");
    TokenStore_Init(g_root + "/", nullptr);
    CHECK0(LoadRootTokens(kAcct, app).empty());

    Reset(); // restore provider wiring
    g_fake.authenticated = false;
    g_fake.Plant(Meta(app, CloudIntercept::kRootTokenFilename), "tokC\n");
    CHECK0(LoadRootTokens(kAcct, app).empty());
}

void TestTokenSaveFileTokensFilters() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7007;
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, {"tokA"}));
    CHECK0(SaveFileTokens(kAcct, app,
                          {{"a.sav", "tokA"}, {"b.sav", "bogus"}, {"c.sav", ""}}));
    auto local = LocalMetadataStore::LoadFileTokens(kAcct, app);
    CHECK0(local.count("a.sav") == 1 && local["a.sav"] == "tokA");
    CHECK0(local.count("b.sav") == 0); // bogus root rejected
    auto cloud = g_fake.GetStr(Meta(app, CloudIntercept::kFileTokensFilename));
    CHECK0(cloud.find("a.sav\ttokA") != std::string::npos);
    CHECK0(cloud.find("b.sav") == std::string::npos);
}

void TestTokenLoadFileTokensCloudFallback() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7008;
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, {"tokA"}));
    g_fake.Plant(Meta(app, CloudIntercept::kFileTokensFilename),
                 "a.sav\ttokA\nb.sav\tbogus\n");
    auto toks = LoadFileTokens(kAcct, app);
    CHECK0(toks.size() == 1 && toks["a.sav"] == "tokA"); // bogus root filtered
    CHECK0(LocalMetadataStore::LoadFileTokens(kAcct, app) == toks);
}

void TestTokenLoadFileTokensLegacyMigration() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7009;
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, {"tokA"}));
    g_fake.Plant(Meta(app, CloudIntercept::kLegacyFileTokensFilename), "a.sav\ttokA\n");
    auto toks = LoadFileTokens(kAcct, app);
    CHECK0(toks.size() == 1 && toks["a.sav"] == "tokA");
    CHECK0(g_fake.Has(Meta(app, CloudIntercept::kFileTokensFilename)));
    CHECK0(!g_fake.Has(Meta(app, CloudIntercept::kLegacyFileTokensFilename)));
}

void TestTokenSaveFileTokensUnchangedSkipsUpload() {
    using namespace CloudStorage;
    Reset();
    const uint32_t app = 7010;
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, {"tokA"}));
    CHECK0(SaveFileTokens(kAcct, app, {{"a.sav", "tokA"}}));
    g_fake.Plant(Meta(app, CloudIntercept::kFileTokensFilename), "corrupted\n");
    CHECK0(SaveFileTokens(kAcct, app, {{"a.sav", "tokA"}}));
    CHECK0(g_fake.GetStr(Meta(app, CloudIntercept::kFileTokensFilename)) == "corrupted\n");
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };

    std::filesystem::path base = std::filesystem::temp_directory_path() / "manrecXXXXXX";
    std::string tmplStr = base.string();
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (!mkdtemp(tmpl.data())) { std::printf("mkdtemp failed\n"); return 2; }
    g_root = std::string(tmpl.data());

    if (run("TestFetchCanonicalOk")) TestFetchCanonicalOk();
    if (run("TestFetchMissingNotFound")) TestFetchMissingNotFound();
    if (run("TestFetchTransientFailed")) TestFetchTransientFailed();
    if (run("TestFetchCorruptParseFailed")) TestFetchCorruptParseFailed();
    if (run("TestFetchLegacyMigration")) TestFetchLegacyMigration();
    if (run("TestFetchOversizedParseFailed")) TestFetchOversizedParseFailed();
    if (run("TestFetchStateOkAndCorrupt")) TestFetchStateOkAndCorrupt();
    if (run("TestFetchStateMissingAndTransient")) TestFetchStateMissingAndTransient();
    if (run("TestLegacyMigrationFromManifestAndCN")) TestLegacyMigrationFromManifestAndCN();
    if (run("TestLegacyMigrationFromBlobListing")) TestLegacyMigrationFromBlobListing();
    if (run("TestPublishRefusesCNRegression")) TestPublishRefusesCNRegression();
    if (run("TestPublishRefusesInconclusiveFetch")) TestPublishRefusesInconclusiveFetch();
    if (run("TestDeserializeEdges")) TestDeserializeEdges();
    if (run("TestReleaseCloudSession")) TestReleaseCloudSession();
    if (run("TestLocalManifestLoadEdges")) TestLocalManifestLoadEdges();
    if (run("TestLocalManifestOversized")) TestLocalManifestOversized();
    if (run("TestUpdateAndRemoveManifestEntry")) TestUpdateAndRemoveManifestEntry();
    if (run("TestBuildManifestFromLocalBlobs")) TestBuildManifestFromLocalBlobs();
    if (run("TestRepairCompleteWhenPresent")) TestRepairCompleteWhenPresent();
    if (run("TestRepairRestoresFromLocal")) TestRepairRestoresFromLocal();
    if (run("TestRepairDownloadsLegacyBlob")) TestRepairDownloadsLegacyBlob();
    if (run("TestRepairIncompleteListing")) TestRepairIncompleteListing();
    if (run("TestRepairPruneAbsentRemote")) TestRepairPruneAbsentRemote();
    if (run("TestRepairNoProvider")) TestRepairNoProvider();
    if (run("TestPublishFullManifestForCommit")) TestPublishFullManifestForCommit();
    if (run("TestPublishManifestDeltaForCommit")) TestPublishManifestDeltaForCommit();
    if (run("TestDeltaServerBehind")) TestDeltaServerBehind();
    if (run("TestDeltaEqualCN")) TestDeltaEqualCN();
    if (run("TestDeltaNewerWithSnapshot")) TestDeltaNewerWithSnapshot();
    if (run("TestDeltaNoSnapshotNewer")) TestDeltaNoSnapshotNewer();
    if (run("TestTokenSaveRootUploads")) TestTokenSaveRootUploads();
    if (run("TestTokenSaveRootUnchangedSkipsUpload")) TestTokenSaveRootUnchangedSkipsUpload();
    if (run("TestTokenLoadRootCloudFallback")) TestTokenLoadRootCloudFallback();
    if (run("TestTokenLoadRootLegacyMigration")) TestTokenLoadRootLegacyMigration();
    if (run("TestTokenLoadRootLocalWins")) TestTokenLoadRootLocalWins();
    if (run("TestTokenLoadRootNoProvider")) TestTokenLoadRootNoProvider();
    if (run("TestTokenSaveFileTokensFilters")) TestTokenSaveFileTokensFilters();
    if (run("TestTokenLoadFileTokensCloudFallback")) TestTokenLoadFileTokensCloudFallback();
    if (run("TestTokenLoadFileTokensLegacyMigration")) TestTokenLoadFileTokensLegacyMigration();
    if (run("TestTokenSaveFileTokensUnchangedSkipsUpload")) TestTokenSaveFileTokensUnchangedSkipsUpload();

    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);

    if (g_failures == 0) { std::printf("manifest_recovery_tests: all tests passed\n"); return 0; }
    std::printf("manifest_recovery_tests: %d failure(s)\n", g_failures);
    return 1;
}
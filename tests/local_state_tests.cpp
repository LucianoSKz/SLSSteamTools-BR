// Local disk state tested against a real temp directory: app_state
// (serialize/parse), LocalStorage (files + change number), ManifestStore
// (local manifest + snapshots) and LocalMetadataStore (root/file tokens).
// Implementations are the REAL ones; only leaf edges are faked (log,
// crash context, AutoCloudScan::IsAppInstalled, no cloud provider).
#include "app_state.h"
#include "manifest_store.h"
#include "local_storage.h"
#include "local_metadata_store.h"
#include "cloud_metadata_paths.h"
#include "autocloud_scan.h"
#include "cloud_work_queue.h"
#include "cloud_storage.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

// ---------------- fakes ----------------
namespace Log {
void Write(const char*, ...) {}
}
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}
namespace AutoCloudScan {
bool IsAppInstalled(const std::string&, uint32_t) { return false; }
} // namespace AutoCloudScan

// No background publish queue in tests: dropping the work is fine because
// every case here asserts on the local/disk outcome, not the async upload.
namespace CloudWorkQueue {
void EnqueueWork(WorkItem) {}
bool DrainQueueForApp(uint32_t, uint32_t) { return true; }
} // namespace CloudWorkQueue

namespace CloudStorage {
InflightSyncScope::InflightSyncScope() { entered = true; }
InflightSyncScope::~InflightSyncScope() = default;
// Cloud edges used by manifest_store/app_state: no provider in tests, so
// downloads miss and uploads fail -- exactly what the local paths must cope with.
std::shared_ptr<std::mutex> AcquireAppSyncMutex(uint32_t, uint32_t) {
    return std::make_shared<std::mutex>();
}
bool DownloadCloudMetadataWithLegacyFallback(uint32_t, uint32_t, const char*, const char*,
                                             std::vector<uint8_t>&, bool*) { return false; }
void RemoveCloudMetadataIfPresent(uint32_t, uint32_t, const char*) {}
void RemoveLegacyCloudMetadataIfCanonicalExists(uint32_t, uint32_t, const char*, const char*) {}
bool UploadCloudMetadataText(uint32_t, uint32_t, const char*, const std::string&) { return false; }
bool VerifyAndHealManifestForPublish(uint32_t, uint32_t, CloudAppState&) { return true; }
} // namespace CloudStorage

namespace {

constexpr uint32_t kAcct = 4242;
std::string g_tmp;

std::vector<uint8_t> ShaOf(const std::string& s) {
    return LocalStorage::SHA1(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

CloudStorage::FileEntry FE(uint8_t seed, uint64_t ts, uint64_t size) {
    CloudStorage::FileEntry fe;
    fe.sha.assign(20, seed);
    fe.timestamp = ts;
    fe.size = size;
    return fe;
}

void PlantText(const std::string& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream f(path, std::ios::binary);
    f << content;
}

// ---------------------------------------------------------------------------
// AppState serialize/parse (pure; no provider, no disk)
// ---------------------------------------------------------------------------
void TestAppStateRoundTrip() {
    using namespace CloudStorage;
    CloudAppState st;
    st.version = 2;
    st.cn = 42;
    st.appBuildId = 123456;
    st.quota.quotaBytes = 1ULL << 30;
    st.quota.maxNumFiles = 1000;
    st.quota.fetchedAtUnix = 1700000000;
    st.quota.lastSeenBuildId = 777;
    st.session.clientId = 9001;
    st.session.machineName = "rig-main";
    st.session.timeLastUpdated = 1700000100;
    st.session.operation = "active";
    st.machines = {"rig-main", "laptop"};
    auto full = FE(0xAB, 111, 222);
    full.persistState = 2;
    full.platformsToSync = 3;
    full.rootIndex = 12;
    full.machineIndex = 1;
    st.files["slot/save.dat"] = full;
    st.files["plain.txt"] = FE(7, 5, 6); // all-default optionals

    CloudAppState out;
    CHECK0(DeserializeState(SerializeState(st), out));
    CHECK0(out.version == 2 && out.cn == 42 && out.appBuildId == 123456);
    CHECK0(out.quota.quotaBytes == (1ULL << 30) && out.quota.maxNumFiles == 1000 &&
           out.quota.fetchedAtUnix == 1700000000ULL && out.quota.lastSeenBuildId == 777);
    CHECK0(out.hasActiveSession());
    CHECK0(out.session.clientId == 9001 && out.session.machineName == "rig-main" &&
           out.session.operation == "active" && out.session.timeLastUpdated == 1700000100ULL);
    CHECK0(out.machines.size() == 2 && out.machines[1] == "laptop");
    CHECK0(out.files.size() == 2);
    auto it = out.files.find("slot/save.dat");
    CHECK0(it != out.files.end());
    if (it != out.files.end()) {
        CHECK0(it->second.sha == std::vector<uint8_t>(20, 0xAB));
        CHECK0(it->second.timestamp == 111 && it->second.size == 222);
        CHECK0(it->second.persistState == 2 && it->second.platformsToSync == 3 &&
               it->second.rootIndex == 12 && it->second.machineIndex == 1);
    }
    auto itp = out.files.find("plain.txt");
    CHECK0(itp != out.files.end());
    if (itp != out.files.end()) {
        // Omitted optional fields come back at their defaults.
        CHECK0(itp->second.persistState == 0 && itp->second.platformsToSync == 0xFFFFFFFFu &&
               itp->second.rootIndex == 0 && itp->second.machineIndex == 0);
    }
}

void TestAppStateDegenerate() {
    using namespace CloudStorage;
    CloudAppState out;
    CHECK0(!DeserializeState("", out));
    CHECK0(!DeserializeState("not json", out));
    CHECK0(!DeserializeState("[1,2,3]", out));
    CHECK0(!DeserializeState("42", out));

    // v1-shaped payload: no quota, no session -> zeros, still valid.
    CHECK0(DeserializeState("{\"v\":1,\"cn\":7,\"files\":{}}", out));
    CHECK0(out.cn == 7 && out.quota.quotaBytes == 0 && !out.hasActiveSession());

    // Inactive session (empty operation) is omitted by the serializer.
    CloudAppState st;
    st.version = 2; st.cn = 3;
    st.session.clientId = 55;
    st.session.machineName = "ghost";
    std::string json = SerializeState(st);
    CHECK0(json.find("\"session\"") == std::string::npos);
    CloudAppState out2;
    CHECK0(DeserializeState(json, out2));
    CHECK0(!out2.hasActiveSession() && out2.session.clientId == 0);

    // Reserved internal blobs never reach the serialized cloud state.
    st.files[CloudIntercept::kCNFilename] = FE(1, 1, 1);
    st.files["keep.sav"] = FE(2, 2, 2);
    std::string json2 = SerializeState(st);
    CHECK0(json2.find("keep.sav") != std::string::npos);
    CHECK0(json2.find(CloudIntercept::kCNFilename) == std::string::npos);

    // client_id accepted both as string (writer) and number (hand-written).
    CloudAppState out3;
    CHECK0(DeserializeState("{\"session\":{\"client_id\":\"12345\",\"op\":\"active\"}}", out3));
    CHECK0(out3.session.clientId == 12345);
    CHECK0(DeserializeState("{\"session\":{\"client_id\":12345,\"op\":\"active\"}}", out3));
    CHECK0(out3.session.clientId == 12345);
}

void TestAppStateNoProvider() {
    using namespace CloudStorage;
    AppState_Init(nullptr);
    auto r = FetchCloudState(kAcct, 424242);
    CHECK0(r.status == StateFetchStatus::FetchFailed);
    AppState_Shutdown();
}

// hasActiveSession requires BOTH a client id and an operation.
void TestHasActiveSessionMatrix() {
    using namespace CloudStorage;
    CloudAppState s;
    CHECK0(!s.hasActiveSession());
    s.session.clientId = 1;
    CHECK0(!s.hasActiveSession());
    s.session.operation = "active";
    CHECK0(s.hasActiveSession());
    s.session.clientId = 0;
    CHECK0(!s.hasActiveSession());
}

// ---------------------------------------------------------------------------
// LocalStorage on a real temp dir
// ---------------------------------------------------------------------------
bool WriteStr(uint32_t app, const std::string& name, const char* data) {
    return LocalStorage::WriteFile(kAcct, app, name,
        reinterpret_cast<const uint8_t*>(data), std::strlen(data));
}

void TestLocalStorageFilesAndCN() {
    const uint32_t app = 5001;
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 0); // brand-new app

    CHECK0(WriteStr(app, "slot/save.dat", "hello"));
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 1);

    auto bytes = LocalStorage::ReadFile(kAcct, app, "slot/save.dat");
    CHECK0(std::string(bytes.begin(), bytes.end()) == "hello");

    auto entry = LocalStorage::GetFileEntry(kAcct, app, "slot/save.dat");
    CHECK0(entry.has_value());
    if (entry) {
        CHECK0(entry->rawSize == 5);
        CHECK0(entry->sha == ShaOf("hello"));
        CHECK0(entry->timestamp > 0);
    }

    CHECK0(WriteStr(app, "slot/save.dat", "hello!")); // overwrite bumps CN again
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 2);

    // NoIncrement writes bytes without advancing the CN.
    const char* data = "quiet";
    CHECK0(LocalStorage::WriteFileNoIncrement(kAcct, app, "noise.txt",
        reinterpret_cast<const uint8_t*>(data), 5));
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 2);
    CHECK0(LocalStorage::ReadFile(kAcct, app, "noise.txt").size() == 5);

    auto list = LocalStorage::GetFileList(kAcct, app);
    std::unordered_set<std::string> names;
    for (auto& e : list) names.insert(e.filename);
    CHECK(names.count("slot/save.dat") == 1, "list missing slot/save.dat (%zu)", list.size());
    CHECK(names.count("noise.txt") == 1, "list missing noise.txt (%zu)", list.size());

    // Delete: existing -> true + CN bump; missing -> false, CN unchanged.
    CHECK0(LocalStorage::DeleteFile(kAcct, app, "noise.txt"));
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 3);
    CHECK0(!LocalStorage::DeleteFile(kAcct, app, "noise.txt"));
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 3);
    CHECK0(LocalStorage::ReadFile(kAcct, app, "noise.txt").empty());
    CHECK0(!LocalStorage::GetFileEntry(kAcct, app, "noise.txt").has_value());
}

void TestLocalStorageTraversalBlocked() {
    const uint32_t app = 5002;
    CHECK0(!WriteStr(app, "../evil.txt", "x"));
    CHECK0(!WriteStr(app, "slot/../../evil.txt", "x"));
    CHECK0(!LocalStorage::DeleteFile(kAcct, app, "../evil.txt"));
    CHECK0(!std::filesystem::exists(g_tmp + "ls/evil.txt"));
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 0);
}

void TestLocalStorageCNFromDisk() {
    // Plant a CN file for a never-touched app: first GetChangeNumber must
    // read it from disk (cache miss), not invent 0.
    const uint32_t app = 5003;
    std::string dir = LocalStorage::GetAppPath(kAcct, app);
    PlantText(dir + CloudIntercept::kCNFilename, "31415");
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app) == 31415);

    // Legacy cn.dat migrates the same way.
    const uint32_t app2 = 5004;
    std::string dir2 = LocalStorage::GetAppPath(kAcct, app2);
    PlantText(dir2 + CloudIntercept::kLegacyCNFilename, "27182");
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app2) == 27182);

    // Corrupt CN (non-digits) is treated as absent (0), never a crash.
    const uint32_t app3 = 5005;
    std::string dir3 = LocalStorage::GetAppPath(kAcct, app3);
    PlantText(dir3 + CloudIntercept::kCNFilename, "12x34");
    CHECK0(LocalStorage::GetChangeNumber(kAcct, app3) == 0);
}

// ---------------------------------------------------------------------------
// ManifestStore (local manifest + snapshots)
// ---------------------------------------------------------------------------
void TestManifestLocalRoundTrip() {
    using namespace CloudStorage;
    const uint32_t app = 5101;
    Manifest m;
    m["slot/a.sav"] = {ShaOf("AAAA"), 1000, 4};
    m["b.sav"] = {ShaOf("BB"), 2000, 2};
    m[CloudIntercept::kCNFilename] = {ShaOf("x"), 1, 1}; // reserved: filtered on save

    CHECK0(SaveManifestLocal(kAcct, app, m));
    Manifest loaded = LoadLocalManifest(kAcct, app);
    CHECK0(loaded.size() == 2);
    CHECK0(loaded.count(CloudIntercept::kCNFilename) == 0);
    auto it = loaded.find("slot/a.sav");
    CHECK0(it != loaded.end());
    if (it != loaded.end()) {
        CHECK0(it->second.sha == ShaOf("AAAA"));
        CHECK0(it->second.timestamp == 1000 && it->second.size == 4);
    }

    // Untouched app -> empty manifest, not garbage.
    CHECK0(LoadLocalManifest(kAcct, 5199).empty());
}

void TestManifestSnapshot() {
    using namespace CloudStorage;
    const uint32_t app = 5102;
    LocalStorage::InitApp(kAcct, app); // snapshot path lives under the app dir
    Manifest m;
    m["s.sav"] = {ShaOf("snap"), 5, 4};
    CHECK0(SaveManifestLocal(kAcct, app, m));
    CHECK0(!ManifestSnapshotExists(kAcct, app, 77));
    SaveManifestSnapshot(kAcct, app, 77);
    CHECK0(ManifestSnapshotExists(kAcct, app, 77));
    CHECK0(!ManifestSnapshotExists(kAcct, app, 78));
}

// ---------------------------------------------------------------------------
// LocalMetadataStore tokens
// ---------------------------------------------------------------------------
void TestRootTokensRoundTrip() {
    const uint32_t app = 5201;
    std::unordered_set<std::string> tokens = {"%GameInstall%", "%WinAppDataLocal%"};
    CHECK0(LocalMetadataStore::SaveRootTokens(kAcct, app, tokens));
    auto loaded = LocalMetadataStore::LoadRootTokens(kAcct, app);
    CHECK0(loaded == tokens);
    CHECK0(LocalMetadataStore::LoadRootTokens(kAcct, 5299).empty());
}

void TestRootTokensLegacyMigration() {
    const uint32_t app = 5202;
    // LocalMetadataStore has its own root (meta/), distinct from LocalStorage's.
    std::string dir = g_tmp + "/meta/" + std::to_string(kAcct) + "/" + std::to_string(app) + "/";
    PlantText(dir + CloudIntercept::kLegacyRootTokenFilename, "%GameInstall%\n");
    auto loaded = LocalMetadataStore::LoadRootTokens(kAcct, app);
    CHECK0(loaded.size() == 1 && loaded.count("%GameInstall%") == 1);
    // Migration rewrites to the canonical name.
    CHECK0(std::filesystem::exists(dir + CloudIntercept::kRootTokenFilename));
}

void TestFileTokensRoundTrip() {
    const uint32_t app = 5203;
    std::unordered_map<std::string, std::string> toks = {
        {"slot/a.sav", "%GameInstall%"}, {"b.sav", "%WinAppDataLocal%"}};
    CHECK0(LocalMetadataStore::SaveFileTokens(kAcct, app, toks));
    auto loaded = LocalMetadataStore::LoadFileTokens(kAcct, app);
    CHECK0(loaded == toks);
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };

    // Runner-portable temp dir (no /tmp/opencode convention off this machine).
    std::filesystem::path base = std::filesystem::temp_directory_path() / "localstateXXXXXX";
    std::string tmplStr = base.string();
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (!mkdtemp(tmpl.data())) { std::printf("mkdtemp failed\n"); return 2; }
    g_tmp = std::string(tmpl.data());

    LocalStorage::Init(g_tmp + "/ls");
    CloudStorage::ManifestStore_Init(g_tmp + "/ms", nullptr);
    LocalMetadataStore::Init(g_tmp + "/meta");

    if (run("TestAppStateRoundTrip")) TestAppStateRoundTrip();
    if (run("TestAppStateDegenerate")) TestAppStateDegenerate();
    if (run("TestAppStateNoProvider")) TestAppStateNoProvider();
    if (run("TestHasActiveSessionMatrix")) TestHasActiveSessionMatrix();
    if (run("TestLocalStorageFilesAndCN")) TestLocalStorageFilesAndCN();
    if (run("TestLocalStorageTraversalBlocked")) TestLocalStorageTraversalBlocked();
    if (run("TestLocalStorageCNFromDisk")) TestLocalStorageCNFromDisk();
    if (run("TestManifestLocalRoundTrip")) TestManifestLocalRoundTrip();
    if (run("TestManifestSnapshot")) TestManifestSnapshot();
    if (run("TestRootTokensRoundTrip")) TestRootTokensRoundTrip();
    if (run("TestRootTokensLegacyMigration")) TestRootTokensLegacyMigration();
    if (run("TestFileTokensRoundTrip")) TestFileTokensRoundTrip();

    std::error_code ec;
    std::filesystem::remove_all(g_tmp, ec);

    if (g_failures == 0) { std::printf("local_state_tests: all tests passed\n"); return 0; }
    std::printf("local_state_tests: %d failure(s)\n", g_failures);
    return 1;
}

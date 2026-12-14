
#include "cloud_storage.h"
#include "http_server.h"
#include "cloud_paths.h"
#include "local_storage.h"
#include "file_util.h"
#include "cloud_metadata_paths.h"
#include "app_state.h"
#include "local_metadata_store.h"
#include "local_disk_provider.h"
#include "s3_provider.h"
#include "r2_provider.h"
#include "google_drive_provider.h"
#include "onedrive_provider.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#include <cerrno>
#include <chrono>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

constexpr uint32_t kAccount = 4242;
constexpr uint32_t kApp = 777;

struct FakeProvider : ICloudProvider {
    mutable std::mutex mu;
    std::unordered_map<std::string, std::vector<uint8_t>> store;
    std::unordered_map<std::string, uint64_t> mtimes;
    bool authenticated = true;
    bool listComplete = true;
    bool listFails = false;
    int uploadFailsLeft = 0;
    std::unordered_set<std::string> failDownloads;
    int  downloads = 0;
    std::vector<std::string> downloadedPaths;

    const char* Name() const override { return "fake"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return authenticated; }

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        std::lock_guard<std::mutex> lk(mu);
        if (uploadFailsLeft > 0) { --uploadFailsLeft; return false; }
        store[path] = std::vector<uint8_t>(data, data + len);
        mtimes[path] = (uint64_t)std::time(nullptr);
        return true;
    }
    bool Download(const std::string& path, std::vector<uint8_t>& out) override {
        std::lock_guard<std::mutex> lk(mu);
        ++downloads;
        downloadedPaths.push_back(path);
        if (failDownloads.count(path)) { out.clear(); return false; }
        auto it = store.find(path);
        if (it == store.end()) { out.clear(); return false; }
        out = it->second;
        return true;
    }
    bool Remove(const std::string& path) override {
        std::lock_guard<std::mutex> lk(mu);
        store.erase(path);
        return true;
    }
    ExistsStatus CheckExists(const std::string& path) override {
        std::lock_guard<std::mutex> lk(mu);
        return store.count(path) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }
    std::vector<FileInfo> List(const std::string& prefix) override {
        std::lock_guard<std::mutex> lk(mu);
        std::vector<FileInfo> out;
        for (const auto& [path, bytes] : store) {
            if (path.compare(0, prefix.size(), prefix) != 0) continue;
            FileInfo fi;
            fi.path = path;
            fi.size = bytes.size();
            auto mit = mtimes.find(path);
            fi.modifiedTime = mit == mtimes.end() ? 0 : mit->second;
            out.push_back(std::move(fi));
        }
        return out;
    }
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& out,
                     bool* outComplete) override {
        if (listFails) { out.clear(); if (outComplete) *outComplete = false; return false; }
        out = List(prefix);
        if (outComplete) *outComplete = listComplete;
        return true;
    }

    bool Has(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu);
        return store.count(path) != 0;
    }
    std::vector<uint8_t> Get(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = store.find(path);
        return it == store.end() ? std::vector<uint8_t>{} : it->second;
    }
    void Put(const std::string& path, const std::string& data) {
        std::lock_guard<std::mutex> lk(mu);
        store[path] = std::vector<uint8_t>(data.begin(), data.end());
        mtimes[path] = (uint64_t)std::time(nullptr);
    }
    size_t Count() {
        std::lock_guard<std::mutex> lk(mu);
        return store.size();
    }
};

FakeProvider* g_provider = nullptr;
std::filesystem::path g_root;

std::filesystem::path AppDir() {
    return g_root / "storage" / std::to_string(kAccount) / std::to_string(kApp);
}

std::filesystem::path AccountDir() {
    return g_root / "storage" / std::to_string(kAccount) / "0";
}

std::string ShaHex(const std::string& data) {
    return CloudStorage::ShaToHex(FileUtil::SHA1(data.data(), data.size()));
}

std::string CasPath(const std::string& name, const std::string& data) {
    return CloudStorage::CloudBlobPathByNameAndSHA(kAccount, kApp, name, ShaHex(data));
}

std::string MetaPath(const char* name) {
    return CloudStorage::CloudMetadataPath(kAccount, kApp, name);
}

void PutMeta(const char* name, const std::string& content) {
    g_provider->Put(MetaPath(name), content);
}

bool PlantLocal(const std::string& name, const std::string& content) {
    return LocalStorage::WriteFileNoIncrement(kAccount, kApp, name,
        reinterpret_cast<const uint8_t*>(content.data()), content.size());
}

int DownloadsOf(const std::string& path) {
    int n = 0;
    for (const auto& p : g_provider->downloadedPaths)
        if (p == path) ++n;
    return n;
}

// Preserved pre-sync copy of a blob under conflicts/, or empty path.
std::filesystem::path ConflictCopyOf(const std::string& name) {
    auto dir = g_root / "conflicts" / std::to_string(kAccount) / std::to_string(kApp);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return {};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        const auto fname = entry.path().filename().string();
        if (fname.rfind(name + ".", 0) == 0 && fname.size() > 6 &&
            fname.compare(fname.size() - 6, 6, ".local") == 0) return entry.path();
    }
    return {};
}

void Reset() {
    HttpServer::Stop();
    HttpServer::SetMaxUploadMB(256);
    CloudStorage::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);
    std::filesystem::create_directories(AppDir(), ec);
    // LocalStorage resolves blobs under <base>/<acct>/<app>/; CloudStorage's
    // blob cache lives under <localRoot>storage/, so point LocalStorage at it.
    LocalStorage::Init((g_root / "storage").string() + "/");
    LocalMetadataStore::Init((g_root / "storage").string() + "/");
    auto fake = std::make_unique<FakeProvider>();
    g_provider = fake.get();
    CloudStorage::Init(g_root.string() + "/", std::move(fake));
    HttpServer::Start((g_root / "storage").string(), kAccount);
}

void Drain() { CloudWorkQueue::DrainQueue(); }

std::string ReadLocal(const std::filesystem::path& p) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) return "";
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Upload goes to the CAS path; local cache holds the plain filename.
void TestStoreBlobUploadsToCas() {
    Reset();
    const std::string name = "save01.sav";
    const std::string data = "progress-42";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();

    CHECK0(g_provider->Has(CasPath(name, data)));
    CHECK0(g_provider->Get(CasPath(name, data)) ==
           std::vector<uint8_t>(data.begin(), data.end()));
    CHECK0(ReadLocal(AppDir() / name) == data);
}

// Same content twice must not re-upload a second blob copy.
void TestStoreBlobDedupIdenticalContent() {
    Reset();
    const std::string name = "save02.sav";
    const std::string data = "same-bytes";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const size_t afterFirst = g_provider->Count();

    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    CHECK0(g_provider->Count() == afterFirst);
    CHECK0(g_provider->Has(CasPath(name, data)));
}

// Reserved metadata names must never enter /blobs/.
void TestStoreBlobRejectsReserved() {
    Reset();
    const std::string data = "x";
    CHECK0(!CloudStorage::StoreBlob(kAccount, kApp, "cn.cloudredirect",
                                    (const uint8_t*)data.data(), data.size()));
    CHECK0(!CloudStorage::StoreBlob(kAccount, kApp, ".cloudredirect/state",
                                    (const uint8_t*)data.data(), data.size()));
    Drain();
    CHECK0(g_provider->Count() == 0);
}

// Cache already matches the cloud SHA: serve without touching the network.
void TestRetrieveBlobCacheHitSkipsDownload() {
    Reset();
    const std::string name = "save03.sav";
    const std::string data = "cached-bytes";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    bool found = false;
    auto out = CloudStorage::RetrieveBlob(kAccount, kApp, name, &found, ShaHex(data));
    CHECK0(found);
    CHECK0(std::string(out.begin(), out.end()) == data);
    for (const auto& p : g_provider->downloadedPaths)
        CHECK0(p != CasPath(name, data));
}

// Local cache wiped: blob comes back from the cloud and is re-cached.
void TestRetrieveBlobAfterLocalWipe() {
    Reset();
    const std::string name = "slot1/save04.sav";
    const std::string data = "downloaded";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();

    auto localPath = AppDir() / name;
    CHECK0(std::filesystem::exists(localPath));
    std::error_code ec;
    std::filesystem::remove(localPath, ec);
    CHECK0(!std::filesystem::exists(localPath));

    bool found = false;
    auto out = CloudStorage::RetrieveBlob(kAccount, kApp, name, &found, ShaHex(data));
    CHECK0(found);
    CHECK0(std::string(out.begin(), out.end()) == data);
    CHECK0(std::filesystem::exists(localPath));
    CHECK0(ReadLocal(localPath) == data);
}

// Missing blob reports found=false and empty payload.
void TestRetrieveBlobMissing() {
    Reset();
    bool found = true;
    auto out = CloudStorage::RetrieveBlob(kAccount, kApp, "nope.sav", &found, {}, false);
    CHECK0(!found);
    CHECK0(out.empty());
}

// CAS delete is local-only: the blob stays in the cloud for GC.
void TestDeleteBlobKeepsCloudBlob() {
    Reset();
    const std::string name = "save05.sav";
    const std::string data = "to-delete";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const std::string cas = CasPath(name, data);
    CHECK0(g_provider->Has(cas));

    CHECK0(CloudStorage::DeleteBlob(kAccount, kApp, name));
    Drain();

    CHECK0(!std::filesystem::exists(AppDir() / name));
    CHECK0(g_provider->Has(cas));
}

// Account-scope metadata is filename-addressed and deleted from the cloud inline.
void TestAccountScopeDeleteRemovesCloud() {
    Reset();
    const std::string name = CloudIntercept::AccountPlaytimeFilename(kApp);
    const std::string data = "123";
    CHECK0(CloudStorage::StoreBlob(kAccount, CloudIntercept::kAccountScopeAppId, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const std::string cloudPath =
        CloudStorage::CloudBlobPath(kAccount, CloudIntercept::kAccountScopeAppId, name);
    CHECK0(g_provider->Has(cloudPath));

    CHECK0(CloudStorage::DeleteBlob(kAccount, CloudIntercept::kAccountScopeAppId, name));
    Drain();

    CHECK0(!std::filesystem::exists(AccountDir() / name));
    CHECK0(!g_provider->Has(cloudPath));
}

// GC needs cloud state; without it refuses and reports -1.
void TestGarbageCollectNeedsCloudState() {
    Reset();
    const std::string name = "save06.sav";
    const std::string data = "gc-me";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const std::string cas = CasPath(name, data);
    CHECK0(g_provider->Has(cas));

    CHECK0(CloudStorage::GarbageCollectBlobs(kAccount, kApp) == -1);
    CHECK0(g_provider->Has(cas));
}

// With state referencing the blob, GC keeps it and reports no deletions.
void TestGarbageCollectKeepsReferenced() {
    Reset();
    const std::string name = "save07.sav";
    const std::string data = "keep-me";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const std::string cas = CasPath(name, data);

    g_provider->Put(CloudStorage::CloudMetadataPath(kAccount, kApp, "state.cloudredirect"),
                    "{\"v\":2,\"cn\":1,\"files\":{\"" + name + "\":{\"sha\":\"" +
                    ShaHex(data) + "\",\"ts\":1,\"size\":" +
                    std::to_string(data.size()) + "}}}");

    CHECK0(CloudStorage::GarbageCollectBlobs(kAccount, kApp) == 0);
    CHECK0(g_provider->Has(cas));
}

// With state present but not referencing an orphan blob, GC reclaims it.
void TestGarbageCollectRemovesOrphan() {
    Reset();
    const std::string name = "save08.sav";
    const std::string data = "orphan";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    const std::string cas = CasPath(name, data);

    g_provider->Put(CloudStorage::CloudMetadataPath(kAccount, kApp, "state.cloudredirect"),
                    "{\"v\":2,\"cn\":1,\"files\":{}}");

    CHECK0(CloudStorage::GarbageCollectBlobs(kAccount, kApp) == 1);
    CHECK0(!g_provider->Has(cas));
}

// GC refuses when the listing is incomplete: deleting on partial data loses saves.
void TestGarbageCollectRefusesIncompleteListing() {
    Reset();
    const std::string data = "x";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, "save09.sav",
                                   (const uint8_t*)data.data(), data.size()));
    Drain();
    g_provider->Put(CloudStorage::CloudMetadataPath(kAccount, kApp, "state.cloudredirect"),
                    "{\"v\":2,\"cn\":1,\"files\":{}}");
    g_provider->listFails = true;

    CHECK0(CloudStorage::GarbageCollectBlobs(kAccount, kApp) == -1);
}

void TestHasLocalBlobAndCheckExists() {
    Reset();
    const std::string name = "save10.sav";
    const std::string data = "local";
    CHECK0(!CloudStorage::HasLocalBlob(kAccount, kApp, name));
    CHECK0(CloudStorage::CheckBlobExists(kAccount, kApp, name) ==
           ICloudProvider::ExistsStatus::Missing);

    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();

    CHECK0(CloudStorage::HasLocalBlob(kAccount, kApp, name));
    CHECK0(CloudStorage::CheckBlobExists(kAccount, kApp, name) ==
           ICloudProvider::ExistsStatus::Exists);
}

// Traversal and reserved names are refused on delete too.
void TestDeleteBlobRejectsBadNames() {
    Reset();
    CHECK0(!CloudStorage::DeleteBlob(kAccount, kApp, "../../../../escape.sav"));
    CHECK0(!CloudStorage::DeleteBlob(kAccount, kApp, "cn.cloudredirect"));
}

// Offline: local cache still serves.
void TestRetrieveBlobLocalOnly() {
    Reset();
    const std::string name = "save11.sav";
    const std::string data = "offline-bytes";
    CHECK0(CloudStorage::StoreBlob(kAccount, kApp, name,
                                   (const uint8_t*)data.data(), data.size()));
    Drain();

    g_provider->authenticated = false;
    CHECK0(!CloudStorage::IsCloudActive());

    bool found = false;
    auto out = CloudStorage::RetrieveBlob(kAccount, kApp, name, &found, {}, false);
    CHECK0(found);
    CHECK0(std::string(out.begin(), out.end()) == data);
    CHECK0(CloudStorage::GarbageCollectBlobs(kAccount, kApp) == -1);
}

// ---------------------------------------------------------------------------
// SyncFromCloud
// ---------------------------------------------------------------------------

// Empty local cache, cloud has CN + CAS and legacy blobs: everything lands
// locally and the local CN advances only after promotion.
void TestSyncFreshPull() {
    Reset();
    PutMeta(CloudIntercept::kCNFilename, "5");
    g_provider->Put(CasPath("a.sav", "A"), "A");
    g_provider->Put("4242/777/blobs/old.sav", "OLD");

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(ReadLocal(AppDir() / "a.sav") == "A");
    CHECK0(ReadLocal(AppDir() / "old.sav") == "OLD");
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 5);
    // The post-sync legacy migration rebuilds state from the blob listing;
    // the CAS leaf IS the SHA, so the applied manifest must carry it.
    auto manifest = CloudStorage::LoadLocalManifest(kAccount, kApp);
    CHECK0(manifest.count("a.sav") == 1 &&
           manifest["a.sav"].sha == FileUtil::SHA1("A", 1));
}

// Regression: a fresh pull must lay CAS blobs down as plain files, so the
// next (manifest-driven) sync can still promote newer versions over them.
void TestSyncFreshPullThenNewerUpdate() {
    Reset();
    PutMeta(CloudIntercept::kCNFilename, "5");
    g_provider->Put(CasPath("a.sav", "A"), "A");
    CloudStorage::CloudAppState state;
    state.cn = 5;
    CloudStorage::FileEntry feA;
    feA.sha = FileUtil::SHA1("A", 1); feA.timestamp = 100; feA.size = 1;
    state.files["a.sav"] = feA;
    g_provider->Put(MetaPath("state.cloudredirect"), CloudStorage::SerializeState(state));

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(!std::filesystem::is_directory(AppDir() / "a.sav"));
    CHECK0(ReadLocal(AppDir() / "a.sav") == "A");
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 5);

    // Cloud moves to CN 6 with new content. This sync still downloads by the
    // pre-sync manifest (old SHA) and applies the new state afterwards; the
    // CN must advance and the cache must stay a plain file.
    g_provider->Put(CasPath("a.sav", "A2"), "A2");
    PutMeta(CloudIntercept::kCNFilename, "6");
    CloudStorage::CloudAppState state2 = state;
    state2.cn = 6;
    state2.files["a.sav"].sha = FileUtil::SHA1("A2", 2);
    state2.files["a.sav"].size = 2;
    g_provider->Put(MetaPath("state.cloudredirect"), CloudStorage::SerializeState(state2));

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 6);
    CHECK0(!std::filesystem::is_directory(AppDir() / "a.sav"));
    CHECK0(ReadLocal(AppDir() / "a.sav") == "A");
    auto manifest = CloudStorage::LoadLocalManifest(kAccount, kApp);
    CHECK0(manifest.count("a.sav") == 1 &&
           manifest["a.sav"].sha == FileUtil::SHA1("A2", 2));
}

// CNs already equal and blob cached: sync is a no-op for blobs.
void TestSyncAlreadyCurrentSkipsBlobs() {
    Reset();
    CHECK0(PlantLocal("a.sav", "A"));
    LocalStorage::SetChangeNumber(kAccount, kApp, 5);
    PutMeta(CloudIntercept::kCNFilename, "5");
    g_provider->Put(CasPath("a.sav", "A"), "A");

    CHECK0(!CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(DownloadsOf(CasPath("a.sav", "A")) == 0);
    CHECK0(ReadLocal(AppDir() / "a.sav") == "A");
}

// Cloud CN ahead: manifest-driven download promotes over the stale local
// copy, preserving it as a conflict copy; cloud state is then applied to
// the local manifest (but files missing from the pre-sync manifest are not
// fetched by this sync).
void TestSyncCloudNewerPromotesWithConflictCopy() {
    Reset();
    CloudStorage::Manifest manifest;
    manifest["a.sav"] = {FileUtil::SHA1("A", 1), 100, 1};
    CHECK0(CloudStorage::SaveManifestLocal(kAccount, kApp, manifest));
    CHECK0(PlantLocal("a.sav", "stale"));
    LocalStorage::SetChangeNumber(kAccount, kApp, 3);

    PutMeta(CloudIntercept::kCNFilename, "7");
    g_provider->Put(CasPath("a.sav", "A"), "A");
    g_provider->Put(CasPath("b.sav", "B"), "B");
    CloudStorage::CloudAppState state;
    state.cn = 7;
    CloudStorage::FileEntry feA;
    feA.sha = FileUtil::SHA1("A", 1); feA.timestamp = 100; feA.size = 1;
    CloudStorage::FileEntry feB;
    feB.sha = FileUtil::SHA1("B", 1); feB.timestamp = 100; feB.size = 1;
    state.files["a.sav"] = feA;
    state.files["b.sav"] = feB;
    g_provider->Put(MetaPath("state.cloudredirect"), CloudStorage::SerializeState(state));

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(ReadLocal(AppDir() / "a.sav") == "A");
    auto copy = ConflictCopyOf("a.sav");
    CHECK0(!copy.empty());
    if (!copy.empty()) CHECK0(ReadLocal(copy) == "stale");
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 7);
    CHECK0(!std::filesystem::exists(AppDir() / "b.sav"));
    CHECK0(CloudStorage::LoadLocalManifest(kAccount, kApp).count("b.sav") == 1);
}

// A blob that fails to download aborts promotion: local files, CN and the
// merged root tokens all stay at their pre-sync values.
void TestSyncBlobFailureRollsBack() {
    Reset();
    CloudStorage::Manifest manifest;
    manifest["a.sav"] = {FileUtil::SHA1("A", 1), 100, 1};
    CHECK0(CloudStorage::SaveManifestLocal(kAccount, kApp, manifest));
    CHECK0(PlantLocal("a.sav", "stale"));
    LocalStorage::SetChangeNumber(kAccount, kApp, 3);
    CHECK0(LocalMetadataStore::SaveRootTokens(kAccount, kApp, {"tokOld"}));

    PutMeta(CloudIntercept::kCNFilename, "7");
    PutMeta(CloudIntercept::kRootTokenFilename, "tokNew\n");
    g_provider->Put(CasPath("a.sav", "A"), "A");
    g_provider->failDownloads.insert(CasPath("a.sav", "A"));

    CHECK0(!CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(ReadLocal(AppDir() / "a.sav") == "stale");
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 3);
    auto tokens = LocalMetadataStore::LoadRootTokens(kAccount, kApp);
    CHECK0(tokens.size() == 1 && tokens.count("tokOld") == 1);
    CHECK0(ConflictCopyOf("a.sav").empty());
}

// Listing failure with a newer cloud CN: rollback (tokens restored, CN held).
void TestSyncListingFailureRollsBack() {
    Reset();
    LocalStorage::SetChangeNumber(kAccount, kApp, 3);
    CHECK0(LocalMetadataStore::SaveRootTokens(kAccount, kApp, {"tokOld"}));
    PutMeta(CloudIntercept::kCNFilename, "7");
    PutMeta(CloudIntercept::kRootTokenFilename, "tokNew\n");
    g_provider->listFails = true;

    CHECK0(!CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 3);
    auto tokens = LocalMetadataStore::LoadRootTokens(kAccount, kApp);
    CHECK0(tokens.size() == 1 && tokens.count("tokOld") == 1);
}

// Equal CNs: cloud root tokens merge into local; file tokens pointing at
// roots outside the valid set are rejected.
void TestSyncTokenMergeAndValidation() {
    Reset();
    LocalStorage::SetChangeNumber(kAccount, kApp, 5);
    CHECK0(LocalMetadataStore::SaveRootTokens(kAccount, kApp, {"tokA"}));
    PutMeta(CloudIntercept::kCNFilename, "5");
    PutMeta(CloudIntercept::kRootTokenFilename, "tokA\ntokB\n");
    PutMeta(CloudIntercept::kFileTokensFilename, "a.sav\ttokB\nb.sav\tbogus\n");

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    auto roots = LocalMetadataStore::LoadRootTokens(kAccount, kApp);
    CHECK0(roots.size() == 2 && roots.count("tokB") == 1);
    auto files = LocalMetadataStore::LoadFileTokens(kAccount, kApp);
    CHECK0(files.size() == 1 && files["a.sav"] == "tokB");
}

// Legacy cn.dat: migrated to cn.cloudredirect during sync; the post-sync
// state fetch then migrates legacy CN into state.cloudredirect.
void TestSyncLegacyCNMigration() {
    Reset();
    LocalStorage::SetChangeNumber(kAccount, kApp, 3);
    PutMeta(CloudIntercept::kLegacyCNFilename, "11");
    g_provider->Put("4242/777/blobs/old.sav", "OLD");

    CHECK0(CloudStorage::SyncFromCloud(kAccount, kApp));
    CHECK0(ReadLocal(AppDir() / "old.sav") == "OLD");
    CHECK0(LocalStorage::GetChangeNumber(kAccount, kApp) == 11);
    CHECK0(g_provider->Has(MetaPath("state.cloudredirect")));
    CHECK0(!g_provider->Has(MetaPath(CloudIntercept::kLegacyCNFilename)));
    CHECK0(!g_provider->Has(MetaPath(CloudIntercept::kCNFilename)));
}

// Provider looks brand-new (complete empty listing, no metadata) while the
// local CN is ahead: local blobs and token metadata are re-seeded upstream.
void TestSyncGapRepairReuploads() {
    Reset();
    LocalStorage::SetChangeNumber(kAccount, kApp, 4);
    CHECK0(PlantLocal("a.sav", "A"));
    CHECK0(LocalMetadataStore::SaveRootTokens(kAccount, kApp, {"tokA"}));

    CHECK0(!CloudStorage::SyncFromCloud(kAccount, kApp));
    Drain();
    CHECK0(g_provider->Has(CasPath("a.sav", "A")));
    auto seededTokens = g_provider->Get(MetaPath(CloudIntercept::kRootTokenFilename));
    std::string seededStr(seededTokens.begin(), seededTokens.end());
    CHECK0(seededStr.find("tokA") != std::string::npos);
}

// SyncAll discovers apps from the provider listing and syncs each.
void TestSyncAllDiscoversApps() {
    Reset();
    PutMeta(CloudIntercept::kCNFilename, "5");
    g_provider->Put("4242/777/blobs/old.sav", "OLD");
    g_provider->Put("4242/888/cn.cloudredirect", "5");
    g_provider->Put("4242/888/blobs/x.sav", "X");

    auto synced = CloudStorage::SyncAllFromCloud(kAccount);
    bool saw777 = false, saw888 = false;
    for (uint32_t id : synced) {
        if (id == kApp) saw777 = true;
        if (id == 888) saw888 = true;
    }
    CHECK0(saw777 && saw888);
    CHECK0(ReadLocal(AppDir() / "old.sav") == "OLD");
    CHECK0(ReadLocal(g_root / "storage" / "4242" / "888" / "x.sav") == "X");
}

// ---------------------------------------------------------------------------
// VerifyAndHealManifestForPublish
// ---------------------------------------------------------------------------

void TestVerifyHealGuardClauses() {
    Reset();
    CloudStorage::CloudAppState empty;
    CHECK0(CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, empty));

    g_provider->authenticated = false;
    CloudStorage::CloudAppState st;
    CloudStorage::FileEntry fe;
    fe.sha = FileUtil::SHA1("A", 1);
    st.files["a.sav"] = fe;
    CHECK0(CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, st));
    CHECK0(st.files.size() == 1); // untouched when unauthenticated
}

void TestVerifyHealUploadsMissingLocal() {
    Reset();
    CHECK0(PlantLocal("a.sav", "A"));
    CloudStorage::CloudAppState st;
    CloudStorage::FileEntry fe;
    fe.sha = FileUtil::SHA1("A", 1);
    st.files["a.sav"] = fe;
    CHECK0(CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, st));
    CHECK0(st.files.size() == 1);
    CHECK0(g_provider->Has(CasPath("a.sav", "A")));
}

void TestVerifyHealDropsPhantomAndDiverged() {
    Reset();
    CloudStorage::CloudAppState st;
    CloudStorage::FileEntry fe;
    fe.sha = FileUtil::SHA1("G", 1);
    st.files["ghost.sav"] = fe;
    CloudStorage::FileEntry fe2;
    fe2.sha = FileUtil::SHA1("A", 1);
    st.files["a.sav"] = fe2;
    CHECK0(PlantLocal("a.sav", "DIFFERENT"));
    CHECK0(CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, st));
    CHECK0(st.files.empty());
    CHECK0(!g_provider->Has(CasPath("a.sav", "A")));
}

void TestVerifyHealListingUnavailable() {
    Reset();
    g_provider->listFails = true;
    CloudStorage::CloudAppState st;
    CloudStorage::FileEntry fe;
    fe.sha = FileUtil::SHA1("A", 1);
    st.files["a.sav"] = fe;
    CHECK0(!CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, st));
    CHECK0(st.files.size() == 1);
}

void TestVerifyHealPresentInCloud() {
    Reset();
    g_provider->Put(CasPath("a.sav", "A"), "A");
    CloudStorage::CloudAppState st;
    CloudStorage::FileEntry fe;
    fe.sha = FileUtil::SHA1("A", 1);
    st.files["a.sav"] = fe;
    CHECK0(CloudStorage::VerifyAndHealManifestForPublish(kAccount, kApp, st));
    CHECK0(st.files.size() == 1);
    CHECK0(g_provider->Count() == 1);
}

// ---------------------------------------------------------------------------
// PromoteStagedBatchForCommit
// ---------------------------------------------------------------------------

void TestPromoteStagedBatch() {
    Reset();
    CHECK0(CloudStorage::StoreBlobStaged(kAccount, kApp, 9, "a.sav",
                                         (const uint8_t*)"A", 1));
    Drain();
    CHECK0(!g_provider->Has(CasPath("a.sav", "A"))); // staged only, not uploaded

    CHECK0(CloudStorage::PromoteStagedBatchForCommit(kAccount, kApp, 9, {"a.sav"}, {}));
    CHECK0(g_provider->Has(CasPath("a.sav", "A")));

    // Deletes are deferred to GC: the CAS blob stays in the provider.
    CHECK0(CloudStorage::PromoteStagedBatchForCommit(kAccount, kApp, 9, {}, {"a.sav"}));
    CHECK0(g_provider->Has(CasPath("a.sav", "A")));
}

void TestPromoteStagedBatchFailures() {
    Reset();
    CHECK0(!CloudStorage::PromoteStagedBatchForCommit(kAccount, kApp, 9, {"nope.sav"}, {}));
    PlantLocal(CloudIntercept::kCNFilename, "{}");
    CHECK0(!CloudStorage::PromoteStagedBatchForCommit(kAccount, kApp, 9,
                                                      {CloudIntercept::kCNFilename}, {}));

    CHECK0(CloudStorage::StoreBlobStaged(kAccount, kApp, 9, "a.sav",
                                         (const uint8_t*)"A", 1));
    g_provider->uploadFailsLeft = 1;
    CHECK0(!CloudStorage::PromoteStagedBatchForCommit(kAccount, kApp, 9, {"a.sav"}, {}));
    CHECK0(!g_provider->Has(CasPath("a.sav", "A")));
}

// ---------------------------------------------------------------------------
// FetchCloudMetadataStatus + staged batch listing/removal
// ---------------------------------------------------------------------------

void TestFetchCloudMetadataStatus() {
    Reset();
    std::vector<uint8_t> data;
    CHECK0(CloudStorage::FetchCloudMetadataStatus(kAccount, kApp,
                 CloudIntercept::kRootTokenFilename, data) ==
           CloudStorage::MetadataFetch::Missing);

    Reset();
    PutMeta(CloudIntercept::kRootTokenFilename, "tok\n");
    CHECK0(CloudStorage::FetchCloudMetadataStatus(kAccount, kApp,
                 CloudIntercept::kRootTokenFilename, data) ==
           CloudStorage::MetadataFetch::Ok);
    CHECK0(std::string(data.begin(), data.end()) == "tok\n");

    Reset();
    PutMeta(CloudIntercept::kRootTokenFilename, "tok\n");
    g_provider->failDownloads.insert(MetaPath(CloudIntercept::kRootTokenFilename));
    CHECK0(CloudStorage::FetchCloudMetadataStatus(kAccount, kApp,
                 CloudIntercept::kRootTokenFilename, data) ==
           CloudStorage::MetadataFetch::Error);
}

void TestStagedBatchListingAndRemoval() {
    Reset();
    g_provider->Put("4242/777/staging/9/blobs/a.sav", "A");
    g_provider->Put("4242/777/staging/9/blobs/c.sav", "C");
    g_provider->Put("4242/777/staging/10/blobs/b.sav", "B");

    auto ids = CloudStorage::ListStagedBatchIds(kAccount, kApp);
    CHECK0(ids.size() == 2 && ids[0] == 9 && ids[1] == 10);

    CHECK0(CloudStorage::RemoveStagedBatch(kAccount, kApp, 9));
    CHECK0(!g_provider->Has("4242/777/staging/9/blobs/a.sav"));
    CHECK0(g_provider->Has("4242/777/staging/10/blobs/b.sav"));

    Reset();
    g_provider->listFails = true;
    CHECK0(!CloudStorage::RemoveStagedBatch(kAccount, kApp, 9));
    CHECK0(CloudStorage::ListStagedBatchIds(kAccount, kApp).empty());
}

// ---------------------------------------------------------------------------
// HttpServer (loopback blob server; same-process client passes the /proc
// ownership check by construction)
// ---------------------------------------------------------------------------

struct HttpTestResp {
    int status = 0;
    std::string body;
};

bool SendAllFd(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

HttpTestResp HttpRaw(const std::string& rawRequest) {
    HttpTestResp resp;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return resp;
    struct timeval tv {90, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(HttpServer::GetPort());
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) { ::close(fd); return resp; }
    SendAllFd(fd, rawRequest);
    std::string all;
    char buf[8192];
    while (true) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        all.append(buf, (size_t)n);
    }
    ::close(fd);
    auto sp = all.find(' ');
    if (sp != std::string::npos) resp.status = std::atoi(all.c_str() + sp + 1);
    auto sep = all.find("\r\n\r\n");
    if (sep != std::string::npos) resp.body = all.substr(sep + 4);
    return resp;
}

HttpTestResp HttpReq(const char* method, const std::string& path, const std::string& body = "") {
    std::string raw = std::string(method) + " " + path +
                      " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (std::string(method) == "PUT")
        raw += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    raw += "\r\n" + body;
    return HttpRaw(raw);
}

uint32_t Crc32Of(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc ^ 0xFFFFFFFFu;
}

// Minimal stored (uncompressed) ZIP with a single entry named "z" — the
// shape of Steam's cloud-compression wrapper.
std::vector<uint8_t> MakeStoredZip(const std::string& payload, const std::string& entryName = "z") {
    std::vector<uint8_t> out;
    auto u16 = [&](uint32_t v) { out.push_back(uint8_t(v)); out.push_back(uint8_t(v >> 8)); };
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i))); };
    uint32_t crc = Crc32Of((const uint8_t*)payload.data(), payload.size());
    uint32_t size = (uint32_t)payload.size();
    u32(0x04034b50); u16(20); u16(0); u16(0); u16(0); u16(0);
    u32(crc); u32(size); u32(size); u16((uint32_t)entryName.size()); u16(0);
    out.insert(out.end(), entryName.begin(), entryName.end());
    out.insert(out.end(), payload.begin(), payload.end());
    uint32_t cdOffset = (uint32_t)out.size();
    u32(0x02014b50); u16(20); u16(20); u16(0); u16(0); u16(0); u16(0);
    u32(crc); u32(size); u32(size); u16((uint32_t)entryName.size());
    u16(0); u16(0); u16(0); u16(0); u32(0); u32(0);
    out.insert(out.end(), entryName.begin(), entryName.end());
    uint32_t cdSize = (uint32_t)out.size() - cdOffset;
    u32(0x06054b50); u16(0); u16(0); u16(1); u16(1);
    u32(cdSize); u32(cdOffset); u16(0);
    return out;
}

void TestHttpUploadDownloadRoundTrip() {
    Reset();
    CHECK0(HttpServer::GetPort() != 0);
    auto put = HttpReq("PUT", "/upload/4242/777/save.sav", "hello");
    CHECK0(put.status == 200);
    CHECK0(ReadLocal(AppDir() / "save.sav") == "hello");

    auto get = HttpReq("GET", "/download/4242/777/save.sav");
    CHECK0(get.status == 200);
    CHECK0(get.body == "hello");

    CHECK0(HttpServer::HasBlob(kAccount, kApp, "save.sav"));
    CHECK0(HttpServer::GetBlobSize(kAccount, kApp, "save.sav") == 5);
    auto bytes = HttpServer::ReadBlob(kAccount, kApp, "save.sav");
    CHECK0(std::string(bytes.begin(), bytes.end()) == "hello");

    CHECK0(HttpServer::DeleteBlob(kAccount, kApp, "save.sav"));
    CHECK0(!HttpServer::HasBlob(kAccount, kApp, "save.sav"));
    // Local-only mode: a cloud-active miss would take RetrieveBlob's 35s
    // quota-window retry path before answering 404.
    CloudStorage::Shutdown();
    CloudStorage::Init(g_root.string() + "/", nullptr);
    CHECK0(HttpReq("GET", "/download/4242/777/save.sav").status == 404);
    CHECK0(!HttpServer::DeleteBlob(kAccount, kAccount, "save.sav") ||
           !HttpServer::DeleteBlob(kAccount, kApp, "save.sav")); // already gone
}

void TestHttpZipUploadDecompressed() {
    Reset();
    std::string payload = "compressed-save-bytes";
    auto zip = MakeStoredZip(payload);
    std::string zipStr(zip.begin(), zip.end());
    auto put = HttpReq("PUT", "/upload/4242/777/zipped.sav", zipStr);
    CHECK0(put.status == 200);
    // Stored blob is the decompressed payload, not the ZIP bytes.
    CHECK0(ReadLocal(AppDir() / "zipped.sav") == payload);
    auto get = HttpReq("GET", "/download/4242/777/zipped.sav");
    CHECK0(get.status == 200 && get.body == payload);

    // A single-entry ZIP with the wrong inner name is not Steam's wrapper:
    // stored verbatim.
    auto zip2 = MakeStoredZip(payload, "x");
    std::string zip2Str(zip2.begin(), zip2.end());
    CHECK0(HttpReq("PUT", "/upload/4242/777/raw.sav", zip2Str).status == 200);
    CHECK0(ReadLocal(AppDir() / "raw.sav").size() == zip2Str.size());
}

void TestHttpTraversalBlocked() {
    Reset();
    CHECK0(HttpReq("PUT", "/upload/4242/777/%2e%2e%2fevil.sav", "x").status == 403);
    CHECK0(HttpReq("PUT", "/upload/4242/777/%252e%252e%252fevil.sav", "x").status == 403);
    CHECK0(HttpReq("PUT", "/upload/4242/777//etc/passwd", "x").status == 403);
    CHECK0(HttpReq("GET", "/download/4242/777/../secret").status == 403);
    CHECK0(!std::filesystem::exists(g_root / "storage" / "4242" / "evil.sav"));
    CHECK0(!std::filesystem::exists(g_root / "evil.sav"));
}

void TestHttpBadRequests() {
    Reset();
    CHECK0(HttpReq("GET", "/nope").status == 404);
    CHECK0(HttpReq("POST", "/download/4242/777/x.sav").status == 404);
    CHECK0(HttpReq("GET", "/download/0/777/x.sav").status == 400);
    CHECK0(HttpReq("GET", "/download/abc/777/x.sav").status == 400);
    CHECK0(HttpReq("GET", "/download/4242/777").status == 400);
    CHECK0(HttpRaw("GARBAGE\r\n\r\n").status == 400);
    // Query string is stripped from the filename.
    CHECK0(HttpReq("PUT", "/upload/4242/777/q.sav", "q").status == 200);
    auto q = HttpReq("GET", "/download/4242/777/q.sav?raw=1");
    CHECK0(q.status == 200 && q.body == "q");
}

void TestHttpMaxUpload() {
    Reset();
    HttpServer::SetMaxUploadMB(1);
    std::string raw = "PUT /upload/4242/777/big.sav HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Content-Length: 2097152\r\n\r\n";
    CHECK0(HttpRaw(raw).status == 413);
    HttpServer::SetMaxUploadMB(0); // <= 0 is ignored: cap stays at 1 MB
    CHECK0(HttpRaw(raw).status == 413);
    CHECK0(HttpReq("PUT", "/upload/4242/777/small.sav", "ok").status == 200);
}

void TestHttpZeroByteUpload() {
    Reset();
    // Steam omits Content-Length for 0-byte files: treated as empty upload.
    auto put = HttpRaw("PUT /upload/4242/777/empty.log HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    CHECK0(put.status == 200);
    auto p = AppDir() / "empty.log";
    CHECK0(std::filesystem::exists(p) && std::filesystem::file_size(p) == 0);
    auto get = HttpReq("GET", "/download/4242/777/empty.log");
    CHECK0(get.status == 200 && get.body.empty());
}

void TestHttpForeignProcessRejected() {
    Reset();
    pid_t pid = ::fork();
    CHECK0(pid >= 0);
    if (pid == 0) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(HttpServer::GetPort());
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) ::_exit(2);
        SendAllFd(fd, "GET /download/4242/777/x.sav HTTP/1.1\r\nHost: x\r\n\r\n");
        struct timeval tv {10, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char buf[256];
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        // Clean EOF or RST (server closed with our request unread) = rejected.
        ::_exit((n == 0 || (n < 0 && errno == ECONNRESET)) ? 0 : 1);
    }
    int status = 0;
    pid_t w = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (w != pid) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        CHECK0(false);
        return;
    }
    CHECK0(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}


} // namespace

void TestPruneStaleCloudStaging() {
    Reset();
    uint64_t now = (uint64_t)std::time(nullptr);
    std::string stale = "4242/570/staging/9001/blobs/save.dat";
    std::string fresh = "4242/570/staging/9002/blobs/save.dat";
    std::string unknown = "4242/570/staging/9003/blobs/save.dat";
    std::string plainOld = "4242/570/blobs/old.dat";
    g_provider->Put(stale, "S");
    g_provider->Put(fresh, "F");
    g_provider->Put(unknown, "U");
    g_provider->Put(plainOld, "O");
    g_provider->mtimes[stale] = now - 90000;    // > 24h staging TTL
    g_provider->mtimes[fresh] = now - 100;
    g_provider->mtimes.erase(unknown);           // modifiedTime 0 -> kept
    g_provider->mtimes[plainOld] = now - 90000;  // old but not staging -> kept

    CloudStorage::SyncAllFromCloud(kAccount);
    CHECK0(!g_provider->Has(stale));
    CHECK0(g_provider->Has(fresh));
    CHECK0(g_provider->Has(unknown));
    CHECK0(g_provider->Has(plainOld));
}

void TestPruneStaleConflictCopiesOnInit() {
    Reset();
    CloudStorage::Shutdown();
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path conflicts = g_root / "conflicts" / "4242" / "777";
    fs::create_directories(conflicts, ec);
    auto oldFile = conflicts / "save.conflict.old";
    auto freshFile = conflicts / "save.conflict.new";
    { std::ofstream f(oldFile); f << "OLD"; }
    { std::ofstream f(freshFile); f << "NEW"; }
    auto now = fs::file_time_type::clock::now();
    fs::last_write_time(oldFile, now - std::chrono::hours(24 * 31), ec);
    fs::last_write_time(freshFile, now, ec);

    // Re-Init the way Reset() does (HttpServer from Reset keeps running;
    // the next test's Reset stops and restarts everything anyway).
    LocalStorage::Init((g_root / "storage").string() + "/");
    LocalMetadataStore::Init((g_root / "storage").string() + "/");
    auto fake = std::make_unique<FakeProvider>();
    g_provider = fake.get();
    CloudStorage::Init(g_root.string() + "/", std::move(fake));

    CHECK0(!fs::exists(oldFile));
    CHECK0(fs::exists(freshFile));
}

void TestNotifyAuthFailureSmoke() {
    Reset();
    g_provider->Put("probe.txt", "1");
    CloudStorage::NotifyAuthFailure("fake");
    CloudStorage::NotifyAuthFailure("fake"); // once_flag: second call no-ops
    CHECK0(g_provider->Has("probe.txt"));
}

void TestCreateCloudProviderFactory() {
    auto p1 = CreateCloudProvider("folder");
    CHECK0(p1 && dynamic_cast<LocalDiskProvider*>(p1.get()));
    auto p2 = CreateCloudProvider("LOCAL");
    CHECK0(p2 && dynamic_cast<LocalDiskProvider*>(p2.get()));
    auto p3 = CreateCloudProvider("local");
    CHECK0(p3 && dynamic_cast<LocalDiskProvider*>(p3.get()));
    auto p4 = CreateCloudProvider("s3");
    CHECK0(p4 && dynamic_cast<S3Provider*>(p4.get()));
    CHECK0(p4 && !dynamic_cast<R2Provider*>(p4.get()));
    auto p5 = CreateCloudProvider("r2");
    CHECK0(p5 && dynamic_cast<R2Provider*>(p5.get()));
    auto p6 = CreateCloudProvider("gdrive");
    CHECK0(p6 && dynamic_cast<GoogleDriveProvider*>(p6.get()));
    auto p7 = CreateCloudProvider("OneDrive");
    CHECK0(p7 && dynamic_cast<OneDriveProvider*>(p7.get()));
    CHECK0(CreateCloudProvider("bogus") == nullptr);
    CHECK0(CreateCloudProvider("") == nullptr);
}

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    g_root = std::filesystem::temp_directory_path() / "cr_cloud_storage_tests";
    const std::string filter = argc > 1 ? argv[1] : "";
    auto run = [&](const char* name, void (*fn)()) {
        if (!filter.empty() && filter != name) return;
        std::printf("RUN %s\n", name);
        fn();
    };

    run("StoreBlobUploadsToCas", TestStoreBlobUploadsToCas);
    run("StoreBlobDedupIdenticalContent", TestStoreBlobDedupIdenticalContent);
    run("StoreBlobRejectsReserved", TestStoreBlobRejectsReserved);
    run("RetrieveBlobCacheHitSkipsDownload", TestRetrieveBlobCacheHitSkipsDownload);
    run("RetrieveBlobAfterLocalWipe", TestRetrieveBlobAfterLocalWipe);
    run("RetrieveBlobMissing", TestRetrieveBlobMissing);
    run("DeleteBlobKeepsCloudBlob", TestDeleteBlobKeepsCloudBlob);
    run("AccountScopeDeleteRemovesCloud", TestAccountScopeDeleteRemovesCloud);
    run("GarbageCollectNeedsCloudState", TestGarbageCollectNeedsCloudState);
    run("GarbageCollectKeepsReferenced", TestGarbageCollectKeepsReferenced);
    run("GarbageCollectRemovesOrphan", TestGarbageCollectRemovesOrphan);
    run("GarbageCollectRefusesIncomplete", TestGarbageCollectRefusesIncompleteListing);
    run("HasLocalBlobAndCheckExists", TestHasLocalBlobAndCheckExists);
    run("DeleteBlobRejectsBadNames", TestDeleteBlobRejectsBadNames);
    run("RetrieveBlobLocalOnly", TestRetrieveBlobLocalOnly);
    run("SyncFreshPull", TestSyncFreshPull);
    run("SyncFreshPullThenNewerUpdate", TestSyncFreshPullThenNewerUpdate);
    run("SyncAlreadyCurrentSkipsBlobs", TestSyncAlreadyCurrentSkipsBlobs);
    run("SyncCloudNewerPromotesWithConflictCopy", TestSyncCloudNewerPromotesWithConflictCopy);
    run("SyncBlobFailureRollsBack", TestSyncBlobFailureRollsBack);
    run("SyncListingFailureRollsBack", TestSyncListingFailureRollsBack);
    run("SyncTokenMergeAndValidation", TestSyncTokenMergeAndValidation);
    run("SyncLegacyCNMigration", TestSyncLegacyCNMigration);
    run("SyncGapRepairReuploads", TestSyncGapRepairReuploads);
    run("SyncAllDiscoversApps", TestSyncAllDiscoversApps);
    run("VerifyHealGuardClauses", TestVerifyHealGuardClauses);
    run("VerifyHealUploadsMissingLocal", TestVerifyHealUploadsMissingLocal);
    run("VerifyHealDropsPhantomAndDiverged", TestVerifyHealDropsPhantomAndDiverged);
    run("VerifyHealListingUnavailable", TestVerifyHealListingUnavailable);
    run("VerifyHealPresentInCloud", TestVerifyHealPresentInCloud);
    run("PromoteStagedBatch", TestPromoteStagedBatch);
    run("PromoteStagedBatchFailures", TestPromoteStagedBatchFailures);
    run("FetchCloudMetadataStatus", TestFetchCloudMetadataStatus);
    run("StagedBatchListingAndRemoval", TestStagedBatchListingAndRemoval);
    run("HttpUploadDownloadRoundTrip", TestHttpUploadDownloadRoundTrip);
    run("HttpZipUploadDecompressed", TestHttpZipUploadDecompressed);
    run("HttpTraversalBlocked", TestHttpTraversalBlocked);
    run("HttpBadRequests", TestHttpBadRequests);
    run("HttpMaxUpload", TestHttpMaxUpload);
    run("HttpZeroByteUpload", TestHttpZeroByteUpload);
    run("HttpForeignProcessRejected", TestHttpForeignProcessRejected);
    run("PruneStaleCloudStaging", TestPruneStaleCloudStaging);
    run("PruneStaleConflictCopiesOnInit", TestPruneStaleConflictCopiesOnInit);
    run("NotifyAuthFailureSmoke", TestNotifyAuthFailureSmoke);
    run("CreateCloudProviderFactory", TestCreateCloudProviderFactory);

    HttpServer::Stop();
    CloudStorage::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);

    if (g_failures == 0) {
        std::printf("cloud_storage_tests: all tests passed\n");
        return 0;
    }
    std::printf("cloud_storage_tests: %d failure(s)\n", g_failures);
    return 1;
}

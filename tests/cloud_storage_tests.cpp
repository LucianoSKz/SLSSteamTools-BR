
#include "cloud_storage.h"
#include "cloud_paths.h"
#include "local_storage.h"
#include "file_util.h"
#include "cloud_metadata_paths.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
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
    int  downloads = 0;
    std::vector<std::string> downloadedPaths;

    const char* Name() const override { return "fake"; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return authenticated; }

    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        std::lock_guard<std::mutex> lk(mu);
        store[path] = std::vector<uint8_t>(data, data + len);
        mtimes[path] = (uint64_t)std::time(nullptr);
        return true;
    }
    bool Download(const std::string& path, std::vector<uint8_t>& out) override {
        std::lock_guard<std::mutex> lk(mu);
        ++downloads;
        downloadedPaths.push_back(path);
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

void Reset() {
    CloudStorage::Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);
    std::filesystem::create_directories(AppDir(), ec);
    // LocalStorage resolves blobs under <base>/<acct>/<app>/; CloudStorage's
    // blob cache lives under <localRoot>storage/, so point LocalStorage at it.
    LocalStorage::Init((g_root / "storage").string() + "/");
    auto fake = std::make_unique<FakeProvider>();
    g_provider = fake.get();
    CloudStorage::Init(g_root.string() + "/", std::move(fake));
}

void Drain() { CloudWorkQueue::DrainQueue(); }

std::string ReadLocal(const std::filesystem::path& p) {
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

} // namespace

int main(int argc, char** argv) {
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

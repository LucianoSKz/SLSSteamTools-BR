#include "cloud_storage.h"
#include "local_storage.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>

// Defined by the hook; the test links cloud_storage.cpp without it.
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

namespace {

constexpr uint32_t kAccount = 4242;
constexpr uint32_t kApp = 777;

std::filesystem::path g_root;

std::filesystem::path AppDir() {
    return g_root / "storage" / std::to_string(kAccount) / std::to_string(kApp);
}

void WriteFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Path of the preserved copy for `name`, or empty.
std::filesystem::path ConflictCopy(const std::string& name) {
    auto dir = g_root / "conflicts" / std::to_string(kAccount) / std::to_string(kApp);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return {};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        const auto fname = entry.path().filename().string();
        if (fname.rfind(name + ".", 0) == 0 && fname.size() > 8 &&
            fname.compare(fname.size() - 6, 6, ".local") == 0) return entry.path();
    }
    return {};
}

bool HasConflictCopy(const std::string& name) { return !ConflictCopy(name).empty(); }

void Reset() {
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);
    std::filesystem::create_directories(AppDir(), ec);
    LocalStorage::Init(g_root.string() + "/");
}

// A local save absent from the cloud listing is deleted, but only after a
// copy lands under conflicts/ -- this is the user's save data.
void TestStaleBlobRemovedButPreserved() {
    Reset();
    auto save = AppDir() / "save01.sav";
    WriteFile(save, "progress-42");
    CHECK(!HasConflictCopy("save01.sav"));

    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {"other.sav"}, g_root.string() + "/");

    CHECK(!std::filesystem::exists(save));
    auto copy = ConflictCopy("save01.sav");
    CHECK(!copy.empty());
    CHECK(ReadFile(copy) == "progress-42");
}

// A failed preservation must abort the delete: losing the save is worse than
// carrying a stale blob to the next sync.
void TestRemovalAbortedWhenPreservationFails() {
    Reset();
    auto save = AppDir() / "save03.sav";
    WriteFile(save, "keep-me");
    // A regular file where the conflicts tree belongs makes every copy fail.
    WriteFile(g_root / "conflicts" / "4242", "not a directory");

    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {"other.sav"}, g_root.string() + "/");

    CHECK(std::filesystem::exists(save));
    CHECK(ReadFile(save) == "keep-me");
}

void TestCloudBlobKept() {
    Reset();
    auto save = AppDir() / "save01.sav";
    WriteFile(save, "progress-42");

    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {"save01.sav"}, g_root.string() + "/");

    CHECK(std::filesystem::exists(save));
    CHECK(ReadFile(save) == "progress-42");
    CHECK(!HasConflictCopy("save01.sav"));
}

// Internal metadata drives sync state; deleting it would corrupt the app.
void TestReservedFilesKept() {
    Reset();
    const char* reserved[] = {"cn.cloudredirect", "file_tokens.cloudredirect",
                              "root_token.cloudredirect", "deleted.cloudredirect"};
    for (const char* name : reserved) WriteFile(AppDir() / name, "{}");

    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {}, g_root.string() + "/");

    for (const char* name : reserved) {
        CHECK(std::filesystem::exists(AppDir() / name));
        CHECK(!HasConflictCopy(name));
    }
}

void TestStaleBlobInSubdirRemoved() {
    Reset();
    auto nested = AppDir() / "slot1" / "deep" / "save02.sav";
    WriteFile(nested, "x");

    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {"save01.sav"}, g_root.string() + "/");

    CHECK(!std::filesystem::exists(nested));
    CHECK(HasConflictCopy("save02.sav"));
}

void TestMissingAppDirIsNoop() {
    Reset();
    std::filesystem::remove_all(AppDir());
    CloudStorage::RemoveLocalBlobsNotInCloud(kAccount, kApp, {}, g_root.string() + "/");
    CHECK(!std::filesystem::exists(AppDir()));
}

} // namespace

int main() {
    g_root = std::filesystem::temp_directory_path() / "cr_cloud_storage_staging_tests";

    TestStaleBlobRemovedButPreserved();
    TestCloudBlobKept();
    TestReservedFilesKept();
    TestStaleBlobInSubdirRemoved();
    TestRemovalAbortedWhenPreservationFails();
    TestMissingAppDirIsNoop();

    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);

    if (g_failures == 0) {
        std::printf("cloud_storage_staging_tests: all tests passed\n");
        return 0;
    }
    std::printf("cloud_storage_staging_tests: %d failure(s)\n", g_failures);
    return 1;
}

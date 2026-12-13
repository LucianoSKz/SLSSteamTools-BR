// Legacy metadata sweeps (legacy_metadata_cleanup.cpp) against temp
// filesystem trees. The implementation is the REAL one; only Log is faked.
#include "legacy_metadata_cleanup.h"
#include "cloud_metadata_paths.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace Log {
void Write(const char*, ...) {}
}

namespace {

namespace fs = std::filesystem;
using namespace LegacyMetadataCleanup;

fs::path g_root;

void WriteText(const fs::path& p, const std::string& s) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary);
    f << s;
}

bool Exists(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

void ResetRoot(const char* name) {
    std::error_code ec;
    g_root = fs::temp_directory_path() / ("cr_legacy_" + std::string(name));
    fs::remove_all(g_root, ec);
    fs::create_directories(g_root, ec);
}

void Cleanup() {
    std::error_code ec;
    fs::remove_all(g_root, ec);
}

// Legacy bins are removed from the blob cache only when the canonical
// .cloudredirect/ sibling exists; symlink legs are refused.
void TestPruneLocalBlobCache() {
    ResetRoot("blobcache");
    auto storage = g_root / "storage";
    // 777: legacy + canonical -> removed.
    WriteText(storage / "4242" / "777" / "Playtime.bin", "old");
    WriteText(storage / "4242" / "777" / ".cloudredirect" / "Playtime.bin", "new");
    // 888: legacy only (no canonical sibling) -> kept (never delete the only copy).
    WriteText(storage / "4242" / "888" / "Playtime.bin", "only");
    // 999: legacy is a symlink -> refused even though canonical exists.
    WriteText(storage / "4242" / "999" / ".cloudredirect" / "UserGameStats.bin", "canon");
    WriteText(storage / "4242" / "999" / "target.bin", "t");
    std::error_code ec;
    fs::create_symlink(storage / "4242" / "999" / "target.bin",
                       storage / "4242" / "999" / "UserGameStats.bin", ec);
    CHECK0(!ec);
    // Non-numeric account dir is ignored entirely.
    WriteText(storage / "abc" / "777" / "Playtime.bin", "old");
    WriteText(storage / "abc" / "777" / ".cloudredirect" / "Playtime.bin", "new");

    auto stats = PruneLocalBlobCache(g_root.string());
    CHECK0(stats.filesRemoved == 1);
    CHECK0(stats.errors == 0);
    CHECK0(!Exists(storage / "4242" / "777" / "Playtime.bin"));
    CHECK0(Exists(storage / "4242" / "777" / ".cloudredirect" / "Playtime.bin"));
    CHECK0(Exists(storage / "4242" / "888" / "Playtime.bin"));
    CHECK0(Exists(storage / "4242" / "999" / "UserGameStats.bin"));
    CHECK0(Exists(storage / "abc" / "777" / "Playtime.bin"));

    auto empty = PruneLocalBlobCache("");
    CHECK0(empty.filesRemoved == 0 && empty.errors == 0);
    Cleanup();
}

// *.dat metadata is removed once the canonical sibling exists. The deleted.*/
// pair is special: both go only when the canonical tombstone targets nothing
// but obsolete internal metadata.
void TestPruneLocalLegacyAppMetadata() {
    ResetRoot("appmeta");
    auto storage = g_root / "storage";
    auto app = [&](const char* id) { return storage / "4242" / id; };

    WriteText(app("777") / "cn.cloudredirect", "1");
    WriteText(app("777") / "cn.dat", "1");
    WriteText(app("888") / "manifest.dat", "1");                     // no canonical: kept
    WriteText(app("999") / "root_token.cloudredirect", "tok\n");
    WriteText(app("999") / "root_token.dat", "tok\n");
    WriteText(app("555") / "deleted.cloudredirect", ".cloudredirect/Playtime.bin\n");
    WriteText(app("555") / "deleted.dat", ".cloudredirect/Playtime.bin\n");
    WriteText(app("666") / "deleted.cloudredirect", "save01.sav\n"); // live target: kept
    WriteText(app("666") / "deleted.dat", "save01.sav\n");

    auto stats = PruneLocalLegacyAppMetadata(g_root.string());
    CHECK0(stats.filesRemoved == 4); // cn.dat + root_token.dat + deleted pair
    CHECK0(stats.errors == 0);
    CHECK0(!Exists(app("777") / "cn.dat"));
    CHECK0(Exists(app("888") / "manifest.dat"));
    CHECK0(!Exists(app("999") / "root_token.dat"));
    CHECK0(!Exists(app("555") / "deleted.cloudredirect"));
    CHECK0(!Exists(app("555") / "deleted.dat"));
    CHECK0(Exists(app("666") / "deleted.cloudredirect"));
    CHECK0(Exists(app("666") / "deleted.dat"));
    Cleanup();
}

// Steam userdata sweep: legacy bins, stale .cloudredirect dirs and scrubbed
// metadata names inside remote/; user saves survive; a symlinked
// .cloudredirect is unlinked without following it.
void TestPruneSteamUserdata() {
    ResetRoot("userdata");
    auto steam = g_root / "steam";
    auto remote = steam / "userdata" / "4242" / "777" / "remote";
    WriteText(remote / "Playtime.bin", "x");
    WriteText(remote / "UserGameStats.bin", "x");
    WriteText(remote / ".cloudredirect" / "inner.bin", "x");
    WriteText(remote / "cn.dat", "x");
    WriteText(remote / "manifest.cloudredirect", "x");
    WriteText(remote / "custom.cloudredirect", "x");
    WriteText(remote / "save01.sav", "keep");
    // Non-numeric account dir skipped.
    WriteText(steam / "userdata" / "abc" / "777" / "remote" / "Playtime.bin", "keep");

    auto stats = PruneSteamUserdata(steam.string());
    // 2 top bins + 1 inner file + 3 scrubbed names = 6 files, 1 dir.
    CHECK0(stats.filesRemoved == 6);
    CHECK0(stats.dirsRemoved == 1);
    CHECK0(stats.errors == 0);
    CHECK0(!Exists(remote / ".cloudredirect"));
    CHECK0(Exists(remote / "save01.sav"));
    CHECK0(Exists(steam / "userdata" / "abc" / "777" / "remote" / "Playtime.bin"));
    Cleanup();

    // Symlinked .cloudredirect: unlink only, target untouched.
    ResetRoot("userdatasymlink");
    steam = g_root / "steam";
    remote = steam / "userdata" / "4242" / "777" / "remote";
    auto victim = g_root / "victim";
    WriteText(victim / "sentinel.txt", "keep");
    std::error_code ec;
    fs::create_directories(remote, ec);
    fs::create_directory_symlink(victim, remote / ".cloudredirect", ec);
    CHECK0(!ec);

    auto symStats = PruneSteamUserdata(steam.string());
    CHECK0(symStats.dirsRemoved == 1);
    CHECK0(symStats.filesRemoved == 0);
    CHECK0(!Exists(remote / ".cloudredirect"));
    CHECK0(Exists(victim / "sentinel.txt"));

    auto empty = PruneSteamUserdata("");
    CHECK0(empty.filesRemoved == 0 && empty.errors == 0);
    Cleanup();
}

// AutoCloud pollution roots: only the two legacy bins inside .cloudredirect/
// are removed; the dir goes only when empty; symlinks are never followed.
void TestPruneAutoCloudPollutionRoots() {
    ResetRoot("pollution");
    auto r1 = g_root / "r1";
    WriteText(r1 / ".cloudredirect" / "Playtime.bin", "x");
    WriteText(r1 / ".cloudredirect" / "UserGameStats.bin", "x");
    WriteText(r1 / ".cloudredirect" / "keep.txt", "keep");
    auto r2 = g_root / "r2";
    WriteText(r2 / ".cloudredirect" / "Playtime.bin", "x");

    auto r3 = g_root / "r3";
    auto victim = g_root / "victim";
    WriteText(victim / "sentinel.txt", "keep");
    std::error_code ec;
    fs::create_directories(r3, ec);
    fs::create_directory_symlink(victim, r3 / ".cloudredirect", ec);
    CHECK0(!ec);

    auto r4 = g_root / "r4";
    WriteText(r4 / ".cloudredirect" / "placeholder", "x");
    fs::create_symlink(r1 / ".cloudredirect" / "keep.txt",
                       r4 / ".cloudredirect" / "Playtime.bin", ec);
    CHECK0(!ec);

    auto stats = PruneAutoCloudPollutionRoots(
        {r1.string(), r2.string(), r3.string(), r4.string(),
         (g_root / "missing").string()});
    // r1: 2 files (dir kept via keep.txt). r2: 1 file + empty dir. r3: unlink.
    CHECK0(stats.filesRemoved == 3);
    CHECK0(stats.dirsRemoved == 2);
    CHECK0(stats.errors == 0);
    CHECK0(!Exists(r1 / ".cloudredirect" / "Playtime.bin"));
    CHECK0(Exists(r1 / ".cloudredirect" / "keep.txt"));
    CHECK0(Exists(r1 / ".cloudredirect"));
    CHECK0(!Exists(r2 / ".cloudredirect"));
    CHECK0(!Exists(r3 / ".cloudredirect"));
    CHECK0(Exists(victim / "sentinel.txt"));
    CHECK0(Exists(r4 / ".cloudredirect" / "Playtime.bin")); // symlink victim refused

    auto empty = PruneAutoCloudPollutionRoots({});
    CHECK0(empty.filesRemoved == 0 && empty.errors == 0);
    Cleanup();
}

// Pure classifier over a complete cloud listing.
void TestClassifyLegacyCloudBlobs() {
    const std::string sha(40, 'a');
    auto out = ClassifyLegacyCloudBlobsToDelete({
        "4242/777/blobs/Playtime.bin",
        "4242/777/blobs/.cloudredirect/UserGameStats.bin",
        "4242/777/blobs/save.sav/" + sha,
        "4242/777/blobs/save.sav",
        "4242/777/state.cloudredirect",
        "4242/777/blobs/",
        "4242/777/blobs/Playtime.bin.bak",
    });
    CHECK0(out.size() == 2);
    if (out.size() == 2) {
        CHECK0(out[0] == "4242/777/blobs/Playtime.bin");
        CHECK0(out[1] == "4242/777/blobs/.cloudredirect/UserGameStats.bin");
    }
    CHECK0(ClassifyLegacyCloudBlobsToDelete({}).empty());
}

} // namespace

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
    if (run("TestPruneLocalBlobCache")) TestPruneLocalBlobCache();
    if (run("TestPruneLocalLegacyAppMetadata")) TestPruneLocalLegacyAppMetadata();
    if (run("TestPruneSteamUserdata")) TestPruneSteamUserdata();
    if (run("TestPruneAutoCloudPollutionRoots")) TestPruneAutoCloudPollutionRoots();
    if (run("TestClassifyLegacyCloudBlobs")) TestClassifyLegacyCloudBlobs();

    if (g_failures == 0) { std::printf("legacy_cleanup_tests: all tests passed\n"); return 0; }
    std::printf("legacy_cleanup_tests: %d failure(s)\n", g_failures);
    return 1;
}

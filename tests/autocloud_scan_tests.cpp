// autocloud_scan.cpp against a fabricated appinfo.vdf + real temp Steam tree.
// The binary KV appinfo format is fully determined here (magic, records,
// string table) so GetRules/GetFileList/IsAppInstalled run the REAL code.
#include "autocloud_scan.h"
#include "autocloud_util.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// Fakes only at the edges (same set as the other suites).
namespace Log { void Write(const char*, ...) {} }
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned) {}

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)
#define CHECK(cond, fmt, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #cond); std::printf(fmt, ##__VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)

namespace {

// ---------- binary appinfo writer ----------
struct StrTab {
    std::vector<std::string> strs;
    uint32_t idx(const std::string& s) {
        for (size_t i = 0; i < strs.size(); ++i) if (strs[i] == s) return (uint32_t)i;
        strs.push_back(s);
        return (uint32_t)(strs.size() - 1);
    }
};

void PutU32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(v & 0xFF); b.push_back((v >> 8) & 0xFF);
    b.push_back((v >> 16) & 0xFF); b.push_back((v >> 24) & 0xFF);
}
void PutI32(std::vector<uint8_t>& b, int32_t v) { PutU32(b, (uint32_t)v); }
void PutStr(std::vector<uint8_t>& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
    b.push_back(0);
}
void KvSection(std::vector<uint8_t>& b, StrTab& st, const std::string& key,
               const std::vector<uint8_t>& children) {
    b.push_back(0x00); PutU32(b, st.idx(key));
    b.insert(b.end(), children.begin(), children.end());
    b.push_back(0x08);
}
void KvString(std::vector<uint8_t>& b, StrTab& st, const std::string& key, const std::string& val) {
    b.push_back(0x01); PutU32(b, st.idx(key)); PutStr(b, val);
}
void KvInt(std::vector<uint8_t>& b, StrTab& st, const std::string& key, int32_t val) {
    b.push_back(0x02); PutU32(b, st.idx(key)); PutI32(b, val);
}

// One savefiles entry: {root, path, pattern, recursive, platforms:[...]}
std::vector<uint8_t> RuleEntry(StrTab& st, const std::string& root, const std::string& path,
                               const std::string& pattern, bool recursive,
                               const std::vector<std::string>& platforms) {
    std::vector<uint8_t> inner;
    KvString(inner, st, "root", root);
    KvString(inner, st, "path", path);
    KvString(inner, st, "pattern", pattern);
    KvInt(inner, st, "recursive", recursive ? 1 : 0);
    if (!platforms.empty()) {
        std::vector<uint8_t> plats;
        for (const auto& p : platforms) KvString(plats, st, p, p);
        KvSection(inner, st, "platforms", plats);
    }
    std::vector<uint8_t> entry;
    KvSection(entry, st, "0", inner);
    return entry;
}

// Build a complete appinfo.vdf blob for one app with the given rules.
std::vector<uint8_t> BuildAppInfo(uint32_t appId, const std::string& appName,
                                  const std::vector<std::vector<uint8_t>>& ruleEntries, StrTab& st) {
    std::vector<uint8_t> savefiles;
    for (const auto& e : ruleEntries) savefiles.insert(savefiles.end(), e.begin(), e.end());
    std::vector<uint8_t> ufs;
    KvSection(ufs, st, "savefiles", savefiles);
    std::vector<uint8_t> commonBody;
    KvString(commonBody, st, "name", appName);
    std::vector<uint8_t> appinfoBody;
    KvSection(appinfoBody, st, "common", commonBody);
    KvSection(appinfoBody, st, "ufs", ufs);
    std::vector<uint8_t> kv;
    KvSection(kv, st, "appinfo", appinfoBody);
    kv.push_back(0x08);

    // Record: appid(u32) size(u32) [56B opaque header] kv. Total size field
    // covers everything after the size field (per parser: offset+size).
    std::vector<uint8_t> record;
    PutU32(record, appId);
    uint32_t recSize = (uint32_t)(60 + kv.size()); // size = opaque header (60B) + KV
    PutU32(record, recSize);
    record.insert(record.end(), 60, 0);
    record.insert(record.end(), kv.begin(), kv.end());

    std::vector<uint8_t> out;
    PutU32(out, 0x07564429); // magic
    PutU32(out, 1);          // universe
    uint64_t stringOffset = 16 + record.size();
    PutU32(out, (uint32_t)(stringOffset & 0xFFFFFFFFu));
    PutU32(out, (uint32_t)(stringOffset >> 32));
    out.insert(out.end(), record.begin(), record.end());
    PutU32(out, (uint32_t)st.strs.size());
    for (const auto& s : st.strs) PutStr(out, s);
    return out;
}

void WriteFile(const fs::path& p, const std::vector<uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), (std::streamsize)data.size());
}
void WriteText(const fs::path& p, const std::string& s) {
    WriteFile(p, std::vector<uint8_t>(s.begin(), s.end()));
}

void ResetTree(); // fwd: defined below the builders

std::string g_tmp;
std::string Steam() { return g_tmp + "/steam"; }
void PlantLibrary(const std::string& libRel, uint32_t appId) {
    WriteText(fs::path(Steam()) / libRel / "steamapps" / ("appmanifest_" + std::to_string(appId) + ".acf"),
              "\"AppState\"\n{\n\t\t\"installdir\"\t\t\"TestGame\"\n}\n");
}

// ---------- tests ----------
void TestIsAppInstalled() {
    ResetTree();
    CHECK0(!AutoCloudScan::IsAppInstalled(Steam(), 777));
    PlantLibrary("", 777);
    CHECK0(AutoCloudScan::IsAppInstalled(Steam(), 777));
    CHECK0(!AutoCloudScan::IsAppInstalled(Steam(), 778));
    // Second library via libraryfolders.vdf (path with escaped backslashes).
    ResetTree();
    fs::path lib2 = fs::path(g_tmp) / "lib2";
    fs::create_directories(fs::path(Steam()) / "config");
    WriteText(fs::path(Steam()) / "config" / "libraryfolders.vdf",
              "\"libraryfolders\"\n{\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"" +
                  std::string(lib2.string()) + "\"\n\t}\n}\n");
    PlantLibrary("../lib2", 999);
    CHECK0(AutoCloudScan::IsAppInstalled(Steam(), 999));
    CHECK0(!AutoCloudScan::IsAppInstalled(Steam(), 777));
    CHECK0(!AutoCloudScan::IsAppInstalled("/nonexistent/steam", 777));
}

void TestNoAppInfoDegrades() {
    ResetTree();
    PlantLibrary("", 777);
    CHECK0(AutoCloudScan::GetRules(Steam(), 777).empty());
    CHECK0(AutoCloudScan::GetAppName(Steam(), 777).empty());
    CHECK0(AutoCloudScan::GetRootOverrides(Steam(), 777).empty());
    // Linux root-token dirs are HOME-based and populated regardless of appinfo;
    // the meaningful check is that no game-specific token leaks in.
    CHECK0(!AutoCloudScan::GetRootTokenDirectories(Steam(), 777).empty());
    auto scan = AutoCloudScan::GetFileList(Steam(), 4242, 777);
    CHECK0(scan.files.empty() && scan.complete && !scan.hasRules);
}

void TestRulesParsedFromAppInfo() {
    ResetTree();
    PlantLibrary("", 777);
    StrTab st;
    auto blob = BuildAppInfo(777, "Test Game", {
        RuleEntry(st, "WinAppDataLocal", "SaveGames", "*.sav", true, {"linux"}),
        RuleEntry(st, "GameInstall", "cfg", "*.ini", false, {}),
    }, st);
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", blob);

    CHECK0(AutoCloudScan::GetAppName(Steam(), 777) == "Test Game");
    auto rules = AutoCloudScan::GetRules(Steam(), 777);
    CHECK(rules.size() == 2, "rules=%zu expected 2", rules.size());
    if (rules.size() == 2) {
        // On Linux a WinAppDataLocal rule is remapped to its XDG equivalent;
        // cloudRoot keeps the wire form the rule declared.
        CHECK0(rules[0].root == "LinuxXdgDataHome");
        CHECK0(rules[0].cloudRoot == "WinAppDataLocal");
        CHECK0(rules[0].path == "SaveGames");
        CHECK0(rules[0].pattern == "*.sav");
        CHECK0(rules[0].recursive);
        CHECK0(rules[1].root == "GameInstall" && !rules[1].recursive);
        CHECK0(rules[1].platforms == 0xFFFFFFFFu); // absent platforms = all
    }
    CHECK0(AutoCloudScan::GetRules(Steam(), 888).empty()); // other app: no record
}

void TestFileListScansDisk() {
    ResetTree();
    PlantLibrary("", 777);
    StrTab st;
    auto blob = BuildAppInfo(777, "Test Game", {
        RuleEntry(st, "GameInstall", "saves", "*.sav", false, {"windows", "linux"}),
    }, st);
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", blob);

    // GameInstall root resolves under the library containing the app.
    fs::path gameDir = fs::path(Steam()) / "steamapps" / "common" / "TestGame";
    WriteText(gameDir / "saves" / "slot1.sav", "hello");
    WriteText(gameDir / "saves" / "slot2.sav", "world!");
    WriteText(gameDir / "saves" / "notes.txt", "ignore me");
    WriteText(gameDir / "saves" / "sub" / "deep.sav", "nested");

    auto scan = AutoCloudScan::GetFileList(Steam(), 4242, 777);
    CHECK0(scan.hasRules);
    CHECK(scan.files.size() == 2, "files=%zu expected 2 (non-recursive *.sav)", scan.files.size());
    for (const auto& f : scan.files) {
        CHECK0(f.size > 0);
        CHECK0(f.sha.size() == 20);
        CHECK0(f.rootToken == "%GameInstall%");
        bool okName = f.relativePath == "saves/slot1.sav" || f.relativePath == "saves/slot2.sav";
        CHECK(okName, "unexpected relativePath=%s", f.relativePath.c_str());
    }
    CHECK0(scan.ruleRootTokens.count("%GameInstall%") == 1);
}


void TestFileListRecursiveFindsNested() {
    ResetTree();
    PlantLibrary("", 777);
    StrTab st;
    auto blob = BuildAppInfo(777, "Test Game", {
        RuleEntry(st, "GameInstall", "saves", "*.sav", true, {"linux"}),
    }, st);
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", blob);
    fs::path gameDir = fs::path(Steam()) / "steamapps" / "common" / "TestGame";
    WriteText(gameDir / "saves" / "top.sav", "top");
    WriteText(gameDir / "saves" / "sub" / "deep.sav", "deep");
    WriteText(gameDir / "saves" / "sub" / "deeper" / "x.sav", "x");
    WriteText(gameDir / "saves" / "sub" / "note.txt", "no");
    auto scan = AutoCloudScan::GetFileList(Steam(), 4242, 777);
    CHECK(scan.files.size() == 3, "files=%zu expected 3 recursive", scan.files.size());
    bool hasTop = false, hasDeep = false, hasX = false;
    for (const auto& fe : scan.files) {
        hasTop  |= fe.relativePath == "saves/top.sav";
        hasDeep |= fe.relativePath == "saves/sub/deep.sav";
        hasX    |= fe.relativePath == "saves/sub/deeper/x.sav";
        CHECK0(fe.sha.size() == 20);
    }
    CHECK0(hasTop && hasDeep && hasX);
    CHECK0(scan.complete && !scan.hasRootCollision);
}

void TestFileListRootCollisionAborts() {
    ResetTree();
    PlantLibrary("", 777);
    // Two different roots whose cloud paths collide on saves/slot.sav:
    // GameInstall/saves and WinAppDataLocal-rooted path "saves" both claim it.
    // Linux remaps WinAppDataLocal to the XDG data dir, so plant there too.
    StrTab st;
    auto blob = BuildAppInfo(777, "Test Game", {
        RuleEntry(st, "GameInstall", "saves", "*.sav", false, {"linux"}),
        RuleEntry(st, "WinAppDataLocal", "saves", "*.sav", false, {"linux"}),
    }, st);
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", blob);
    fs::path gameDir = fs::path(Steam()) / "steamapps" / "common" / "TestGame";
    WriteText(gameDir / "saves" / "slot.sav", "game");
    const char* home = std::getenv("HOME");
    CHECK0(home && home[0]);
    if (home && home[0]) {
        WriteText(fs::path(home) / ".local" / "share" / "saves" / "slot.sav", "xdg");
    }
    auto scan = AutoCloudScan::GetFileList(Steam(), 4242, 777);
    CHECK0(scan.hasRootCollision);
    CHECK0(!scan.complete);
    CHECK0(scan.files.empty());
}

void TestCorruptAppInfoDegrades() {
    ResetTree();
    PlantLibrary("", 777);
    // Bad magic.
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", {0xDE, 0xAD, 0xBE, 0xEF, 1, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0});
    CHECK0(AutoCloudScan::GetRules(Steam(), 777).empty());
    auto scan = AutoCloudScan::GetFileList(Steam(), 4242, 777);
    CHECK0(scan.files.empty() && scan.complete);
    // Truncated mid-record.
    StrTab st;
    auto blob = BuildAppInfo(777, "Test Game", {RuleEntry(st, "GameInstall", "saves", "*.sav", false, {})}, st);
    blob.resize(blob.size() / 2);
    WriteFile(fs::path(Steam()) / "appcache" / "appinfo.vdf", blob);
    CHECK0(AutoCloudScan::GetRules(Steam(), 777).empty());
}

void ResetTree() {
    std::error_code ec;
    fs::remove_all(fs::path(Steam()), ec);
    fs::create_directories(fs::path(Steam()) / "steamapps", ec);
    fs::create_directories(fs::path(Steam()) / "appcache", ec);
}


} // namespace

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
    std::filesystem::path base = std::filesystem::temp_directory_path() / "autocloudXXXXXX";
    std::string tmplStr = base.string();
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (!mkdtemp(tmpl.data())) { std::printf("mkdtemp failed\n"); return 2; }
    g_tmp = std::string(tmpl.data());

    if (run("TestIsAppInstalled")) TestIsAppInstalled();
    if (run("TestNoAppInfoDegrades")) TestNoAppInfoDegrades();
    if (run("TestRulesParsedFromAppInfo")) TestRulesParsedFromAppInfo();
    if (run("TestFileListScansDisk")) TestFileListScansDisk();
    if (run("TestFileListRecursiveFindsNested")) TestFileListRecursiveFindsNested();
    if (run("TestFileListRootCollisionAborts")) TestFileListRootCollisionAborts();
    if (run("TestCorruptAppInfoDegrades")) TestCorruptAppInfoDegrades();

    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    if (g_failures == 0) { std::printf("autocloud_scan_tests: all tests passed\n"); return 0; }
    std::printf("autocloud_scan_tests: %d failure(s)\n", g_failures);
    return 1;
}

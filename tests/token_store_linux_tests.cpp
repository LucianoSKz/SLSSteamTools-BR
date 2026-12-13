// token_store_linux_tests.cpp -- LinuxTokenStore file fallback. Test env has
// no Secret Service (and no D-Bus session), so Read/Write exercise the 0600
// plaintext file path, including its error branches.
#include "cloud_provider_base.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>

namespace Log { void Write(const char*, ...) {} }
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; } } while (0)

static std::filesystem::path g_base;

int main() {
    namespace fs = std::filesystem;
    g_base = fs::temp_directory_path() / "cr_tokenstore_linux";
    std::error_code ec;
    fs::remove_all(g_base, ec);
    fs::create_directories(g_base, ec);

    auto store = CreateTokenStore();
    CHECK(store != nullptr);
    if (!store) return 1;
    // Encryption availability depends on the host Secret Service; the
    // round-trip below must work through whichever backend is active.
    (void)store->IsEncryptionAvailable();

    // Round-trip + 0600 perms + parent creation.
    std::string path = (g_base / "deep" / "nested" / "google_4242.json").string();
    CHECK(store->Write(path, "{\"refresh_token\":\"abc\"}"));
    CHECK(store->Read(path) == "{\"refresh_token\":\"abc\"}");
    struct stat st {};
    CHECK(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    // Overwrite.
    CHECK(store->Write(path, "{\"refresh_token\":\"xyz\"}"));
    CHECK(store->Read(path) == "{\"refresh_token\":\"xyz\"}");

    // Missing file -> empty (no crash).
    CHECK(store->Read((g_base / "nope.json").string()).empty());

    // Directory path -> empty (not a regular file).
    CHECK(store->Read((g_base / "deep").string()).empty());

    // Empty file -> empty.
    std::string emptyPath = (g_base / "empty.json").string();
    { std::ofstream f(emptyPath); }
    CHECK(fs::exists(emptyPath));
    CHECK(store->Read(emptyPath).empty());

    std::cout << (g_failures ? "FAILED " : "PASSED ") << (g_checks - g_failures)
              << "/" << g_checks << " checks\n";
    fs::remove_all(g_base, ec);
    return g_failures ? 1 : 0;
}

#include "steam_prologue.h"

#include <cstdio>
#include <cstring>
#include <initializer_list>

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

namespace {

// 32 bytes of filler so pattern offsets past the match stay readable.
struct Code {
    uint8_t bytes[32];
    Code() { std::memset(bytes, 0x90, sizeof(bytes)); }
    void Put(size_t off, std::initializer_list<uint8_t> seq) {
        size_t i = off;
        for (uint8_t b : seq) bytes[i++] = b;
    }
    const uint8_t* data() const { return bytes; }
};

void TestX86_64Prologue() {
    Code c;
    if (sizeof(void*) != 8) return;
    c.Put(0, {0x85, 0xF6, 0x41, 0x54, 0x55, 0x48, 0x89, 0xFD,
              0x53, 0x89, 0xF3, 0x0F, 0x84});
    CHECK(VtableHook::MatchesCloudEnabledPrologue(c.data(), 30));
}

void TestPatternA() {
    Code c;
    c.Put(0, {0x55, 0x57, 0x56, 0x53, 0xE8});
    c.Put(9, {0x81, 0xC3, 0x00, 0x00, 0x00, 0x00});
    c.Put(15, {0x83, 0xEC, 0x0C});
    c.Put(18, {0x8B, 0x74, 0x24, 0x24});
    c.Put(22, {0x8B, 0x7C, 0x24, 0x20});
    CHECK(VtableHook::MatchesCloudEnabledPrologue(c.data(), 30));
}

void TestPatternB() {
    Code c;
    c.Put(0, {0x55, 0x89, 0xE5, 0x57, 0xE8});
    c.Put(9, {0x81, 0xC7, 0x00, 0x00, 0x00, 0x00});
    c.Put(15, {0x56, 0x53, 0x83, 0xEC});
    c.Put(20, {0x8B, 0x45, 0x0C});
    c.Put(23, {0x85, 0xC0, 0x0F, 0x84});
    CHECK(VtableHook::MatchesCloudEnabledPrologue(c.data(), 30));
}

// A wrong slot must never be hooked: mismatched tail, wrong jump opcode.
void TestNearMissesRejected() {
    Code c;
    c.Put(0, {0x55, 0x89, 0xE5, 0x57, 0xE8});
    c.Put(9, {0x81, 0xC7, 0x00, 0x00, 0x00, 0x00});
    c.Put(15, {0x56, 0x53, 0x83, 0xEC});
    c.Put(20, {0x8B, 0x45, 0x0C});
    c.Put(23, {0x85, 0xC0, 0x0F, 0x85});
    CHECK(!VtableHook::MatchesCloudEnabledPrologue(c.data(), 30));

    Code a = Code();
    a.Put(0, {0x55, 0x57, 0x56, 0x53, 0xE8});
    a.Put(9, {0x81, 0xC3, 0, 0, 0, 0});
    a.Put(15, {0x83, 0xEC, 0x10});
    a.Put(18, {0x8B, 0x74, 0x24, 0x24});
    a.Put(22, {0x8B, 0x7C, 0x24, 0x20});
    CHECK(!VtableHook::MatchesCloudEnabledPrologue(a.data(), 30));
}

void TestShortAndEmptyBuffers() {
    Code c;
    c.Put(0, {0x55, 0x89, 0xE5, 0x57, 0xE8});
    c.Put(9, {0x81, 0xC7, 0, 0, 0, 0});
    c.Put(15, {0x56, 0x53, 0x83, 0xEC});
    c.Put(20, {0x8B, 0x45, 0x0C});
    c.Put(23, {0x85, 0xC0, 0x0F, 0x84});
    CHECK(!VtableHook::MatchesCloudEnabledPrologue(c.data(), 26));
    CHECK(!VtableHook::MatchesCloudEnabledPrologue(c.data(), 0));
    CHECK(!VtableHook::MatchesCloudEnabledPrologue(nullptr, 30));
}

} // namespace

int main() {
    TestX86_64Prologue();
    TestPatternA();
    TestPatternB();
    TestNearMissesRejected();
    TestShortAndEmptyBuffers();

    if (g_failures == 0) {
        std::printf("steam_prologue_tests: all tests passed\n");
        return 0;
    }
    std::printf("steam_prologue_tests: %d failure(s)\n", g_failures);
    return 1;
}

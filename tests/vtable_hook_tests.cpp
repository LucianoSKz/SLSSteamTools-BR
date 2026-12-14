// vtable_hook_tests.cpp -- VtableHook scan/install against a fake
// steamclient.so (dlopened stub with synthetic RTTI + vtable layout).
// Negative paths run before the stub loads. Install tests run last because
// they mprotect the stub's data page read-only.
#include "vtable_hook.h"

#include <cstring>
#include <dlfcn.h>
#include <iostream>
#include <sys/mman.h>
#include <unistd.h>

namespace Log {
void Write(const char*, ...) {}
void Info(const char*, ...) {}
void Warn(const char*, ...) {}
void Error(const char*, ...) {}
void Debug(const char*, ...) {}
}
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

extern "C" {
int hook_BYieldingSend(void*, const char*, void*, void*, int*) { return 0; }
int hook_NotificationDirect(void*, const char*, void*, int*) { return 0; }
int hook_SyncSend2(void*, const char*, void*, unsigned int, void*, int*) { return 0; }
bool hook_IsCloudEnabledForApp(void*, unsigned int) { return false; }
}

static int g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; } } while (0)

#ifndef STEAMCLIENT_STUB_PATH
#define STEAMCLIENT_STUB_PATH "steamclient.so"
#endif

static void* sym(void* h, const char* name) { return dlsym(h, name); }

int main() {
    // --- negative: no steamclient.so mapped yet ---
    size_t size = 0;
    CHECK(VtableHook::FindSteamclient(size) == 0);
    CHECK(!VtableHook::RefreshRanges());

    // --- load fake module and populate layout ---
    void* h = dlopen(STEAMCLIENT_STUB_PATH, RTLD_NOW | RTLD_LOCAL);
    CHECK(h != nullptr);
    if (!h) { std::cerr << "dlopen failed: " << dlerror() << "\n"; return 1; }

    void* stubFn = sym(h, "stub_fn");
    char* nameT = (char*)sym(h, "g_rtti_transport");
    uintptr_t* tiT = (uintptr_t*)sym(h, "g_ti_transport");
    uintptr_t* vtT = (uintptr_t*)sym(h, "g_vt_transport");
    char* nameR = (char*)sym(h, "g_rtti_rs");
    uintptr_t* tiR = (uintptr_t*)sym(h, "g_ti_rs");
    uintptr_t* vtR = (uintptr_t*)sym(h, "g_vt_rs");
    uintptr_t* global = (uintptr_t*)sym(h, "g_global");
    unsigned char* prologue = (unsigned char*)sym(h, "g_prologue");
    CHECK(stubFn && nameT && tiT && vtT && nameR && tiR && vtR && global && prologue);
    if (!(stubFn && nameT && tiT && vtT && nameR && tiR && vtR && global && prologue))
        return 1;

    // Transport typeinfo + vtable: [offset-to-top=0, typeinfo, slots...]
    strcpy(nameT, "30CClientUnifiedServiceTransport");
    tiT[0] = 0x1111;
    tiT[1] = (uintptr_t)nameT;
    for (int i = 0; i < 16; ++i) vtT[i] = (uintptr_t)stubFn;
    vtT[0] = 0;
    vtT[1] = (uintptr_t)&tiT[0];

    // CUserRemoteStorage typeinfo + vtable (40 slots). Funcs slot 24 points
    // at the cloud-enabled prologue bytes (x86-64 pattern, steam_prologue.h).
    strcpy(nameR, "18CUserRemoteStorage");
    tiR[0] = 0x2222;
    tiR[1] = (uintptr_t)nameR;
    for (int i = 0; i < 40; ++i) vtR[i] = (uintptr_t)stubFn;
    vtR[0] = 0;
    vtR[1] = (uintptr_t)&tiR[0];
    const unsigned char kPrologue[] = {0x85, 0xF6, 0x41, 0x54, 0x55, 0x48, 0x89, 0xFD,
                                       0x53, 0x89, 0xF3, 0x0F, 0x84};
    memset(prologue, 0, 64);
    memcpy(prologue, kPrologue, sizeof(kPrologue));
    vtR[2 + 24] = (uintptr_t)prologue;

    // Default-instance global: first word = vtable funcs, then two zero words.
    global[0] = (uintptr_t)&vtT[2];
    global[1] = 0;
    global[2] = 0;
    global[3] = 0x3333;

    // --- module discovery ---
    uintptr_t base = VtableHook::FindSteamclient(size);
    CHECK(base != 0);
    CHECK(size > 0);
    CHECK(VtableHook::RefreshRanges());
    if (!base) return 1;

    // --- RTTI scans ---
    void** transportVt = VtableHook::FindTransportVtable(base, size);
    CHECK(transportVt == reinterpret_cast<void**>(&vtT[2]));

    uintptr_t outBase = 0;
    size_t outSize = 0;
    void** resolved = VtableHook::ResolveTransportVtable(outBase, outSize, 3, 1);
    CHECK(resolved == transportVt);
    CHECK(outBase == base);
    CHECK(outSize == size);

    CHECK(VtableHook::FindVtableByRTTIName("30CClientUnifiedServiceTransport", base, size) ==
          transportVt);
    CHECK(VtableHook::FindVtableByRTTIName("99NoSuchTypeName", base, size) == nullptr);

    void** rsVt = VtableHook::FindRemoteStorageVtable(base, size);
    CHECK(rsVt == reinterpret_cast<void**>(&vtR[2]));

    CHECK(VtableHook::FindGlobalWithVtable(transportVt, base, size) ==
          (void*)&global[0]);
    CHECK(VtableHook::FindGlobalWithVtable((void*)0x1234, base, size) == nullptr);

    // --- install guards: foreign vtable refused before any write ---
    static void* foreignVt[16];
    for (int i = 0; i < 16; ++i) foreignVt[i] = (void*)&main;
    VtableHook::VtableInfo finfo{};
    CHECK(!VtableHook::InstallHooks(foreignVt, finfo));
    VtableHook::CloudEnabledHookInfo fcinfo{};
    CHECK(!VtableHook::InstallCloudEnabledHook(foreignVt, fcinfo));

    // --- transport hook install/remove (last: mprotects stub data RO) ---
    VtableHook::VtableInfo info{};
    CHECK(VtableHook::InstallHooks(transportVt, info));
    CHECK(info.vtable == transportVt);
    CHECK(info.origSlot5 == stubFn);
    CHECK(info.origSlot7 == stubFn);
    CHECK(info.origSlot8 == stubFn);
    CHECK(transportVt[5] == (void*)&hook_BYieldingSend);
    CHECK(transportVt[7] == (void*)&hook_NotificationDirect);
    CHECK(transportVt[8] == (void*)&hook_SyncSend2);
    VtableHook::RemoveHooks(info);
    CHECK(transportVt[5] == stubFn);
    CHECK(transportVt[7] == stubFn);
    CHECK(transportVt[8] == stubFn);

    // RemoveHooks with empty info is a no-op.
    VtableHook::VtableInfo emptyInfo{};
    VtableHook::RemoveHooks(emptyInfo);

    // --- cloud-enabled hook install/remove ---
    VtableHook::CloudEnabledHookInfo cinfo{};
    CHECK(VtableHook::InstallCloudEnabledHook(rsVt, cinfo));
    CHECK(cinfo.slotIndex == 24);
    CHECK(cinfo.origSlot == (void*)prologue);
    CHECK(rsVt[24] == (void*)&hook_IsCloudEnabledForApp);
    VtableHook::RemoveCloudEnabledHook(cinfo);
    CHECK(rsVt[24] == (void*)prologue);
    VtableHook::CloudEnabledHookInfo emptyC{};
    VtableHook::RemoveCloudEnabledHook(emptyC);

    // Install/remove left the stub's data page read-only; the DSO's own
    // destructors fault on a RO page at exit. Hand RW back.
    {
        long ps = sysconf(_SC_PAGESIZE);
        uintptr_t page = (uintptr_t)&vtT[0] & ~(uintptr_t)(ps - 1);
        mprotect((void*)page, (size_t)(2 * ps), PROT_READ | PROT_WRITE);
        uintptr_t page2 = (uintptr_t)&vtR[0] & ~(uintptr_t)(ps - 1);
        if (page2 != page) mprotect((void*)page2, (size_t)(2 * ps), PROT_READ | PROT_WRITE);
        uintptr_t page3 = (uintptr_t)&global[0] & ~(uintptr_t)(ps - 1);
        if (page3 != page && page3 != page2)
            mprotect((void*)page3, (size_t)(2 * ps), PROT_READ | PROT_WRITE);
    }

    std::cout << (g_failures ? "FAILED " : "PASSED ") << (g_checks - g_failures)
              << "/" << g_checks << " checks\n";
    return g_failures ? 1 : 0;
}

// steamclient_stub.cpp -- fake steamclient.so for vtable_hook_tests.
// The test dlopens it (filename matters: FindSteamclient matches
// "steamclient.so" in /proc/self/maps) and populates the globals below with
// a synthetic RTTI typeinfo + vtable layout for the scanner to find.

#include <cstdint>

extern "C" {

__attribute__((visibility("default"))) void stub_fn() {}

__attribute__((visibility("default"), aligned(8)))
char g_rtti_transport[48];

__attribute__((visibility("default"), aligned(8)))
uintptr_t g_ti_transport[2];

__attribute__((visibility("default"), aligned(8)))
uintptr_t g_vt_transport[16];

__attribute__((visibility("default"), aligned(8)))
char g_rtti_rs[32];

__attribute__((visibility("default"), aligned(8)))
uintptr_t g_ti_rs[2];

__attribute__((visibility("default"), aligned(8)))
uintptr_t g_vt_rs[40];

__attribute__((visibility("default"), aligned(8)))
uintptr_t g_global[4];

__attribute__((visibility("default"), aligned(8)))
unsigned char g_prologue[64];

} // extern "C"

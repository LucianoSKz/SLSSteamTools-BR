#include "live_playtime.h"
#include "crash_guard.h"
#include "stats_eligibility.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <queue>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace LivePlaytime {

// Resolved steamclient.so entry points (file offsets from IDA, base added at
// runtime; sig-scanned below).
//   writer:   (CUser*, Game** games, int count) -> syncTime
//   wrapper:  (CUser*, Response_msg*) -> calls writer (games/count from msg)
//   msg ctor: zeroes the CProtoBufMsg wrapper
//   msg init: allocates the inner MessageLite body in the wrapper
//   msg dtor: base CProtoBufMsg destructor
//   registry int write (CUser+off obj, 3, key, val)
//   CProtoBufMsg<...Response> typed wrapper vtable (RTTI-resolved below)
//   CPlayer_GetLastPlayedTimes_Response descriptor (RTTI-resolved below)
// 32-bit IDA anchors: sub_182F530 writer, sub_182F840 wrapper,
// sub_2AC91C0 ctor, sub_2ACA490 init, sub_2AC8970 dtor, off_2E15B4C vtable,
// off_2EA3FFC descriptor.
// x86-64 anchors: writer 0x1900FF0, handler 0x1913290 (ctor 0x269AB00,
// init 0x269C020, base dtor 0x2699550 via the wrapper D1 thunk).
using WriterFn  = int(*)(void* pUser, void* games, int count);
using MsgCtorFn = void(*)(void* self, int a2, int a3);
using MsgInitFn = void(*)(void* self);
using MsgDtorFn = void(*)(void* self);

static uintptr_t g_base = 0;
static ParseFromArrayFn g_parseFromArray = nullptr;
static MsgCtorFn  g_msgCtor = nullptr;
static MsgInitFn  g_msgInit = nullptr;
static MsgDtorFn  g_msgDtor = nullptr;
static uintptr_t  g_respWrapperVt = 0;
static uintptr_t  g_respDescriptor = 0;

#if defined(__x86_64__)
// Inner CPlayer_GetLastPlayedTimes_Response: games_ RepeatedPtrField count
// at +0x18, elements at +0x20. CProtoBufMsg wrapper: inner body slot at
// +0x38, allocation size 0x50. The games array skips one element-sized slot.
static constexpr size_t RESP_OFF_GAMES_COUNT = 0x18;
static constexpr size_t RESP_OFF_GAMES_ARRAY = 0x20;
static constexpr size_t WRAP_INNER_OFF       = 0x38;
static constexpr size_t WRAP_SIZE            = 0x50;
static constexpr size_t GAMES_SKIP           = 8;
#else
// Inner CPlayer_GetLastPlayedTimes_Response (32-bit): games array ptr @ +20,
// element count @ +12. CProtoBufMsg wrapper: inner body at wrapper[8].
static constexpr size_t RESP_OFF_GAMES_COUNT = 12;
static constexpr size_t RESP_OFF_GAMES_ARRAY = 20;
static constexpr size_t WRAP_INNER_OFF       = 32;
static constexpr size_t WRAP_SIZE            = 48;
static constexpr size_t GAMES_SKIP           = 4;
#endif

// Captured CUser pointer (recorded by the writer-entry detour).
static std::atomic<uintptr_t> g_pUser{0};

// Signature scan; PIC call/add displacements are wildcarded.
struct Sig { const uint8_t* bytes; const uint8_t* mask; size_t len; };

#if defined(__x86_64__)
// writer: push r15; push r14; push r13; push r12; push rbp; push rbx;
// sub rsp,0x38; mov rax,fs:0x28; mov [rsp+0x28],rax; xor eax,eax;
// test edx,edx; jle rel32
static const uint8_t kWriterB[] = {0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x55,0x53,0x48,0x83,0xEC,0x38,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x89,0x44,0x24,0x28,0x31,0xC0,0x85,0xD2,0x0F,0x8E,0,0,0,0};
static const uint8_t kWriterM[] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0};

// msg ctor (base CProtoBufMsg): push rbp; pxor xmm0,xmm0;
// or esi,0x80000000; mov r9d,1; push rbx; lea base_vtable,[rip+disp];
// mov rbx,rdi; xor r8d,r8d; sub rsp,8
static const uint8_t kCtorB[] = {0x55,0x66,0x0F,0xEF,0xC0,0x81,0xCE,0x00,0x00,0x00,0x80,0x41,0xB9,0x01,0x00,0x00,0x00,0x53,0x48,0x8D,0x05,0,0,0,0,0x48,0x89,0xFB,0x45,0x31,0xC0,0x48,0x83,0xEC,0x08};
static const uint8_t kCtorM[] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1};

// msg init (base CProtoBufMsg): push rbx; cmpq $0,0x38(%rdi); mov rbx,rdi;
// je rel8; lea rdx,[rip+disp]; mov esi,imm32; ...
static const uint8_t kInitB[] = {0x53,0x48,0x83,0x7F,0x38,0x00,0x48,0x89,0xFB,0x74,0,0x48,0x8D,0x15,0,0,0,0,0xBE,0,0,0,0,0x48};
static const uint8_t kInitM[] = {1,1,1,1,1,1,1,1,1,1,0,1,1,1,0,0,0,0,1,0,0,0,0,1};
#else
// writer sub_182F530:  E8 ?? ?? ?? ?? 05 ?? ?? ?? ?? 55 89 E5 57 56 53 83 EC 3C 8B 4D 10 89 45 D0 85 C9 0F 8E
static const uint8_t kWriterB[] = {0xE8,0,0,0,0, 0x05,0,0,0,0, 0x55,0x89,0xE5,0x57,0x56,0x53,0x83,0xEC,0x3C,0x8B,0x4D,0x10,0x89,0x45,0xD0,0x85,0xC9,0x0F,0x8E};
static const uint8_t kWriterM[] = {1,0,0,0,0, 1,0,0,0,0, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1};

// Wrapper sub_182F840 loads games@[a2+20]/count@[a2+12]; Apply() inlines those,
// so only the writer + message helpers are sig-scanned.

// msg ctor sub_2AC91C0: 57 56 53 8B 74 24 10 E8 ?? ?? ?? ?? 81 C3 ?? ?? ?? ?? 83 EC 08 C7 46 04 00 00 00 00
static const uint8_t kCtorB[] = {0x57,0x56,0x53,0x8B,0x74,0x24,0x10,0xE8,0,0,0,0,0x81,0xC3,0,0,0,0,0x83,0xEC,0x08,0xC7,0x46,0x04,0,0,0,0};
static const uint8_t kCtorM[] = {1,1,1,1,1,1,1,1,0,0,0,0,1,1,0,0,0,0,1,1,1,1,1,1,0,0,0,0};

// msg init sub_2ACA490: 56 53 E8 ?? ?? ?? ?? 81 C3 ?? ?? ?? ?? 83 EC 04 8B 74 24 10 8B 46 20 85 C0 74 22
static const uint8_t kInitB[] = {0x56,0x53,0xE8,0,0,0,0,0x81,0xC3,0,0,0,0,0x83,0xEC,0x04,0x8B,0x74,0x24,0x10,0x8B,0x46,0x20,0x85,0xC0,0x74,0x22};
static const uint8_t kInitM[] = {1,1,1,0,0,0,0,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,1};

// msg dtor sub_2AC8970: 57 56 E8 ?? ?? ?? ?? 81 C6 ?? ?? ?? ?? 53 8B 5C 24 10 8B 53 28
static const uint8_t kDtorB[] = {0x57,0x56,0xE8,0,0,0,0,0x81,0xC6,0,0,0,0,0x53,0x8B,0x5C,0x24,0x10,0x8B,0x53,0x28};
static const uint8_t kDtorM[] = {1,1,1,0,0,0,0,1,1,0,0,0,0,1,1,1,1,1,1,1,1};
#endif

struct MemRange { uintptr_t start; uintptr_t end; };

// The module span contains guard holes (---p) between segments, so every scan
// walks only the readable mappings; adjacent ones are merged into one range.
static std::vector<MemRange> ReadableRanges(uintptr_t base, size_t size) {
    std::vector<MemRange> ranges;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return ranges;
    const uintptr_t lo = base, hi = base + size;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        uintptr_t a = 0, b = 0;
        char perms[5] = {};
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &a, &b, perms) < 3) continue;
        if (perms[0] != 'r' || b <= lo || a >= hi) continue;
        a = std::max(a, lo);
        b = std::min(b, hi);
        if (!ranges.empty() && ranges.back().end == a) ranges.back().end = b;
        else ranges.push_back({a, b});
    }
    fclose(f);
    return ranges;
}

static void* ScanSig(const std::vector<MemRange>& ranges, const uint8_t* b, const uint8_t* m, size_t len) {
    for (const MemRange& r : ranges) {
        if (r.end - r.start < len) continue;
        const uint8_t* s = (const uint8_t*)r.start;
        const uint8_t* end = s + (r.end - r.start) - len;
        for (; s <= end; ++s) {
            bool ok = true;
            for (size_t i = 0; i < len; ++i)
                if (m[i] && s[i] != b[i]) { ok = false; break; }
            if (ok) return (void*)s;
        }
    }
    return nullptr;
}

// Crash guard: a layout mismatch in the parse/writer calls faults to SIGSEGV;
// convert it to a skipped update instead of a crash.

#if defined(__x86_64__)
// CUser-capture detour on the writer entry. SysV: rdi = CUser, intact until
// the prologue's first non-push instruction. Hook past an optional endbr64;
// the stolen push/sub bytes are position-independent. The trampoline saves
// rdi around the capture call (push rdi also aligns rsp for the call).
#else
// CUser-capture detour on the writer entry. Writer (__cdecl) prologue:
//   +0x00 call get_pc_thunk; +0x05 add eax,delta   (PIC)
//   +0x0A push ebp; +0x0B mov ebp,esp
//   +0x0D push edi; +0x0E push esi; +0x0F push ebx; +0x10 sub esp,0x3C
// Detour at +0x0D (frame established, a1=CUser at [ebp+8]); the stolen bytes are
// position-independent and run in the trampoline before resuming.
static constexpr size_t WRITER_PROLOGUE = 0x0D; // detour point offset
static constexpr size_t WRITER_STOLEN   = 6;    // 57 56 53 83 EC 3C
static constexpr size_t WRITER_RESUME   = WRITER_PROLOGUE + WRITER_STOLEN;
#endif

static std::atomic<bool> g_captureInstalled{false};
static uint8_t* g_writerStart = nullptr;
static uint8_t* g_hookPoint = nullptr;
static uint8_t  g_savedBytes[16];
static size_t   g_savedLen = 0;
static size_t   g_stolenLen = 0;
static uint8_t* g_trampoline = nullptr;

// Recorded on the writer's natural entry (32-bit: a1 at [ebp+8]; 64-bit: rdi).
extern "C" void LivePlaytime_CaptureUser(uintptr_t pUser) {
    if (pUser && !g_pUser.load(std::memory_order_acquire)) {
        g_pUser.store(pUser, std::memory_order_release);
        LOG("[Stats] Captured CUser=%p for live playtime updates", (void*)pUser);
    }
}

static bool MakeWritable(void* addr, size_t len) {
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)addr & ~(uintptr_t)(ps - 1);
    uintptr_t endA = (uintptr_t)addr + len;
    size_t pl = ((endA - page) + (ps - 1)) & ~(size_t)(ps - 1);
    return mprotect((void*)page, pl, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
}

// Trampoline: run the capture, execute the stolen prologue bytes, resume.
// 32-bit resumes via push/ret with ebp already established at the hook point.
static bool BuildTrampoline(uint8_t* hookPoint) {
    long ps = sysconf(_SC_PAGESIZE);
#if defined(__x86_64__)
    // Hint near the writer so the E9 patch at the hook point reaches us.
    uintptr_t hint = (uintptr_t)g_writerStart & ~(uintptr_t)(ps - 1);
    g_trampoline = (uint8_t*)mmap((void*)hint, ps, PROT_READ | PROT_WRITE | PROT_EXEC,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_trampoline == MAP_FAILED)
#endif
    g_trampoline = (uint8_t*)mmap(nullptr, ps, PROT_READ | PROT_WRITE | PROT_EXEC,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_trampoline == MAP_FAILED) { g_trampoline = nullptr; return false; }

    uint8_t* p = g_trampoline;
    auto emit = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto emit32 = [&](uint32_t v) { *p++=v&0xFF; *p++=(v>>8)&0xFF; *p++=(v>>16)&0xFF; *p++=(v>>24)&0xFF; };

#if defined(__x86_64__)
    auto emit64 = [&](uint64_t v) { for (int i = 0; i < 8; ++i) *p++ = (uint8_t)(v >> (8 * i)); };
    emit({0x57});                                    // push rdi (CUser)
    emit({0x48, 0xB8}); emit64((uint64_t)(uintptr_t)&LivePlaytime_CaptureUser); // movabs rax, hook
    emit({0xFF, 0xD0});                              // call rax
    emit({0x5F});                                    // pop rdi
    memcpy(p, hookPoint, g_stolenLen);
    p += g_stolenLen;
    uintptr_t resume = (uintptr_t)hookPoint + g_stolenLen;
    emit({0x48, 0xB8}); emit64((uint64_t)resume);    // movabs rax, resume
    emit({0xFF, 0xE0});                              // jmp rax
#else
    memcpy(p, hookPoint, g_stolenLen);  // stolen prologue insns
    p += g_stolenLen;

    emit({0x60});                                   // pushad
    emit({0xFF, 0x75, 0x08});                       // push dword [ebp+8]  (CUser)
    emit({0xB8}); emit32((uint32_t)(uintptr_t)&LivePlaytime_CaptureUser); // mov eax, hook
    emit({0xFF, 0xD0});                             // call eax
    emit({0x83, 0xC4, 0x04});                       // add esp, 4
    emit({0x61});                                   // popad

    uintptr_t resume = (uintptr_t)g_writerStart + WRITER_RESUME;
    emit({0x68}); emit32((uint32_t)resume);         // push resume
    emit({0xC3});                                   // ret
#endif
    return true;
}

// Resolve vtable and descriptor from RTTI + code analysis (survives Steam updates).
// 1. Find RTTI typestring for CProtoBufMsg<...Response> in .rodata
// 2. Scan .data.rel.ro for typeinfo (ptr to typestring right after vptr slot)
// 3. Scan .data.rel.ro for vtable header ({0, typeinfo_ptr}) -> vptr after header
// 4. Descriptor: slot whose value is the raw Response vptr. On x86-64 several
//    slots match (default instance among them), so also require a RIP-relative
//    lea referencing the slot in the image; exactly one survives.
static bool ResolveVtableAndDescriptor(const std::vector<MemRange>& ranges) {
    constexpr size_t kPtr = sizeof(void*);

    auto findString = [&](const char* needle, size_t len) -> uintptr_t {
        for (const MemRange& r : ranges) {
            if (r.end - r.start < len) continue;
            const uint8_t* last = (const uint8_t*)r.end - len;
            for (const uint8_t* p = (const uint8_t*)r.start; p <= last; ++p)
                if (memcmp(p, needle, len) == 0) return (uintptr_t)p;
        }
        return 0;
    };
    auto findTypeinfo = [&](uintptr_t nameAddr) -> uintptr_t {
        for (const MemRange& r : ranges) {
            const uint8_t* end = (const uint8_t*)r.end;
            for (const uint8_t* p = (const uint8_t*)r.start; p + kPtr <= end; p += kPtr)
                if (*(const uintptr_t*)p == nameAddr) return (uintptr_t)p - kPtr;
        }
        return 0;
    };
    auto findVtable = [&](uintptr_t tiAddr) -> uintptr_t {
        for (const MemRange& r : ranges) {
            const uint8_t* end = (const uint8_t*)r.end;
            for (const uint8_t* p = (const uint8_t*)r.start + kPtr; p + kPtr <= end; p += kPtr)
                if (*(const uintptr_t*)p == tiAddr && *(const uintptr_t*)(p - kPtr) == 0)
                    return (uintptr_t)p + kPtr;
        }
        return 0;
    };

    // Step 1-3: wrapper vtable via its RTTI name.
    static const char kRttiName[] = "12CProtoBufMsgI35CPlayer_GetLastPlayedTimes_ResponseE";
    uintptr_t nameAddr = findString(kRttiName, sizeof(kRttiName) - 1);
    if (!nameAddr) {
        LOG("[Stats] LivePlaytime: RTTI name string not found");
        return false;
    }
    uintptr_t tiAddr = findTypeinfo(nameAddr);
    if (!tiAddr) {
        LOG("[Stats] LivePlaytime: typeinfo not found for RTTI name at %p", (void*)nameAddr);
        return false;
    }
    uintptr_t vptr = findVtable(tiAddr);
    if (!vptr) {
        LOG("[Stats] LivePlaytime: vtable not found for typeinfo at %p", (void*)tiAddr);
        return false;
    }
    g_respWrapperVt = vptr;
    LOG("[Stats] LivePlaytime: RTTI-resolved vptr=%p (typeinfo=%p)", (void*)vptr, (void*)tiAddr);

    // Step 4: descriptor. The CProtoBufMsg wrapper stores [0]=wrapper_vptr,
    // [1]=descriptor. Resolve the raw Response class's vptr from its RTTI,
    // then find the slot holding it.
    static const char kRawRttiName[] = "35CPlayer_GetLastPlayedTimes_Response";
    uintptr_t rawNameAddr = 0;
    for (const MemRange& r : ranges) {
        if (r.end - r.start < sizeof(kRawRttiName) - 1) continue;
        const uint8_t* start = (const uint8_t*)r.start;
        const uint8_t* last = (const uint8_t*)r.end - (sizeof(kRawRttiName) - 1);
        for (const uint8_t* p = start; p <= last; ++p) {
            if (memcmp(p, kRawRttiName, sizeof(kRawRttiName) - 1) != 0) continue;
            // Distinguish from the CProtoBufMsg wrapper's RTTI
            if (p > start && *(p - 1) == 'I') continue; // "...I35CPlayer..." is the wrapper
            rawNameAddr = (uintptr_t)p;
            break;
        }
        if (rawNameAddr) break;
    }
    if (!rawNameAddr) {
        LOG("[Stats] LivePlaytime: raw Response RTTI name not found");
        return false;
    }
    uintptr_t rawTiAddr = findTypeinfo(rawNameAddr);
    if (!rawTiAddr) {
        LOG("[Stats] LivePlaytime: raw Response typeinfo not found");
        return false;
    }
    uintptr_t rawVptr = findVtable(rawTiAddr);
    if (!rawVptr) {
        LOG("[Stats] LivePlaytime: raw Response vtable not found");
        return false;
    }

    uintptr_t descAddr = 0;
#if defined(__x86_64__)
    // lea r64,[rip+disp32] referencing a candidate slot, anywhere in image.
    auto leaReferences = [&](uintptr_t target) {
        for (const MemRange& r : ranges) {
            if (r.end - r.start < 7) continue;
            const uint8_t* last = (const uint8_t*)r.end - 7;
            for (const uint8_t* p = (const uint8_t*)r.start; p <= last; ++p) {
                if ((p[0] & 0xF8) != 0x48 || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
                int32_t disp;
                memcpy(&disp, p + 3, 4);
                if ((uintptr_t)(p + 7 + disp) == target) return true;
            }
        }
        return false;
    };
    int survivors = 0;
    for (const MemRange& r : ranges) {
        const uint8_t* end = (const uint8_t*)r.end;
        for (const uint8_t* p = (const uint8_t*)r.start; p + kPtr <= end; p += kPtr) {
            if (*(const uintptr_t*)p != rawVptr) continue;
            if ((uintptr_t)p == rawVptr - kPtr) continue;  // vtable header slot itself
            if (!leaReferences((uintptr_t)p)) continue;
            descAddr = (uintptr_t)p;
            ++survivors;
        }
    }
    if (survivors != 1) {
        LOG("[Stats] LivePlaytime: descriptor slot ambiguous (%d survivors for raw vptr %p)",
            survivors, (void*)rawVptr);
        return false;
    }
#else
    for (const MemRange& r : ranges) {
        const uint8_t* end = (const uint8_t*)r.end;
        for (const uint8_t* p = (const uint8_t*)r.start; p + kPtr <= end; p += kPtr) {
            if (*(const uintptr_t*)p == rawVptr && (uintptr_t)p != rawVptr - kPtr) {
                descAddr = (uintptr_t)p;
                break;
            }
        }
        if (descAddr) break;
    }
#endif
    if (!descAddr) {
        LOG("[Stats] LivePlaytime: descriptor pointer not found for raw vptr %p", (void*)rawVptr);
        return false;
    }
    g_respDescriptor = descAddr;
    LOG("[Stats] LivePlaytime: RTTI-resolved descriptor=%p (rawVptr=%p)", (void*)descAddr, (void*)rawVptr);
    return true;
}

#if defined(__x86_64__)
// The wrapper's D1 thunk: lea wrapVt; mov %rax,(%rdi); jmp base_dtor.
// The base dtor is shared by every CProtoBufMsg instantiation (its prologue
// sig matches several), so resolve it through this instantiation's thunk.
static uintptr_t FindDtorViaThunk(const std::vector<MemRange>& ranges) {
    for (const MemRange& r : ranges) {
        if (r.end - r.start < 15) continue;
        const uint8_t* s = (const uint8_t*)r.start;
        const uint8_t* end = s + (r.end - r.start) - 15;
        for (const uint8_t* p = s; p <= end; ++p) {
            if ((p[0] & 0xF8) != 0x48 || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
            int32_t disp;
            memcpy(&disp, p + 3, 4);
            if ((uintptr_t)(p + 7 + disp) != g_respWrapperVt) continue;
            if (p[7] != 0x48 || p[8] != 0x89 || p[9] != 0x07 || p[10] != 0xE9) continue;
            int32_t rel;
            memcpy(&rel, p + 11, 4);
            return (uintptr_t)(p + 15 + rel);
        }
    }
    return 0;
}
#endif

bool Resolve(uintptr_t base, size_t size, ParseFromArrayFn parse) {
    g_base = base;
    g_parseFromArray = parse;
    const std::vector<MemRange> ranges = ReadableRanges(base, size);

    void* writer = ScanSig(ranges, kWriterB, kWriterM, sizeof(kWriterB));
    void* ctor   = ScanSig(ranges, kCtorB,   kCtorM,   sizeof(kCtorB));
    void* init   = ScanSig(ranges, kInitB,   kInitM,   sizeof(kInitB));
#if defined(__x86_64__)
    if (!writer || !ctor || !init) {
        LOG("[Stats] LivePlaytime: signature scan incomplete (writer=%p ctor=%p init=%p) -- live UI updates disabled",
            writer, ctor, init);
        return false;
    }

    g_writerStart = (uint8_t*)writer;
    g_msgCtor = (MsgCtorFn)ctor;
    g_msgInit = (MsgInitFn)init;

    if (!ResolveVtableAndDescriptor(ranges)) {
        LOG("[Stats] LivePlaytime: vtable/descriptor resolution failed -- live UI updates disabled");
        return false;
    }

    uintptr_t dtor = FindDtorViaThunk(ranges);
    if (!dtor) {
        LOG("[Stats] LivePlaytime: wrapper dtor thunk not found -- live UI updates disabled");
        return false;
    }
    g_msgDtor = (MsgDtorFn)dtor;
#else
    void* dtor   = ScanSig(ranges, kDtorB,   kDtorM,   sizeof(kDtorB));
    if (!writer || !ctor || !init || !dtor) {
        LOG("[Stats] LivePlaytime: signature scan incomplete (writer=%p ctor=%p init=%p dtor=%p) -- live UI updates disabled",
            writer, ctor, init, dtor);
        return false;
    }

    g_writerStart = (uint8_t*)writer;
    g_msgCtor = (MsgCtorFn)ctor;
    g_msgInit = (MsgInitFn)init;
    g_msgDtor = (MsgDtorFn)dtor;

    if (!ResolveVtableAndDescriptor(ranges)) {
        LOG("[Stats] LivePlaytime: vtable/descriptor resolution failed -- live UI updates disabled");
        return false;
    }
#endif

    LOG("[Stats] LivePlaytime resolved: writer=%p ctor=%p init=%p dtor=%p",
        writer, ctor, init, (void*)g_msgDtor);
    return true;
}

bool InstallUserCapture() {
    if (!g_writerStart) return false;
    bool expected = false;
    if (!g_captureInstalled.compare_exchange_strong(expected, true)) return true;

#if defined(__x86_64__)
    size_t hookOff = 0;
    if (g_writerStart[0] == 0xF3 && g_writerStart[1] == 0x0F &&
        g_writerStart[2] == 0x1E && g_writerStart[3] == 0xFA)
        hookOff = 4;  // endbr64: hook after it, rdi untouched by pushes
    g_hookPoint = g_writerStart + hookOff;
    size_t stolen = 0;
    while (stolen < 5) {
        uint8_t b0 = g_hookPoint[stolen];
        if (b0 == 0x41 && g_hookPoint[stolen + 1] >= 0x54 && g_hookPoint[stolen + 1] <= 0x57)
            stolen += 2;                       // push r12-r15
        else if (b0 >= 0x50 && b0 <= 0x57)
            stolen += 1;                       // push reg
        else if (b0 == 0x48 && g_hookPoint[stolen + 1] == 0x83 && g_hookPoint[stolen + 2] == 0xEC)
            stolen += 4;                       // sub rsp, imm8
        else {
            LOG("[Stats] LivePlaytime: unexpected writer prologue (byte %02x) -- capture disabled", b0);
            g_captureInstalled.store(false);
            return false;
        }
    }
    g_stolenLen = stolen;
#else
    g_hookPoint = g_writerStart + WRITER_PROLOGUE;
    g_stolenLen = WRITER_STOLEN;
#endif

    if (!BuildTrampoline(g_hookPoint)) {
        g_captureInstalled.store(false);
        return false;
    }
    g_savedLen = g_stolenLen;
    memcpy(g_savedBytes, g_hookPoint, g_savedLen);
    if (!MakeWritable(g_hookPoint, g_savedLen)) {
        g_captureInstalled.store(false);
        return false;
    }
    int64_t rel64 = (int64_t)((uintptr_t)g_trampoline) - ((uintptr_t)g_hookPoint + 5);
    if (rel64 < INT32_MIN || rel64 > INT32_MAX) {
        LOG("[Stats] LivePlaytime: trampoline out of rel32 range -- capture disabled");
        g_captureInstalled.store(false);
        return false;
    }
    int32_t rel = (int32_t)rel64;
    g_hookPoint[0] = 0xE9;
    memcpy(g_hookPoint + 1, &rel, 4);
    for (size_t i = 5; i < g_savedLen; ++i) g_hookPoint[i] = 0x90; // nop pad
    __builtin___clear_cache((char*)g_hookPoint, (char*)g_hookPoint + g_savedLen);
    LOG("[Stats] LivePlaytime CUser-capture detour installed at %p", g_hookPoint);
    return true;
}

void RemoveUserCapture() {
    if (!g_captureInstalled.load(std::memory_order_acquire)) return;
    if (g_hookPoint && MakeWritable(g_hookPoint, g_savedLen)) {
        memcpy(g_hookPoint, g_savedBytes, g_savedLen);
        __builtin___clear_cache((char*)g_hookPoint, (char*)g_hookPoint + g_savedLen);
    }
    g_captureInstalled.store(false, std::memory_order_release);
}

bool Ready() {
    return g_msgCtor && g_msgInit && g_msgDtor && g_parseFromArray &&
           g_pUser.load(std::memory_order_acquire) != 0;
}

void Apply(const std::vector<uint8_t>& respBody) {
    if (respBody.empty() || !Ready()) return;
    const auto eligible = StatsEligibility::FilterLastPlayed(respBody);
    if (eligible.empty()) return;
    void* pUser = (void*)g_pUser.load(std::memory_order_acquire);

    // CProtoBufMsg<CPlayer_GetLastPlayedTimes_Response> on the stack:
    // ctor zeroes it, [0]=typed vtable, [1]=descriptor, init allocates the
    // inner MessageLite body at WRAP_INNER_OFF.
    alignas(16) uint8_t wrapperBuf[WRAP_SIZE] = {0};
    void** wrapper = reinterpret_cast<void**>(wrapperBuf);

    CrashGuard guard;
    if (sigsetjmp(guard.Buf(), 1) != 0) {
        LOG("[Stats] LivePlaytime::Apply crashed in steamclient call -- skipped");
        return;
    }
    guard.Arm();

    g_msgCtor(wrapperBuf, 0, 0);
    wrapper[0] = (void*)g_respWrapperVt;
    wrapper[1] = (void*)g_respDescriptor;
    g_msgInit(wrapperBuf);

    void* inner = *(void**)(wrapperBuf + WRAP_INNER_OFF);
    if (!inner) {
        LOG("[Stats] LivePlaytime::Apply: inner body alloc failed");
        return;
    }

    if (!g_parseFromArray(inner, eligible.data(), (int)eligible.size())) {
        LOG("[Stats] LivePlaytime::Apply: ParseFromArray failed (%zu bytes)", respBody.size());
        wrapper[0] = (void*)g_respWrapperVt;
        g_msgDtor(wrapperBuf);
        return;
    }

    // writer(pUser, games, count): games array ptr at inner+ARRAY (one slot
    // skipped), count at inner+COUNT.
    const uint8_t* innerBytes = (const uint8_t*)inner;
    void* arrayBase = *(void* const*)(innerBytes + RESP_OFF_GAMES_ARRAY);
    int count       = *(const int*)(innerBytes + RESP_OFF_GAMES_COUNT);
    void* games     = arrayBase ? (void*)((uint8_t*)arrayBase + GAMES_SKIP) : nullptr;

    if (games && count > 0) {
        auto writer = (WriterFn)(g_writerStart);
        writer(pUser, games, count);
        LOG("[Stats] LivePlaytime::Apply: pushed %d game(s) to live client map", count);
    } else {
        LOG("[Stats] LivePlaytime::Apply: no games parsed (count=%d)", count);
    }

    wrapper[0] = (void*)g_respWrapperVt;
    g_msgDtor(wrapperBuf);
}

// -- Net-thread-safe queue ---------------------------------------------------
static std::queue<std::vector<uint8_t>> g_queue;
static std::mutex g_queueMutex;

void Queue(const std::vector<uint8_t>& respBody) {
    if (respBody.empty()) return;
    std::lock_guard<std::mutex> lock(g_queueMutex);
    g_queue.push(respBody);
}

void DrainOnNetThread() {
    if (!Ready()) return;
    std::vector<std::vector<uint8_t>> batch;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        while (!g_queue.empty()) {
            batch.push_back(std::move(g_queue.front()));
            g_queue.pop();
        }
    }
    for (auto& body : batch)
        Apply(body);
}

} // namespace LivePlaytime

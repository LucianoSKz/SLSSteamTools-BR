#pragma once
// Pure byte-pattern checks for steamclient.so vtable slots. Header-only and
// dependency-free so the patterns can be tested without a live module.

#include <cstddef>
#include <cstdint>

namespace VtableHook {

// True when `code` starts like CUserRemoteStorage::IsCloudEnabledForApp.
// Verifies only the prologue: callers must also check that the address belongs
// to steamclient.so, otherwise an unrelated method can match.
inline bool MatchesCloudEnabledPrologue(const uint8_t* p, size_t len) {
    if (!p || len < 27) return false;

#if defined(__x86_64__)
    // x86-64: appId is the second arg; null check sits in front of the prologue,
    // followed by the map lookup (unique across .text in the 2026-11 build).
    if (p[0] == 0x85 && p[1] == 0xF6 &&
        p[2] == 0x41 && p[3] == 0x54 &&
        p[4] == 0x55 && p[5] == 0x48 && p[6] == 0x89 && p[7] == 0xFD &&
        p[8] == 0x53 && p[9] == 0x89 && p[10] == 0xF3 &&
        p[11] == 0x0F && p[12] == 0x84)
        return true;
#endif

    // Pattern A (older builds): args passed via esp offsets
    //   +0:  55 57 56 53 E8 ?? ?? ?? ??  (push ebp/edi/esi/ebx + call PIC thunk)
    //   +9:  81 C3 ?? ?? ?? ??          (add ebx, imm32)
    //   +15: 83 EC 0C                   (sub esp, 0x0C)
    //   +18: 8B 74 24 24                (mov esi, [esp+0x24] - appId)
    //   +22: 8B 7C 24 20                (mov edi, [esp+0x20] - this)
    if (p[0] == 0x55 && p[1] == 0x57 && p[2] == 0x56 && p[3] == 0x53 && p[4] == 0xE8 &&
        p[15] == 0x83 && p[16] == 0xEC && p[17] == 0x0C &&
        p[18] == 0x8B && p[19] == 0x74 && p[20] == 0x24 && p[21] == 0x24 &&
        p[22] == 0x8B && p[23] == 0x7C && p[24] == 0x24 && p[25] == 0x20)
        return true;

    // Pattern B (May 2026+): esi/ebx pushed after PIC fixup, args via ebp
    //   +0:  55 89 E5 57 E8 ?? ?? ?? ??  (push ebp; mov ebp,esp; push edi; call PIC)
    //   +9:  81 C7/C3 ?? ?? ?? ??       (add edi/ebx, imm32)
    //   +15: 56 53                      (push esi; push ebx)
    //   +17: 83 EC                      (sub esp, imm8)
    //   +20: 8B 45 0C                   (mov eax, [ebp+0Ch] - appId arg)
    //   +23: 85 C0                      (test eax, eax - appId null check)
    //   +25: 0F 84                      (jz near - distinct from jnz in other methods)
    if (p[0] == 0x55 && p[1] == 0x89 && p[2] == 0xE5 && p[3] == 0x57 && p[4] == 0xE8 &&
        p[9] == 0x81 &&
        p[15] == 0x56 && p[16] == 0x53 &&
        p[17] == 0x83 && p[18] == 0xEC &&
        p[20] == 0x8B && p[21] == 0x45 && p[22] == 0x0C &&
        p[23] == 0x85 && p[24] == 0xC0 &&
        p[25] == 0x0F && p[26] == 0x84)
        return true;

    return false;
}

} // namespace VtableHook

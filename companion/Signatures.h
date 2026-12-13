#pragma once
// Code signatures the companion attaches to, shared with the reader's update check so the hooks
// and the check cannot drift. Every byte pattern is used by the companion exactly as written here.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "ServerOps.h"

namespace rtx::sig {

constexpr int kAny = -1;

// Displacements the signature bodies embed with open low bytes, at these offsets in the hit, and
// the compiled values the modules read with. A hit whose displacement differs from the compiled
// value is a MOVED field: the module reports it (boot record check lines) and reads the hit's value
// where it can.
inline constexpr std::size_t   kPlDisFieldAt = 3;          // player-display: mov rax,[rcx+field]
inline constexpr std::uint32_t kPlDisField = 0x1088;
inline constexpr std::size_t   kMenuInitLanguageAt = 35;   // menu-init: mov rdx,[rax+Language] (md::kLanguage)
inline constexpr std::size_t   kMenuClearEndAt = 10, kMenuClearBeginAt = 20;   // menu-clear: the targets vector end, then begin
inline constexpr std::uint32_t kMenuTargetsBegin = 0x1388, kMenuTargetsEnd = 0x1390;
inline constexpr std::size_t   kMenuSnapCounterAt = 3, kMenuSnapBaseAt = 10;   // menu-snap: inc qword [rcx+counter] ; lea reg,[rcx+base]
inline constexpr std::uint32_t kMenuSnapCounter = 0x21D0, kMenuSnapBase = 0x1AA0;
inline constexpr std::size_t   kMenuExecStatusAt = 15;     // menu-exec: cmp dword [rax+status],0x28 (md::kStatus)
inline constexpr std::size_t   kSoundSynthCtxAt = 23;      // sound-synth: mov rcx,[rcx+SoundCtx] (md::kSoundCtx)
inline constexpr std::uint32_t kMenuLeftClickSlot = 0x13E8; // the slot FindMenuAssign names on 951-1 (0x13E0 on 950-1)
inline std::uint32_t HitDisp(const unsigned char* hit, std::size_t at) { std::uint32_t d; std::memcpy(&d, hit + at, 4); return d; }

// The var push handlers pushvar (op 1495, kVarpBody) and pushvarbit (op 1564, kVarcBody): the same
// body up to the bucket load register. Both look the current instruction's constant up by the pc
// (state +0x24) in the script's constant map; the var id and domain sit in the constant's config.
inline constexpr unsigned char kVarpBody[] = {
    0x4C, 0x8B, 0x4A, 0x10, 0x48, 0x8B, 0xDA, 0x44, 0x0F, 0xB7, 0x42, 0x24, 0x33, 0xD2, 0x41, 0x8B,
    0xC0, 0x41, 0x8B, 0x49, 0x60, 0x4D, 0x8B, 0x51, 0x58, 0x48, 0xF7, 0xF1, 0x8B, 0xC2, 0x49, 0x8B,
    0x0C, 0xC2,
};
inline constexpr unsigned char kVarcBody[] = {
    0x4C, 0x8B, 0x4A, 0x10, 0x48, 0x8B, 0xDA, 0x44, 0x0F, 0xB7, 0x42, 0x24, 0x33, 0xD2, 0x41, 0x8B,
    0xC0, 0x41, 0x8B, 0x49, 0x60, 0x4D, 0x8B, 0x51, 0x58, 0x48, 0xF7, 0xF1, 0x8B, 0xC2, 0x49, 0x8B,
    0x04, 0xC2,
};

// cc_if_setdraggable: add dword [r9+0x10A0],-2 ; mov rbp,rcx ; mov eax,[r9+..]
inline constexpr unsigned char kCcDragBody[] = {
    0x41, 0x83, 0x81, 0xA0, 0x10, 0x00, 0x00, 0xFE, 0x48, 0x8B, 0xE9, 0x41, 0x8B, 0x81,
};

// NPC display: mov rax,[rcx] ; mov rdi,r9 ; mov rsi,r8 ; mov rbp,rdx ; mov rbx,rcx ; call [rax+0x110]
inline constexpr unsigned char kNpcDisBody[] = {
    0x48, 0x8B, 0x01, 0x49, 0x8B, 0xF9, 0x49, 0x8B, 0xF0, 0x48, 0x8B, 0xEA, 0x48, 0x8B, 0xD9, 0xFF,
    0x90, 0x10, 0x01, 0x00, 0x00,
};

// Actors standing still on one tile: the game draws one of them and marks the rest as not drawn, in
// two passes over the actors (count the ones at the tile's highest draw order, then mark all but
// one). Both open the same way: cmp [rbx+0x50],r8d ; jne ; cmp word [rbx+order],-1. The counting
// pass leaves on -1 (je rel32); the marking pass clears the actor's mark there (jne ; mov byte
// [rbx+mark],0). The two field offsets are open.
inline constexpr unsigned char kStackCount[] = {
    0x44, 0x39, 0x43, 0x50, 0x0F, 0x85, 0, 0, 0, 0, 0x66, 0x83, 0xBB, 0, 0, 0x00, 0x00, 0xFF, 0x0F, 0x84,
};
inline constexpr unsigned char kStackCountMask[] = {   // the actor's level position (byte 3) is open too
    1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 1, 1,
};
inline constexpr unsigned char kStackMark[] = {
    0x44, 0x39, 0x43, 0x50, 0x0F, 0x85, 0, 0, 0, 0, 0x66, 0x83, 0xBB, 0, 0, 0x00, 0x00, 0xFF, 0x75, 0, 0xC6, 0x83, 0, 0, 0x00, 0x00, 0x00,
};
inline constexpr unsigned char kStackMarkMask[] = {
    1, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 1, 0, 1, 1, 0, 0, 1, 1, 1,
};

// Player visibility: mov rax,[rcx+0x1088] ; mov rbp,r9. The actor field's low byte is open
// (0x1078 on 950-1; the bytes below are 950-1's).
inline constexpr unsigned char kPlDisBody[] = {
    0x48, 0x8B, 0x81, 0x78, 0x10, 0x00, 0x00, 0x49, 0x8B, 0xE9,
};
inline constexpr unsigned char kPlDisMask[] = {
    1, 1, 1, 0, 1, 1, 1, 1, 1, 1,
};

// Render thread: mov rax,[rcx+8] ; mov r15,rcx ; mov r14,[rip+..]. Present in the OpenGL client only.
// The scene switch is the short jne of `call [rax+..] ; test al,al ; jne ; cmp byte [reg+disp],r8 ;
// je far` in that function, landing right behind the je (SceneSwitch).
inline constexpr unsigned char kRenderBody[] = {
    0x48, 0x8B, 0x41, 0x08, 0x4C, 0x8B, 0xF9, 0x4C, 0x8B, 0x35,
};
// The offset of the scene switch's jne byte in the `n` bytes of the render function at `p`, -1 when
// the shape is not there exactly once.
inline int SceneSwitch(const unsigned char* p, std::size_t n) {
    int at = -1, hits = 0;
    for (std::size_t i = 6; i + 14 < n; ++i) {
        if (p[i] != 0x84 || p[i + 1] != 0xC0 || p[i + 2] != 0x75) continue;                        // test al,al ; jne short
        std::size_t k = i + 4;
        if ((p[k] & 0xF0) == 0x40) ++k;                                                           // cmp byte [reg+disp],r8
        if (p[k] != 0x38) continue;
        const unsigned char m = p[k + 1], mod = m >> 6;
        if (mod == 3) continue;
        k += 2 + ((m & 7) == 4 ? 1 : 0) + (mod == 1 ? 1 : mod == 2 ? 4 : 0);
        if (k + 6 > n || p[k] != 0x0F || p[k + 1] != 0x84) continue;                               // je far
        if (i + 4 + p[i + 3] != k + 6) continue;                                                   // the jne skips the cmp and the je, no more
        bool call = false;                                                                         // after a call through the vtable
        if (p[i - 2] == 0xFF && (p[i - 1] & 0xF8) == 0x10) call = true;
        if (p[i - 3] == 0xFF && (p[i - 2] & 0xF8) == 0x50) call = true;
        if (i >= 6 && p[i - 6] == 0xFF && (p[i - 5] & 0xF8) == 0x90) call = true;
        if (!call) continue;
        at = (int)(i + 2); ++hits;
    }
    return hits == 1 ? at : -1;
}

// Inbound framer prologue; the test rcx,rcx / jz / cmp dword [rcx],2 tail makes it unique.
inline constexpr unsigned char kFramerBody[] = {
    0x40, 0x53, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x33, 0xF6, 0x48, 0x8B, 0xD9,
    0x48, 0x8B, 0x49, 0x08, 0x4C, 0x8B, 0xF2, 0x44, 0x8B, 0xFE, 0x48, 0x85, 0xC9, 0x0F, 0x84, 0x00,
    0x00, 0x00, 0x00, 0x83, 0x39, 0x02,
};
inline constexpr unsigned char kFramerMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
    0, 0, 0, 1, 1, 1,
};

// Outbound builder (MakePacket): mov [rsp+0x18],rbp ; push rdi/r14/r15 ; sub rsp,0x30 ;
// mov r15,rcx ; mov rdi,r9 ; lea rcx,[rip+str] (the lea displacement is wildcarded). Returns a
// 16-byte SharedRef<OutPacket> by hidden pointer, so rcx = return slot, rdx/r8/r9 = the three refs.
inline constexpr unsigned char kMakePacketBody[] = {
    0x48, 0x89, 0x6C, 0x24, 0x18, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x4C, 0x8B,
    0xF9, 0x49, 0x8B, 0xF9, 0x48, 0x8D, 0x0D, 0x00, 0x00, 0x00, 0x00,
};
inline constexpr unsigned char kMakePacketMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
};

// Object submit: mov rcx,rdx ; mov r8d,0x47 ; mov r14,rdx ; call ; mov rcx,[rbx+0x140] ; cmp rcx,[rbx+0x148]
inline constexpr unsigned char kObjSubmitBody[] = {
    0x00, 0x00, 0x48, 0x8B, 0xCA, 0x41, 0xB8, 0x47, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0xF2, 0xE8, 0x00,
    0x00, 0x00, 0x00, 0x48, 0x8B, 0x8B, 0x40, 0x01, 0x00, 0x00, 0x48, 0x3B, 0x8B, 0x48, 0x01, 0x00,
};
inline constexpr unsigned char kObjSubmitMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
    0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

// Object delete: prologue and the worker vector compare at +0x140/+0x138.
inline constexpr unsigned char kObjDelBody[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xDA,
    0x48, 0x8B, 0x89, 0x40, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x87, 0x38, 0x01, 0x00, 0x00, 0x48, 0x3B,
    0xC1,
};

// Type-4 display (graphic highlights), vtable slot 7. Starts mid-function at the flag byte test,
// +0x1BD since 950-1 (+0x1AD before the object header grew).
inline constexpr unsigned char kT4DisplayBody[] = {
    0x80, 0xB9, 0xBD, 0x01, 0x00, 0x00, 0x00, 0x49, 0x8B, 0xD9, 0x49, 0x8B, 0xE8, 0x4C, 0x8B, 0xF2,
    0x48, 0x8B, 0xF9,
};

// Type-13 display (walk and scan markers), vtable slot 7.
inline constexpr unsigned char kT13DisplayBody[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x48, 0x81, 0xEC, 0xE0, 0x00,
    0x00, 0x00,
};

// Menu string-init: the language-index load at MainData+0x19B30 (low byte open: 0x19B10 on 950-1,
// whose bytes these are).
inline constexpr unsigned char kMenuInit[] = {
    0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x41, 0x08, 0x48, 0x8B, 0xF9, 0x48, 0x8D, 0x0D,
    0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x5C, 0x24, 0x40, 0x48, 0x8D, 0x99, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x90, 0x10, 0x9B, 0x01, 0x00, 0x48, 0x63, 0x02, 0x48, 0x8D, 0x14, 0xC5, 0x00, 0x00,
    0x00, 0x00, 0x48, 0x8B, 0x84, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x48, 0x03, 0xDA, 0x48, 0x89, 0x47,
    0x10, 0x48, 0x8B, 0x03, 0x48, 0x89, 0x47, 0x18, 0x48, 0x8B, 0x84, 0x0A, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x47, 0x20, 0x48, 0x8B, 0x84, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x47, 0x28,
    0x48, 0x8B, 0x84, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x47, 0x30, 0x48, 0x8B, 0x84, 0x0A,
    0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x47, 0x38,
};
inline constexpr unsigned char kMenuInitMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
    1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1,
    1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 0, 0, 0, 1, 1, 1, 1,
};

// Menu clear(), inside its body: mov byte [rcx+0x68],0 ; movzx ebp,dl ; mov rsi,[rcx+0x1390] (end) ;
// mov rdi,rcx ; mov rbx,[rcx+0x1388] (begin) ; cmp rbx,rsi ; je. The hook is the function holding it.
// The vector's low bytes are open (0x1380/0x1388 on 950-1, whose bytes these are).
inline constexpr unsigned char kMenuClear[] = {
    0xC6, 0x41, 0x68, 0x00, 0x0F, 0xB6, 0xEA, 0x48, 0x8B, 0xB1, 0x88, 0x13, 0x00, 0x00, 0x48, 0x8B,
    0xF9, 0x48, 0x8B, 0x99, 0x80, 0x13, 0x00, 0x00, 0x48, 0x3B, 0xDE, 0x74,
};
inline constexpr unsigned char kMenuClearMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1,
};

// Per-tick menu builder.
inline constexpr unsigned char kMenuBuild[] = {
    0x44, 0x88, 0x4C, 0x24, 0x20, 0x44, 0x89, 0x44, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x55, 0x53,
    0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xC8, 0x48,
    0x81, 0xEC, 0x38, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xF9, 0xE8, 0xE2, 0xBF, 0x5A, 0x00, 0x48, 0x8B,
    0xC8, 0xE8, 0xAA, 0xC5, 0x5A, 0x00, 0x48, 0x8B, 0x47, 0x08, 0x4C, 0x8B, 0x3D, 0x6F, 0x48, 0xBF,
    0x00, 0x4C, 0x8B, 0xA0, 0x98, 0x98, 0x01, 0x00, 0x4C, 0x8B, 0xA8, 0x68, 0x8D, 0x01, 0x00, 0x48,
    0x8B, 0xB0, 0x58, 0x8D, 0x01, 0x00, 0x48, 0x8B, 0x98, 0x80, 0x8D, 0x01, 0x00, 0x4C, 0x89, 0xA5,
    0x80, 0x00, 0x00, 0x00, 0x4C, 0x89, 0x6C, 0x24, 0x30, 0xE8, 0x42, 0xC4, 0x71, 0x00, 0x4C, 0x8B,
    0xF0, 0xE8, 0x1E, 0xC4, 0x71, 0x00, 0x49, 0x81, 0xFE, 0x80, 0x96, 0x98, 0x00,
};
inline constexpr unsigned char kMenuBuildMask[] = {   // the frame size, the rbp bias, MapMgr and the home slot are open
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1,
    1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1,
    1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0,
    0, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1,
    1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0,
};

// The routine every menu builder adds a row through, inside its body: the row count of the entry
// vector against its cap. mov rax,[rcx+0x98] ; sub rax,[rcx+0x90] ; sar rax,4 ; cmp rax,700.
// The hook is the function holding it, the match within kMenuAddRowAt bytes of its start. How many
// arguments it takes (18 on 950-1, 14 on 951-1) is read from a call site (MenuProbe).
inline constexpr unsigned char kMenuAddRow[] = {
    0x48, 0x8B, 0x81, 0x98, 0x00, 0x00, 0x00, 0x48, 0x2B, 0x81, 0x90, 0x00, 0x00, 0x00,
    0x48, 0xC1, 0xF8, 0x04, 0x48, 0x3D, 0xBC, 0x02, 0x00, 0x00,
};
inline constexpr unsigned char kMenuAddRowMask[] = {   // where the entry vector sits in the manager is open
    1, 1, 1, 0, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};
inline constexpr unsigned kMenuAddRowAt = 0x80;

// Menu snapshot, inside its body: inc qword [rcx+0x21D0] (counter) ; lea reg,[rcx+0x1AA0] (base).
// It copies the top records into the left-click slots. The hook is the function holding it. The
// low bytes are open (0x21B0/0x1A80 on 950-1, whose bytes these are).
inline constexpr unsigned char kMenuSnap[] = {
    0x48, 0xFF, 0x81, 0xB0, 0x21, 0x00, 0x00, 0x48, 0x8D, 0xB1, 0x80, 0x1A, 0x00, 0x00,
};
inline constexpr unsigned char kMenuSnapMask[] = {
    1, 1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1,
};

// Menu action executor, inside its body: mov rax,[rcx+8] ; mov r14,r8 ; mov r15,rdx ; mov reg,rcx ;
// cmp dword [rax+status],0x28 ; je. The hook is the function holding it.
inline constexpr unsigned char kMenuExec[] = {
    0x48, 0x8B, 0x41, 0x08, 0x4D, 0x8B, 0xF0, 0x4C, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x83, 0xB8, 0xA0,
    0x9F, 0x01, 0x00, 0x28, 0x0F, 0x84,
};
inline constexpr unsigned char kMenuExecMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 0,
    0, 0, 0, 1, 1, 1,
};

// Inside the snapshot, the left-click slot assigns: lea rcx,[reg+slot] ; call assign. The first
// one in the body names the slot the lift hooks (0x13E8, 0x13E0 on 950-1); a later one with a
// higher slot must call the same routine.
inline constexpr std::uint32_t kMenuSlotLo = 0x13C0, kMenuSlotHi = 0x1420;
inline constexpr std::size_t kMenuSnapSpan = 0x1400;
struct MenuAssign { std::size_t site = 0, check = 0; std::uint32_t slot = 0; std::int64_t target = 0; bool ok = false; };   // offsets into the body; target relative to it
inline MenuAssign FindMenuAssign(const unsigned char* body, std::size_t n) {
    MenuAssign m;
    for (std::size_t i = 0; i + 12 <= n; ++i) {
        if ((body[i] != 0x48 && body[i] != 0x49) || body[i + 1] != 0x8D || (body[i + 2] & 0xF8) != 0x88 || (body[i + 2] & 7) == 4 || body[i + 7] != 0xE8) continue;
        std::uint32_t disp; std::memcpy(&disp, body + i + 3, 4);
        if (disp < kMenuSlotLo || disp > kMenuSlotHi) continue;
        std::int32_t rel; std::memcpy(&rel, body + i + 8, 4);
        const std::int64_t target = (std::int64_t)(i + 7) + 5 + rel;
        if (!m.site) { m.site = i + 7; m.slot = disp; m.target = target; continue; }
        if (target == m.target && disp > m.slot) { m.check = i + 7; m.ok = true; return m; }
    }
    return MenuAssign{};
}

// Hover entry op stub ending in jmp rel32 to the routine that pushes the tooltip strings. Two ops
// share it; every match must name the same target.
inline constexpr int kTooltipStub[] = {
    0x4C, 0x8B, 0x89, kAny, kAny, kAny, kAny, 0x4C, 0x8B, 0xD2, 0xBA, kAny, kAny, kAny, kAny, 0x49,
    0x8B, 0x41, 0x08, 0x4C, 0x8B, 0x80, kAny, kAny, kAny, kAny, 0xB8, kAny, kAny, kAny, kAny, 0x41,
    0x80, 0xB8, kAny, kAny, kAny, kAny, 0x00, 0x4D, 0x8B, 0xC2, 0x0F, 0x44, 0xD0, 0x49, 0x03, 0xD1,
    0xE9,
};

// Loc pass outline opt-out switch: cmp byte [rip+disp],0 is the byte the outline module sets.
inline constexpr int kOutlineSwitch[] = {
    0x80, 0x3D, kAny, kAny, kAny, kAny, 0x00, 0x0F, 0x29, 0x74, 0x24, kAny, 0x75, kAny, 0x80, 0x39,
    0x00, 0x75, kAny, 0x48, 0x85, 0xD2, 0x74, kAny, 0x80, 0xBA, kAny, kAny, 0x00, 0x00, 0x00,
};

// Highlight category mode op: lea rcx,[rip+disp] names the category table.
inline constexpr int kOutlineTable[] = {
    0x83, 0xF8, 0x07, 0x77, kAny, 0x44, 0x8B, 0x81, kAny, kAny, 0x00, 0x00, 0x41, 0x83, 0xF8, 0x03,
    0x77, kAny, 0x48, 0x03, 0xC0, 0x48, 0x8D, 0x0D, kAny, kAny, kAny, kAny, 0x44, 0x88, 0x04, 0xC1,
};

// Server arrow message, inside its body: the stream advance, the first byte split into slot (>> 5)
// and kind, then within kArrowLoadSpan mov reg,[rax+disp], the arrow manager inside the root. The
// routine is the function holding it.
inline constexpr int kArrowMessage[] = {
    0x49, 0x8D, 0x40, 0x01, 0x48, 0x89, 0x42, 0x18, 0x48, 0x8B, 0x42, 0x10, kAny, 0x0F, 0xB6, kAny,
    0x00, 0x48, 0x8B, 0x01, kAny, 0x8B, kAny, 0x41, 0xC1, kAny, 0x05,
};
inline constexpr std::size_t kArrowLoadSpan = 0x20;
// The first mov r64,[rax+disp32] in p[0..n) with a MainData-sized disp, else 0.
inline std::uint32_t RootFieldLoad(const unsigned char* p, std::size_t n) {
    for (std::size_t i = 0; i + 7 <= n; ++i) {
        if ((p[i] != 0x48 && p[i] != 0x4C) || p[i + 1] != 0x8B || (p[i + 2] & 0xC7) != 0x80) continue;
        std::uint32_t d; std::memcpy(&d, p + i + 3, 4);
        return d >= 0x18000 && d < 0x60000 ? d : 0;
    }
    return 0;
}

// Server trail message; kTrailManager follows within 0xA0 bytes: add rcx,disp ; mov rcx,[rcx] ; call.
inline constexpr int kTrailMessage[] = {
    0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0x42, 0x18, 0x4C, 0x8B, 0xD1, 0x49, 0x8D, 0x48, 0x01, 0x48,
    0x89, 0x4A, 0x18, 0x48, 0x8B, 0x42, 0x10, 0x80, 0x3C, 0x08, 0x7F, 0x46, 0x0F, 0xB6, 0x1C, 0x00,
};
inline constexpr int kTrailManager[] = {
    0x48, 0x81, 0xC1, kAny, kAny, kAny, kAny, 0x48, 0x8B, 0x09, 0xE8,
};

// Where the game gives the arrow manager its turn every frame: mov rcx,[rcx+arrow] ; call frame ;
// mov rax,[reg+8] ; mov reg,[rax+trail] ; lea rbx,[reg+0x10]. The call names the arrow manager's
// per-frame routine (the hook point); the two loads name both managers inside the root. The lea
// after it bounds the trail manager's eight slots, which gives their size (ArrowSlotSize).
// kArrowRefresh names the node refresh call (ArrowRefreshRoutine below).
inline constexpr int kArrowFrame[] = {
    0x48, 0x8B, 0x89, kAny, 0x98, 0x01, 0x00, 0xE8, kAny, kAny, kAny, kAny, kAny, 0x8B, kAny, 0x08,
    0x48, 0x8B, kAny, kAny, kAny, 0x01, 0x00, 0x48, 0x8D, kAny, 0x10,
};
inline constexpr std::size_t kArrowFrameCall = 7, kArrowFrameArrow = 3, kArrowFrameTrail = 19;
// Bytes per manager slot from the two leas that bound them (lea rbx,[mgr+0x10] ; lea rdi,[mgr or
// rbx + disp]); 8 on 950-1, 16 on the plugin client; 0 when the shape is another.
inline std::uint32_t ArrowSlotSize(const unsigned char* site) {
    const unsigned char* a = site + 23;
    if (a[0] != 0x48 || a[1] != 0x8D || (a[2] >> 6) != 1 || (a[2] & 7) == 4 || a[3] != 0x10) return 0;
    const int start = (a[2] >> 3) & 7, mgr = a[2] & 7;
    const unsigned char* b = a + 4;
    if (b[0] != 0x48 || b[1] != 0x8D || (b[2] & 7) == 4) return 0;
    const int mod = b[2] >> 6, base = b[2] & 7;
    std::int32_t disp = 0;
    if (mod == 1) disp = (std::int8_t)b[3];
    else if (mod == 2) std::memcpy(&disp, b + 3, 4);
    else return 0;
    const std::int32_t span = base == mgr ? disp - 0x10 : base == start ? disp : 0;
    return span > 0 && span % 8 == 0 ? (std::uint32_t)span / 8 : 0;
}
// The arrow request records, from the message routine that fills them: the record size, then where
// the first sits in the manager. 950-1 stores them in place (imul reg,reg,0x2C ; movups
// [reg+reg+0x90]); 951-1 computes slot * 0x60 (lea reg,[idx*2] ; add ; shl reg,5) and hands
// manager + 0x170 to an assign routine (add rcx,0x170). False when neither shape is there.
inline bool ArrowRequests(const unsigned char* fn, std::size_t n, std::uint32_t& base, std::uint32_t& size) {
    base = size = 0;
    std::size_t at = 0;
    for (std::size_t i = 0; i + 12 <= n && !size; ++i) {
        const unsigned char* p = fn + i;
        if ((p[0] & 0xF8) == 0x48 && p[1] == 0x6B && (p[2] >> 6) == 3 && p[3] >= 0x20 && p[3] <= 0xC0) { size = p[3]; at = i + 4; break; }
        if ((p[0] & 0xF8) == 0x48 && p[1] == 0x8D && (p[2] & 0xC7) == 0x04 && (p[3] >> 6) == 1 && (p[3] & 7) == 5 &&
            p[4] == 0 && p[5] == 0 && p[6] == 0 && p[7] == 0) {
            for (std::size_t j = i + 8; j < i + 24 && j + 4 <= n; ++j) {
                const unsigned char* q = fn + j;
                if ((q[0] & 0xF8) == 0x48 && q[1] == 0xC1 && (q[2] & 0xF8) == 0xE0 && q[3] >= 3 && q[3] <= 7) { size = 3u << q[3]; at = j + 4; break; }
            }
        }
    }
    if (!size) return false;
    for (std::size_t j = at; j < at + 0x80 && j + 8 <= n; ++j) {
        const unsigned char* q = fn + j;
        if (q[0] == 0x48 && q[1] == 0x81 && q[2] == 0xC1) { std::memcpy(&base, q + 3, 4); break; }            // add rcx, imm32
        if (q[0] == 0x0F && q[1] == 0x11 && (q[2] & 0xC7) == 0x84) { std::memcpy(&base, q + 4, 4); break; }   // movups [base+index+disp32]
    }
    return base >= 0x50 && base < 0x400;
}
// The node refresh call: mov r8d,45h ; ... ; call rel32, the call within 0x20 bytes of the mov,
// where the feet arrow's turn is handed to its node. 950-1 turns the feet arrows inside the frame
// routine; 951-1 in a routine of its own that the frame routine calls. The routine named opens by
// saving rbx and ORs the mask into the node's flag word (or word [rdx+disp32],r8w) within its
// first 0x20 bytes, then tells the node's listeners and does the same down its children.
inline constexpr int kArrowRefresh[] = {
    0x41, 0xB8, 0x45, 0x00, 0x00, 0x00,
};
inline constexpr unsigned char kArrowRefreshBody[] = { 0x66, 0x44, 0x09, 0x82 };
inline constexpr std::size_t kArrowRefreshSpan = 0x200, kArrowRefreshCall = 0x20;
struct ArrowRefresh { std::uint64_t routine = 0, holder = 0; };   // the routine; the function whose call names it
// `at(addr, n)` gives n readable bytes at addr or nullptr (as StoresKindThree). The frame routine
// first, then every routine it calls directly; routine 0 when none holds the call.
template <class At> ArrowRefresh ArrowRefreshRoutine(At at, std::uint64_t frame) {
    const auto in = [&](std::uint64_t fn) -> std::uint64_t {
        const std::uint8_t* b = at(fn, (int)(kArrowRefreshSpan + kArrowRefreshCall + 5));
        if (!b) return 0;
        for (std::size_t o = 0; o + 6 <= kArrowRefreshSpan; ++o) {
            if (b[o] != 0x41 || b[o + 1] != 0xB8 || b[o + 2] != 0x45 || b[o + 3] || b[o + 4] || b[o + 5]) continue;
            for (std::size_t c = o + 6; c < o + 6 + kArrowRefreshCall; ++c) {
                if (b[c] != 0xE8) continue;
                std::int32_t rel; std::memcpy(&rel, b + c + 1, 4);
                const std::uint64_t t = fn + c + 5 + (std::uint64_t)(std::int64_t)rel;
                const std::uint8_t* h = at(t, 0x20);
                if (!h || h[0] != 0x48 || h[1] != 0x89 || h[2] != 0x5C) break;
                for (int k = 0; k + 4 <= 0x20; ++k)
                    if (std::memcmp(h + k, kArrowRefreshBody, 4) == 0) return t;
                break;
            }
        }
        return 0;
    };
    ArrowRefresh r;
    if ((r.routine = in(frame)) != 0) { r.holder = frame; return r; }
    const std::uint8_t* b = at(frame, (int)(kArrowRefreshSpan + 5));
    for (std::size_t o = 0; b && o + 5 <= kArrowRefreshSpan; ++o) {
        if (b[o] != 0xE8) continue;
        std::int32_t rel; std::memcpy(&rel, b + o + 1, 4);
        const std::uint64_t callee = frame + o + 5 + (std::uint64_t)(std::int64_t)rel;
        if ((r.routine = in(callee)) != 0) { r.holder = callee; return r; }
    }
    return r;
}

// Trail tile draw method: the pass flags field at +45, then the submit call (kTileSubmit).
inline constexpr int kTileDraw[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48,
    0x8B, 0x01, 0x49, 0x8B, 0xF8, 0x48, 0x8B, 0xF2, 0x48, 0x8B, 0xD9, 0xFF, 0x90, 0x10, 0x01, 0x00,
    0x00, 0x84, 0xC0, 0x74, kAny, 0x4C, 0x8B, 0x4C, 0x24, 0x60, 0x41, 0x8B, 0x81, kAny, kAny, 0x00,
    0x00, 0xA8, 0x03, 0x75, kAny, 0xA8, 0x04, 0x75, kAny, 0xA8, 0x20, 0x74, kAny,
};
inline constexpr int kTileSubmit[] = {
    0x48, 0x89, 0x44, 0x24, 0x20, 0xE8,
};

// Engine op heads, each checked against the handler its fixed number names.
inline constexpr unsigned char kOpProjectHead[] = {
    0x40, 0x53, 0x56, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x8B, 0x82, 0xA0, 0x10, 0x00, 0x00, 0x48,
    0x8B, 0xDA, 0xFF, 0xC8,
};
inline constexpr unsigned char kOpProjectKind3[] = {
    0x80, 0x7E, 0x18, 0x03,
};
inline constexpr unsigned char kOpProjectView[] = {
    0x48, 0x8B, 0x89, 0xD0, 0x99, 0x01, 0x00,
};
// push reg ; sub rsp,30 ; mov rax,[rcx+<account>] ; mov reg,rdx ; test rax,rax. The register the
// compiler picks for the state pointer changes between builds (rbx on 950-1, rdi on 951-1), so the
// push and the mov's ModRM byte are open, like the account field (kOpSelfPosOpen).
inline constexpr unsigned char kOpSelfPosHead[] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x81, 0xA8, 0x9F, 0x01, 0x00, 0x48, 0x8B, 0xDA,
    0x48, 0x85, 0xC0,
};
inline constexpr unsigned char kOpSelfPosOpen[] = {
    0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 1,
    0, 0, 0,
};

// The own-position op writes the player's position into the top value slot through the store
// contract the companion relies on: a slot that already holds a position (kind 3 at +0x18) is
// overwritten in place, not released. 950-1 tests that inline (cmp byte [reg+0x18],3); 951-1 calls
// a store routine whose first test it is. `at(addr, n)` gives n readable bytes at addr or nullptr;
// addr is an RVA for the reader and an address for the companion, the same arithmetic either way.
template <class At> bool StoresKindThree(At at, std::uint64_t fn) {
    const std::uint8_t* b = at(fn, 0x140);
    if (!b) return false;
    for (int i = 0; i + 4 <= 0x140; ++i)
        if (b[i] == 0x80 && (b[i + 1] & 0xC0) == 0x40 && b[i + 2] == 0x18 && b[i + 3] == 0x03) return true;
    for (int i = 0; i + 5 <= 0x140; ++i) {
        if (b[i] != 0xE8) continue;
        std::int32_t rel; std::memcpy(&rel, b + i + 1, 4);
        const std::uint8_t* h = at(fn + (std::uint64_t)(i + 5) + (std::uint64_t)(std::int64_t)rel, 0x20);
        if (!h) continue;
        for (int k = 0; k + 4 <= 0x20; ++k)
            if (h[k] == 0x80 && h[k + 1] == 0x79 && h[k + 2] == 0x18 && h[k + 3] == 0x03) return true;
    }
    return false;
}
inline constexpr unsigned char kOpBindHead[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B,
    0x9A, 0xA0, 0x10, 0x00,
};
inline constexpr unsigned char kOpHeightHead[] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x8A, 0xB8, 0xC3, 0x00, 0x00, 0x48, 0x8D, 0x9A,
    0x00, 0x01, 0x00, 0x00,
};
inline constexpr unsigned char kOpEntityScreenHead[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xDA,
    0x48, 0x8B, 0x8A, 0xB8,
};

// Sound synth op: the call after it is the play routine. The SoundCtx field's low byte is open
// (0x19A50 on 951-1, 0x19A30 on 950-1, whose bytes these are).
inline constexpr unsigned char kSoundSynth[] = {
    0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x83, 0x82, 0xA0, 0x10, 0x00, 0x00, 0xFD, 0x8B, 0x82,
    0xA0, 0x10, 0x00, 0x00, 0x48, 0x8B, 0x89, 0x30, 0x9A, 0x01, 0x00, 0x4C, 0x8D, 0x04, 0x82, 0x48,
    0x85, 0xC9, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x41, 0x8B, 0x80, 0x04, 0x01, 0x00, 0x00, 0x48,
    0x8D, 0x15, 0x00, 0x00, 0x00, 0x00, 0x45, 0x8B, 0x88, 0x00, 0x01, 0x00, 0x00, 0xC6, 0x44, 0x24,
    0x70, 0x00, 0xC7, 0x44, 0x24, 0x60, 0xFF, 0x00, 0x00, 0x00, 0xC7, 0x44, 0x24, 0x58, 0xFF, 0xFF,
    0xFF, 0xFF, 0x48, 0x89, 0x54, 0x24, 0x50, 0x33, 0xD2, 0x89, 0x54, 0x24, 0x48, 0x89, 0x54, 0x24,
    0x40, 0x48, 0x8B, 0xD1, 0xC7, 0x44, 0x24, 0x38, 0x04, 0x00, 0x00, 0x00, 0xC7, 0x44, 0x24, 0x30,
    0x06, 0x00, 0x00, 0x00, 0x48, 0x89, 0x9C, 0x24, 0x80, 0x00, 0x00, 0x00, 0x41, 0x8B, 0x98, 0x08,
    0x01, 0x00, 0x00, 0x44, 0x0F, 0xB7, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC7, 0x44, 0x24, 0x28, 0xFF,
    0x00, 0x00, 0x00, 0x89, 0x44, 0x24, 0x20,
};
inline constexpr unsigned char kSoundSynthMask[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1,
};

// Chat message store notify routine.
inline constexpr unsigned char kChatNotify[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
    0xEC, 0x50, 0x48, 0x8B, 0x41, 0x30, 0x4C, 0x8D, 0x41, 0x20, 0x4C, 0x8D, 0x4A, 0x18, 0x48, 0x8B,
    0xFA, 0x48, 0x8B, 0xF1, 0x49, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x74, 0x1A, 0x41, 0x8B, 0x09, 0x90,
};

// Component setter wrapper: push rbx ; sub rsp,60 ; lea rax,[vtable] (head), then at +12
// mov [rsp+20],rax ; lea r8,[rsp+20] ; lea rax,[callback] (mid), then at +29 mov [rsp+28],rax ;
// lea rax,[rsp+20] ; mov [rsp+58],rax ; call dispatcher (tail). The dispatcher wanted begins by
// choosing between the state's two component slots, 0xBFC0 and 0xBFE0 (slots, in its first 0x20 bytes).
inline constexpr unsigned char kCcWrapHead[] = { 0x53, 0x48, 0x83, 0xEC, 0x60, 0x48, 0x8D, 0x05 };
inline constexpr unsigned char kCcWrapMid[]  = { 0x48, 0x89, 0x44, 0x24, 0x20, 0x4C, 0x8D, 0x44, 0x24, 0x20, 0x48, 0x8D, 0x05 };
inline constexpr unsigned char kCcWrapTail[] = { 0x48, 0x89, 0x44, 0x24, 0x28, 0x48, 0x8D, 0x44, 0x24, 0x20, 0x48, 0x89, 0x44, 0x24, 0x58, 0xE8 };
inline constexpr int kCcWrapSlots[] = { 0xB8, 0xC0, 0xBF, 0x00, 0x00, 0x41, 0xB9, 0xE0, 0xBF, 0x00, 0x00 };
inline constexpr std::size_t kCcWrapMidAt = 12, kCcWrapTailAt = 29;

// Outline methods on everything the game can outline: slot 0xF8 of the object's method table is
// "hovered this frame", slot 0x100 the plain setter. Both start
// mov rax,[rcx+18h] ; test rax,rax ; je ; mov rax,[rax+130h]
inline constexpr unsigned char kHoverProlog[] = {
    0x48, 0x8B, 0x41, 0x18, 0x48, 0x85, 0xC0, 0x74, 0x1F, 0x48, 0x8B, 0x80, 0x30, 0x01, 0x00, 0x00,
};
inline constexpr std::uint32_t kHoverSlot = 0xF8, kKeepSlot = 0x100;

// Scene object base constructor, the one place every scene object gets its type byte: it stores its
// fourth argument there. mov [rcx+18h],rdx ; xor eax,eax ; mov [rcx+8],rax ; mov [rcx+10h],rax ;
// mov [rcx+type],r9b (the last byte is the type byte's place, scn::kType).
inline constexpr unsigned char kSceneBaseCtor[] = {
    0x48, 0x89, 0x51, 0x18, 0x33, 0xC0, 0x48, 0x89, 0x41, 0x08, 0x48, 0x89, 0x41, 0x10, 0x44, 0x88, 0x49, 0x20,
};

// Reader anchors: the MainData constructor (sub rax,0xA8 ; ..., 32 bytes in) and the tick counter
// increment (inc dword [rcx+0xDBF0]).
inline constexpr unsigned char kMainAnchor[] = {
    0x48, 0x2D, 0xA8, 0x00, 0x00, 0x00, 0x48, 0x83,
};
inline constexpr unsigned char kTickInc[] = {
    0xFF, 0x81, 0xF0, 0xDB, 0x00, 0x00,
};
// The engine clock (u64 ms) is a global just after the root global: +0x18 on 951-1, +0x10 on 950-1
// Vulkan, +0x8 on 950-1 OpenGL, +0x30 on the plugin client. Three routines read it with mov reg,[rip+disp] (the disp
// at +3); each matches once, and those found must name one place. Read by the reader's calibration.
inline constexpr int kClockReadA[] = {   // mov rax,[clock] ; add rax,1Eh ; mov [rdi+48h],rax ; add rsp,20h ; pop rdi ; ret
    0x48, 0x8B, 0x05, kAny, kAny, kAny, kAny, 0x48, 0x83, 0xC0, 0x1E, 0x48, 0x89, 0x47, 0x48, 0x48,
    0x83, 0xC4, 0x20, 0x5F, 0xC3,
};
inline constexpr int kClockReadB[] = {   // mov r9,[clock] ; lea rcx,[rax+..] ; add rdx,40h ; mov r8d,2EEh ; call
    0x4C, 0x8B, 0x0D, kAny, kAny, kAny, kAny, 0x48, 0x8D, 0x88, kAny, kAny, 0x00, 0x00, 0x48, 0x83,
    0xC2, 0x40, 0x41, 0xB8, 0xEE, 0x02, 0x00, 0x00, 0xE8,
};
inline constexpr int kClockReadC[] = {   // mov rax,[clock] ; mov [rcx+48h],rax ; add rsp,78h ; pop r12 ; pop rbx ; ret
    0x48, 0x8B, 0x05, kAny, kAny, kAny, kAny, 0x48, 0x89, 0x41, 0x48, 0x48, 0x83, 0xC4, 0x78, 0x41,
    0x5C, 0x5B, 0xC3,
};
struct ClockRead { const int* pat; std::size_t len; };
inline constexpr ClockRead kClockReads[] = {
    { kClockReadA, sizeof(kClockReadA) / sizeof(int) },
    { kClockReadB, sizeof(kClockReadB) / sizeof(int) },
    { kClockReadC, sizeof(kClockReadC) / sizeof(int) },
};
inline constexpr std::uint32_t kClockDispAt = 3, kClockMax = 0x100;   // the clock lies within this of the root global

// ---- the table the update check walks ----
// scope: kFirstExec searches the first executable section only (as the scene, menu, sound and chat
// hooks do), kAllExec every executable section. expect: kOnce exactly one hit; kSameTarget one or
// more hits whose trailing rel32 all name one routine; kOpenGlOnce one hit on the OpenGL client and
// none on Vulkan. Names are the ones the companion's boot record uses. hook: where the companion
// attaches, and what the manifest records: kAtHit the hit (byte forms in the first section hook the
// function holding it), kHitInFunction the same with the function shown, kInFunction the function
// holding the hit, kAtCall the routine the call in the hit names.
enum Scope : std::uint8_t { kFirstExec, kAllExec };
enum Expect : std::uint8_t { kOnce, kSameTarget, kOpenGlOnce };
enum Hook : std::uint8_t { kAtHit, kHitInFunction, kInFunction, kAtCall };
struct Sig {
    const char* name;
    const unsigned char* bytes;   // byte form; mask null = every byte fixed, mask[j] 0 = any
    const unsigned char* mask;
    const int* ints;              // int form with kAny, used when bytes is null
    std::size_t len;
    Scope scope;
    Expect expect;
    const char* features;
    Hook hook = kAtHit;
    std::uint8_t callAt = 0;      // kAtCall: the E8 byte's offset in the hit
};
#define RTX_SIG_B(nm, a, sc, ex, ft)    { nm, a, nullptr, nullptr, sizeof(a), sc, ex, ft }
#define RTX_SIG_M(nm, a, m, sc, ex, ft) { nm, a, m, nullptr, sizeof(a), sc, ex, ft }
#define RTX_SIG_I(nm, a, sc, ex, ft)    { nm, nullptr, nullptr, a, sizeof(a) / sizeof(int), sc, ex, ft }
#define RTX_SIG_MH(nm, a, m, sc, ex, hk, ft)   { nm, a, m, nullptr, sizeof(a), sc, ex, ft, hk }
#define RTX_SIG_IH(nm, a, sc, ex, hk, at, ft)  { nm, nullptr, nullptr, a, sizeof(a) / sizeof(int), sc, ex, ft, hk, at }
inline constexpr Sig kTable[] = {
    RTX_SIG_B("main-anchor",     kMainAnchor,     kAllExec,   kOnce,       "Everything that reads the game"),
    RTX_SIG_B("tick-anchor",     kTickInc,        kAllExec,   kOnce,       "Game tick, tick timers"),
    RTX_SIG_B("varp-observer",   kVarpBody,       kFirstExec, kOnce,       "Live variable changes"),
    RTX_SIG_B("varc-observer",   kVarcBody,       kFirstExec, kOnce,       "Live variable changes"),
    RTX_SIG_B("ccdrag-observer", kCcDragBody,     kFirstExec, kOnce,       "Interface drag tracking"),
    RTX_SIG_B("npc-display",     kNpcDisBody,     kFirstExec, kOnce,       "Rendering: hide NPCs"),
    RTX_SIG_MH("player-display", kPlDisBody, kPlDisMask, kFirstExec, kOnce, kHitInFunction, "Rendering: hide players"),
    RTX_SIG_MH("stack-count",    kStackCount, kStackCountMask, kFirstExec, kOnce, kHitInFunction, "Rendering: a hidden actor on a shared tile"),
    RTX_SIG_MH("stack-mark",     kStackMark,  kStackMarkMask,  kFirstExec, kOnce, kHitInFunction, "Rendering: a hidden actor on a shared tile"),
    RTX_SIG_B("scene-blank",     kRenderBody,     kFirstExec, kOpenGlOnce, "Rendering: hide scene"),
    RTX_SIG_M("framer",          kFramerBody, kFramerMask, kFirstExec, kOnce, "Chat capture, event channel, packet feed"),
    RTX_SIG_M("spawn-hook",      kObjSubmitBody, kObjSubmitMask, kFirstExec, kOnce, "Scene objects, specials"),
    RTX_SIG_B("del-hook",        kObjDelBody,     kFirstExec, kOnce,       "Scene objects"),
    RTX_SIG_B("t4-display",      kT4DisplayBody,  kFirstExec, kOnce,       "Specials: graphic highlights, clue scan ring"),
    RTX_SIG_B("t13-display",     kT13DisplayBody, kFirstExec, kOnce,       "Specials: walk and scan markers"),
    RTX_SIG_M("menu-init",       kMenuInit,  kMenuInitMask,  kFirstExec, kOnce, "Menu swaps"),
    RTX_SIG_MH("menu-clear",     kMenuClear, kMenuClearMask, kFirstExec, kOnce, kInFunction, "Menu swaps"),
    RTX_SIG_M("menu-build",      kMenuBuild, kMenuBuildMask, kFirstExec, kOnce, "Menu swaps: reordering"),
    RTX_SIG_MH("menu-snap",      kMenuSnap,  kMenuSnapMask,  kFirstExec, kOnce, kInFunction, "Menu swaps: left-click option"),
    RTX_SIG_MH("menu-exec",      kMenuExec,  kMenuExecMask,  kFirstExec, kOnce, kInFunction, "Menu swaps: action log"),
    RTX_SIG_MH("menu-add-row",   kMenuAddRow, kMenuAddRowMask, kFirstExec, kOnce, kInFunction, "Right-click Hide entry"),
    RTX_SIG_I("tooltip-stub",    kTooltipStub,    kAllExec,   kSameTarget, "Tooltip text (item prices, levels)"),
    RTX_SIG_I("outline-switch",  kOutlineSwitch,  kAllExec,   kOnce,       "Native outlines"),
    RTX_SIG_I("outline-table",   kOutlineTable,   kAllExec,   kOnce,       "Native outlines: colours and modes"),
    RTX_SIG_IH("arrow-message",  kArrowMessage,   kAllExec,   kOnce, kInFunction, 0, "Engine markers: hint arrows"),
    RTX_SIG_I("trail-message",   kTrailMessage,   kAllExec,   kOnce,       "Engine markers: tile trail"),
    RTX_SIG_IH("arrow-frame",    kArrowFrame,     kAllExec,   kOnce, kAtCall, kArrowFrameCall, "Engine markers|In-frame panels and text|Sounds, camera zoom and FOV|In-frame label anchors|Asks: achievements and quests"),
    RTX_SIG_I("tile-draw",       kTileDraw,       kAllExec,   kOnce,       "Engine markers: tile outline"),
    RTX_SIG_M("sound-synth",     kSoundSynth, kSoundSynthMask, kFirstExec, kOnce, "Sounds panel, sound mute"),
    RTX_SIG_B("chat-notify",     kChatNotify,     kFirstExec, kOnce,       "Chat mute"),
};
#undef RTX_SIG_B
#undef RTX_SIG_M
#undef RTX_SIG_I
#undef RTX_SIG_MH
#undef RTX_SIG_IH

// ---- anchors: a second route to a hook site, taken when its byte signature misses ----
// kAnchorString: the one function whose code names the unique string `text` (rip-relative lea or
// mov). kAnchorFamily: slot 7 of the entity vtable family member with `slots` slots; the family is
// the group of vtables sharing slots 1, 2, 5 and 6 that holds the 69-slot NPC class. 69 names one
// class (NPC); 67 names two (player and another actor) and 36 about thirteen, so there the anchor
// confirms a signature hit and refuses to pick on its own. kAnchorProt: the handler the server
// packet descriptor `op` names (ServerOps.h layout, thunks followed). kAnchorFramer: the non-leaf
// function that references the descriptor vector and compares against its count. kAnchorOpLea: the
// first rip-relative lea into writable data in the handler of the engine op named `text`, which
// needs this build's op table. Signature first, anchor second; a site found only by the anchor is
// attached and the hook line says `via=anchor`.
enum AnchorKind : std::uint8_t { kAnchorNone, kAnchorString, kAnchorFamily, kAnchorProt, kAnchorFramer, kAnchorOpLea };
struct Anchor { const char* name; AnchorKind kind; const char* text; std::uint16_t slots; std::uint16_t op; };
inline constexpr Anchor kAnchors[] = {
    { "varp-observer",   kAnchorString, "push_var",           0,  0 },
    { "varc-observer",   kAnchorString, "push_varbit",        0,  0 },
    { "ccdrag-observer", kAnchorString, "cc_if_setdraggable", 0,  0 },
    { "npc-display",     kAnchorFamily, nullptr,              69, 0 },
    { "player-display",  kAnchorFamily, nullptr,              67, 0 },
    { "t4-display",      kAnchorFamily, nullptr,              36, 0 },
    { "t13-display",     kAnchorFamily, nullptr,              36, 0 },
    { "tile-draw",       kAnchorFamily, nullptr,              36, 0 },
    { "framer",          kAnchorFramer, nullptr,              0,  0 },
    { "tick-anchor",     kAnchorProt,   nullptr,              0,  (std::uint16_t)rtx::sops::kServerTick },
    { "arrow-message",   kAnchorProt,   nullptr,              0,  (std::uint16_t)rtx::sops::kHintArrow },
    { "trail-message",   kAnchorProt,   nullptr,              0,  (std::uint16_t)rtx::sops::kTileTrail },
    { "outline-table",   kAnchorOpLea,  "HIGHLIGHT_SET_CATEGORY_MODE", 0, 0 },
};
inline const Anchor* AnchorOf(const char* name) {
    for (const auto& a : kAnchors) if (std::strcmp(a.name, name) == 0) return &a;
    return nullptr;
}

// ---- boot record check lines ----
// Beside the hook lines the companion writes one line per self-check, after the module resolved
// its targets and again when the state changes:
//   check: <name> OK|FAIL|SKIP kind=<moved|format|gone|new|unverified|-> exp=<v> got=<v> features=<a|b> need=<hint> ; <detail>
// The five keys always appear, in this order, with - for an empty value; exp and got carry no
// spaces; features and need may. The detail follows " ; " and on a non-OK line starts with the kind
// word in capitals (MOVED:, FORMAT:, GONE:, NEW:, UNVERIFIED:). OK with a kind word means the
// module works after adopting a moved value. SKIP names in need= what would let it judge. Hook
// lines add `via=sig|anchor` after rva=, with sig=0x.. (the signature's function, 0 when it missed)
// and anchor=0x..|agrees|ambiguous(n)|none.
inline constexpr const char* kCheckNames[] = {
    "scene-root", "player-entity", "ground-stacks", "framer-conn", "markers", "menu-record", "hover-object", "highlight", "packets", "engine-ops",
    "var-cache", "chat-tree",
};

// Engine ops the companion calls directly, found in each build by their own code: the one handler
// named `codeName` by its code (OpPrints.h) when that name resolves, else the one handler whose
// first bytes are `head`. The four bytes at `wildAt` are a root or script state field that moves
// with updates, so they are left open. `op` is the number on 950-1, for the record only.
// `open` (when set) marks further open bytes, one flag per head byte; `kindThree` asks for the
// position store contract above as well.
struct OpHead { const char* name; std::uint32_t op; const unsigned char* head; std::size_t len; const char* features; int wildAt; const char* codeName;
                const unsigned char* open = nullptr; bool kindThree = false; };
inline constexpr std::uint32_t kOpProject = 1738, kOpSelfPos = 1227, kOpBindEntity = 958, kOpOverlayHeight = 1002, kOpEntityScreen = 1668;
inline constexpr OpHead kOpHeads[] = {
    { "op-project",   kOpProject,       kOpProjectHead,      sizeof(kOpProjectHead),      "In-frame labels, engine projection", -1, nullptr },
    { "op-selfpos",   kOpSelfPos,       kOpSelfPosHead,      sizeof(kOpSelfPosHead),      "In-frame labels: own position", -1, nullptr, kOpSelfPosOpen, true },
    { "op-bind",      kOpBindEntity,    kOpBindHead,         sizeof(kOpBindHead),         "Overhead anchors", -1, nullptr },
    { "op-height",    kOpOverlayHeight, kOpHeightHead,       sizeof(kOpHeightHead),       "Overhead anchors", 9, "GET_ENTITY_OVERLAY_HEIGHT" },
    { "op-entscreen", kOpEntityScreen,  kOpEntityScreenHead, sizeof(kOpEntityScreenHead), "Overhead anchors", 19, "GET_ENTITY_SCREEN_POSITION" },
};
enum OpHeadIdx { kHeadProject, kHeadSelfPos, kHeadBind, kHeadHeight, kHeadEntScreen };
// The head at `b` (at least h.len bytes), the open bytes left out.
inline bool HeadMatches(const std::uint8_t* b, const OpHead& h) {
    for (std::size_t i = 0; i < h.len; ++i) {
        if (h.wildAt >= 0 && (int)i >= h.wildAt && (int)i < h.wildAt + 4) continue;
        if (h.open && h.open[i]) continue;
        if (b[i] != h.head[i]) return false;
    }
    return true;
}

// Component setters, found among the op handlers by a run of bytes each alone contains ("??" = any).
// text: the handler names itself in an error string instead.
struct CcOp { const char* name; const char* text; const char* fingerprint; const char* fingerprint2; };
inline constexpr CcOp kCcOps[] = {
    { "cc_create",        "_cc_create", nullptr,                                  nullptr },
    { "cc_delete",        "_cc_delete", nullptr,                                  nullptr },
    { "cc_setposition",   nullptr,      "33 C9 49 83 C3 40",                      nullptr },   // four ints
    { "cc_setsize",       nullptr,      "41 B9 04 00 00 00 44 39 4A 08",          nullptr },   // four ints, modes clamped to 4
    { "cc_setcolour",     nullptr,      "44 89 88 88 00 00 00",                   nullptr },   // one int into the component at +0x88
    { "cc_setfill",       nullptr,      "40 88 B8 88 01 00 00",                   nullptr },   // one int, as a byte at +0x188
    { "cc_settrans",      nullptr,      "F6 D1 88 8A 8C 00 00 00",                nullptr },   // one int, inverted, as a byte at +0x8C
    { "cc_sethide",       nullptr,      "41 0F 94 C1 E8",                         nullptr },   // one int, compared with 1, handed on
    { "cc_find",          nullptr,      "B8 C0 BF 00 00 45 8B 82 00 01 00 00 48 83 C2 38", nullptr },   // (component, slot) -> the slot made active
    { "cc_settext",       nullptr,      "41 FF 89 A8 8D 00 00 49 81 C1 A8 10 00 00", "3C 0C 75" },   // one string, from the string stack; cmp al,0Ch ; jne (a component kind test) tells it from the plugin client's second string setter
    { "cc_settextfont",   nullptr,      "89 70 20 41 B9 FF FF 00 00",             nullptr },   // one int into the text object at +0x20
    { "cc_settextshadow", nullptr,      "41 FF 89 A0 10 00 00 33 D2 41 8B 81 A0 10 00 00 41 8B 9C 81 00 01 00 00", "0F BA E9 01 88 48 28" },   // sets bit 1 of the text object at +0x28
};
inline constexpr const char* kCcFeatures = "In-game panels drawn by the engine";

// Sound origins, by what holds each call of the play routine (the call after kSoundSynth), read
// from the exe at hand: an engine op handler is a script; a server packet body goes by the packet's
// reference id; a zone sub-packet body is a zone sound; the routine the plugin runtime's sound
// binding calls (the binding names kSoundPluginText) is a plugin; the one routine called from
// kSoundActorCallers or more places is the actor animation slots; a helper whose callers differ is
// the engine. No addresses: the same rules name every build.
struct SoundPacketOrigin { int ref; const char* origin; };
inline constexpr SoundPacketOrigin kSoundPacketOrigins[] = {
    { rtx::sops::kSound,        "server" },
    { rtx::sops::kSoundTimed,   "server" },
    { rtx::sops::kSoundTimed2,  "server" },
    { rtx::sops::kAreaSoundAbs, "server_tile" },
    { rtx::sops::kAreaSound,    "zone" },
};
inline constexpr const char* kSoundPacketOther = "server";   // a sound packet with no row is still the server's
inline constexpr const char* kSoundPluginText = "aligned allocation of userdata block";
inline constexpr int kSoundActorCallers = 3;
inline constexpr int kSoundPluginDepth = 3;

}  // namespace rtx::sig

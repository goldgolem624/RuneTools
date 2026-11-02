#pragma once
// Whole packets in both directions in one byte ring: every deciphered server -> client frame and every
// client -> server packet, with one order counter across both. Variable length records, 8 byte aligned;
// a record never wraps (the tail of a lap is a pad record, or a gap shorter than a header). `oldest`
// moves past the records a new one overwrites; `written` is published last. Records only while
// `enable` holds a GetTickCount stamp at most kArmMs old: the reader refreshes it as it polls.
// An outbound packet takes its order and time when it is built and is copied at the next build (its
// payload is written after the builder returns), so it can land after inbound records it precedes.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "ShareName.h"

namespace rtx::wire {

inline constexpr wchar_t kSectionPrefix[] = L"Local\\RuneToolsXWire_v1_";
inline constexpr std::uint32_t kMagic      = 0x45524957;   // 'WIRE'
inline constexpr std::uint32_t kVersion    = 1;
inline constexpr std::uint32_t kRingBytes  = 8u << 20;
inline constexpr std::uint32_t kArmMs      = 10000;
inline constexpr std::uint32_t kMaxPayload = 0x10000;      // a var-short frame's bound
inline constexpr std::uint32_t kHeader     = 256;          // ring offset in the section

enum Dir : std::uint8_t { kIn = 0, kOut = 1, kPad = 0xFF };

struct Record {
    std::uint32_t size;      // whole record: header, payload, padding to 8
    std::uint8_t  dir;       // Dir
    std::uint8_t  site;      // outbound builder index (Share::builderRva), 0 inbound
    std::uint16_t flags;     // bit0 = payload unreadable, length kept
    std::uint64_t pos;       // ring position the record starts at (the reader's lap check)
    std::uint64_t order;     // one counter across both directions
    std::uint64_t qpc;       // QueryPerformanceCounter when the frame completed or the packet was built
    std::int32_t  opcode;    // the opcode this build uses
    std::int32_t  length;    // payload bytes on the wire
    std::uint32_t kept;      // payload bytes that follow
    std::uint32_t reserved;
};
static_assert(sizeof(Record) == 48, "Record");

struct Share {
    std::uint32_t magic;               // kMagic once initialised
    std::uint32_t version;             // kVersion
    std::uint32_t pid;                 // target client pid (sanity)
    volatile std::uint32_t enable;     // arm stamp, see above
    volatile std::uint64_t written;    // ring bytes published, monotonic
    volatile std::uint64_t oldest;     // ring position of the oldest intact record
    std::uint64_t records;             // records published
    std::uint64_t qpcFreq;             // QueryPerformanceFrequency
    std::uint32_t ringBytes;           // kRingBytes
    std::uint32_t flags;               // bit0 = framer hook installed, bit1 = builder hook attached
    std::uint32_t framerRva;           // resolved framer RVA (diag; 0 = unresolved)
    std::uint32_t builders;            // builder sites resolved
    std::uint32_t builderRva[4];       // their RVAs, by site index
    std::uint32_t conn[4];             // connection fields in use: opcode, length, payload, received
    std::uint32_t connFromCode;        // bit per conn[] entry read from the framer's code
    std::uint32_t diag[8];             // 0 inbound, 1 outbound, 2 outbound packets unreadable, 3 payloads over kMaxPayload
    std::uint8_t  reserved[kHeader - 132];
    std::uint8_t  ring[kRingBytes];
};
static_assert(offsetof(Share, enable) == 12 && offsetof(Share, written) == 16, "Share header");
static_assert(offsetof(Share, ring) == kHeader, "Share ring");

// Bytes left in the lap at `pos` when they cannot hold a record header, else 0.
inline std::uint32_t TailGap(std::uint64_t pos) {
    const std::uint32_t room = kRingBytes - (std::uint32_t)(pos % kRingBytes);
    return room < sizeof(Record) ? room : 0;
}

// Moves `oldest` past every record the bytes [start, end) overwrite, visibly before they are written
// (a reader checks `oldest` after its copy). Caller holds the writer lock.
inline void Reserve(Share* w, std::uint64_t start, std::uint64_t end) {
    std::uint64_t o = w->oldest;
    if (end - o <= kRingBytes) return;
    while (end - o > kRingBytes) {
        if (const std::uint32_t gap = TailGap(o)) { o += gap; continue; }
        const Record* r = reinterpret_cast<const Record*>(w->ring + o % kRingBytes);
        if (r->pos != o || r->size < sizeof(Record) || (r->size & 7)) { o = start; break; }
        o += r->size;
    }
    w->oldest = o;
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

// One record (header fields from `h`, `kept` payload bytes copied by `copy`) at the write position.
// `copy(dst)` returns false when the source could not be read; the record then keeps its length
// with no payload. Caller holds the writer lock.
template <class Copy>
inline void Append(Share* w, const Record& h, std::uint32_t kept, Copy copy) {
    if (kept > kMaxPayload) kept = kMaxPayload;
    const std::uint32_t need = (std::uint32_t)((sizeof(Record) + kept + 7) & ~std::size_t(7));
    std::uint64_t at = w->written;
    const std::uint32_t room = kRingBytes - (std::uint32_t)(at % kRingBytes);
    if (room < need) {
        Reserve(w, at, at + room);
        if (room >= sizeof(Record)) {
            Record* pad = reinterpret_cast<Record*>(w->ring + at % kRingBytes);
            std::memset(pad, 0, sizeof(Record));
            pad->size = room; pad->dir = kPad; pad->pos = at;
        }
        at += room;
    }
    Reserve(w, at, at + need);
    Record* r = reinterpret_cast<Record*>(w->ring + at % kRingBytes);
    *r = h;
    r->size = need; r->pos = at; r->kept = kept;
    if (kept && !copy(reinterpret_cast<std::uint8_t*>(r + 1))) { r->kept = 0; r->flags |= 1; }
    std::atomic_thread_fence(std::memory_order_release);
    ++w->records;
    w->written = at + need;
}

template <std::size_t N>
inline void MakeSectionName(std::uint32_t pid, wchar_t (&out)[N]) {
    rtx::ipc::BuildName(out, kSectionPrefix, pid);
}

}  // namespace rtx::wire

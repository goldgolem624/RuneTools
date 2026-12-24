#pragma once
// The client's own scripting interface as a map of its data.
//
// The game publishes a scripting interface: classes with named properties (an NPC type's combat
// level, a menu entry's text, a component's width). The code that registers a class hands each
// property name over together with what it is bound to: the offset of a member, the address of a
// getter, or a small routine written in place. Read from the exe's code, that pairing is a map from
// the game's own names to where the data lives, class by class, and it is rebuilt from every build.
//
//  1. Registration routines store names and what they are bound to side by side on the stack and
//     hand the run to the routine that attaches them. Following those stores pairs each name with
//     its value.
//  2. A routine written in place has no address to pass: it lives in a wrapper the attaching code
//     pushes under the name. Running the wrapper symbolically from the object it is handed says
//     what the property reads.
//  3. The class a group of names belongs to is spelled out by the type name its attaching routine
//     reaches.
//
// Static: works on the exe's bytes as a file and needs nothing else.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Paths.h"

namespace rtx::bindings {

using rtx::paths::Code;
using rtx::paths::K;
using rtx::paths::M;
using rtx::paths::Op;
using rtx::paths::Opnd;

enum { kRax = 0, kRcx = 1, kRdx = 2, kRbx = 3, kRsp = 4, kRbp = 5, kRsi = 6, kRdi = 7, kR8 = 8, kR9 = 9, kR10 = 10, kR11 = 11, kXmm0 = 16, kRegs = 32 };

// ---- the exe: functions, references, strings ----
struct Image {
    Code code;
    std::vector<std::uint32_t> starts;                              // function starts, sorted
    std::uint32_t textEnd = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> toTarget;  // (target, source) of every call, jump and address taken, by target
    std::vector<std::pair<std::uint32_t, std::uint32_t>> leas;      // (source, target) of every address taken, by source
    std::vector<std::pair<std::uint32_t, std::uint32_t>> calls;     // (source, target) of every direct call or jump, by source
    std::unordered_map<std::uint32_t, std::string> types;           // type-name literal -> the class it names

    bool Func(std::uint32_t rva, std::uint32_t& b, std::uint32_t& e) const {
        auto it = std::upper_bound(starts.begin(), starts.end(), rva);
        if (it == starts.begin()) return false;
        b = *(it - 1); e = it == starts.end() ? textEnd : *it;
        return rva >= b && rva < e;
    }
    bool IsStart(std::uint32_t rva) const { return std::binary_search(starts.begin(), starts.end(), rva); }
    int Refs(std::uint32_t target) const {
        auto lo = std::lower_bound(toTarget.begin(), toTarget.end(), std::make_pair(target, (std::uint32_t)0));
        int n = 0;
        for (; lo != toTarget.end() && lo->first == target; ++lo) ++n;
        return n;
    }
    // every reference to `target` comes from inside [b, e)
    bool OnlyFrom(std::uint32_t target, std::uint32_t b, std::uint32_t e) const {
        auto lo = std::lower_bound(toTarget.begin(), toTarget.end(), std::make_pair(target, (std::uint32_t)0));
        bool any = false;
        for (; lo != toTarget.end() && lo->first == target; ++lo) { any = true; if (lo->second < b || lo->second >= e) return false; }
        return any;
    }
    // An identifier: the text of a property, method or constant name.
    bool Ident(std::uint32_t rva, std::string* out = nullptr) const {
        if (!code.InData(rva)) return false;
        std::uint32_t avail = 0;
        const std::uint8_t* p = code.At(rva, &avail);
        if (!p || !avail) return false;
        std::uint32_t n = 0;
        for (; n < avail && n < 50 && p[n]; ++n) {
            const std::uint8_t c = p[n];
            const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
            if (!(alpha || (n && c >= '0' && c <= '9'))) return false;
        }
        if (!n || n >= 50 || n >= avail) return false;
        if (out) out->assign((const char*)p, n);
        return true;
    }
};

inline bool OpenImage(const std::uint8_t* f, std::size_t size, Image& im) {
    if (!rtx::paths::OpenCode(f, size, im.code)) return false;
    std::uint32_t lfanew; std::memcpy(&lfanew, f + 0x3C, 4);
    const std::uint8_t* opt = f + lfanew + 24;
    std::uint16_t magic; std::memcpy(&magic, opt, 2);
    if (magic != 0x20B) return false;
    std::uint32_t pdRva, pdSize; std::memcpy(&pdRva, opt + 112 + 3 * 8, 4); std::memcpy(&pdSize, opt + 112 + 3 * 8 + 4, 4);
    std::uint32_t avail = 0;
    const std::uint8_t* pd = im.code.At(pdRva, &avail);
    if (!pd) return false;
    if (pdSize > avail) pdSize = avail;
    // A function the compiler split has one entry per piece; the pieces after the first are marked as
    // chained to it and are not functions of their own.
    for (std::uint32_t i = 0; i + 12 <= pdSize; i += 12) {
        std::uint32_t b, u; std::memcpy(&b, pd + i, 4); std::memcpy(&u, pd + i + 8, 4);
        if (!b || !im.code.InCode(b)) continue;
        const std::uint8_t* ui = im.code.At(u, nullptr);
        if (ui && ((ui[0] >> 3) & 4)) continue;
        im.starts.push_back(b);
    }
    std::sort(im.starts.begin(), im.starts.end());
    im.starts.erase(std::unique(im.starts.begin(), im.starts.end()), im.starts.end());
    for (const Code::Sec& s : im.code.secs) {
        if (!s.exec) continue;
        if (s.rva + s.size > im.textEnd) im.textEnd = s.rva + s.size;
        const std::uint8_t* b = f + s.raw;
        for (std::uint32_t i = 0; i + 7 <= s.size; ++i) {
            if (b[i] == 0xE8 || b[i] == 0xE9) {
                std::int32_t r; std::memcpy(&r, b + i + 1, 4);
                const std::uint32_t t = s.rva + i + 5 + (std::uint32_t)r;
                if (im.code.InCode(t)) { im.toTarget.push_back({ t, s.rva + i }); im.calls.push_back({ s.rva + i, t }); }
            } else if ((b[i] == 0x48 || b[i] == 0x4C) && b[i + 1] == 0x8D && (b[i + 2] & 0xC7) == 0x05) {
                std::int32_t r; std::memcpy(&r, b + i + 3, 4);
                const std::uint32_t t = s.rva + i + 7 + (std::uint32_t)r;
                if (im.code.At(t, nullptr)) { im.leas.push_back({ s.rva + i, t }); if (im.code.InCode(t)) im.toTarget.push_back({ t, s.rva + i }); }
            }
        }
    }
    std::sort(im.toTarget.begin(), im.toTarget.end());
    std::sort(im.leas.begin(), im.leas.end());
    std::sort(im.calls.begin(), im.calls.end());
    // Type-name literals: the compiler's own spelling of a function templated on the class.
    static const char kMark[] = "ctti_get_type_name<";
    const std::size_t ml = sizeof(kMark) - 1;
    for (const Code::Sec& s : im.code.secs) {
        if (!s.data || s.size < ml + 8) continue;
        const std::uint8_t* b = f + s.raw;
        for (std::uint32_t i = 0; i + ml < s.size; ++i) {
            if (b[i] != 'c' || std::memcmp(b + i, kMark, ml) != 0) continue;
            std::uint32_t st = i; while (st > 0 && b[st - 1]) --st;
            std::uint32_t en = i + (std::uint32_t)ml; while (en < s.size && b[en]) ++en;
            std::string t((const char*)b + i + ml, en - i - ml);
            const std::size_t tail = t.rfind(">(void)");
            if (tail != std::string::npos) t.resize(tail);
            for (const char* w : { "struct ", "class ", "enum " }) { const std::size_t wl = std::strlen(w); for (std::size_t p = t.find(w); p != std::string::npos; p = t.find(w, p)) t.erase(p, wl); }
            // the innermost class of the engine's namespace the text names
            std::string core;
            for (std::size_t p = t.find("jag::"); p != std::string::npos; p = t.find("jag::", p + 1)) {
                std::size_t q = p + 5;
                while (q < t.size() && (std::isalnum((unsigned char)t[q]) || t[q] == '_' || t[q] == ':')) ++q;
                if (q > p + 5) core = t.substr(p, q - p);
            }
            while (!core.empty() && core.back() == ':') core.pop_back();
            im.types[s.rva + st] = core.empty() ? t : core;
            i = en;
        }
    }
    return !im.starts.empty();
}

// The class a routine works for: the type names it refers to, or failing that the ones the routines
// it calls refer to, a few calls down.
inline std::string ClassOf(const Image& im, std::uint32_t f, int depth = 3) {
    static const char* kNoise[] = { "jag::scripting::Bind", "jag::BucketAllocator", "jag::scripting::PackedAssetProxy", "jag::math::Vector", "jag::scripting::Lua" };
    std::vector<std::pair<std::string, int>> found;
    std::unordered_set<std::uint32_t> seen{ f };
    std::vector<std::uint32_t> cur{ f };
    for (int d = 0; d <= depth && found.empty(); ++d) {
        std::vector<std::uint32_t> next;
        for (std::uint32_t g : cur) {
            std::uint32_t b, e;
            if (!im.Func(g, b, e)) continue;
            for (auto it = std::lower_bound(im.leas.begin(), im.leas.end(), std::make_pair(b, (std::uint32_t)0)); it != im.leas.end() && it->first < e; ++it) {
                auto t = im.types.find(it->second);
                if (t == im.types.end()) continue;
                auto have = std::find_if(found.begin(), found.end(), [&](const std::pair<std::string, int>& x) { return x.first == t->second; });
                if (have == found.end()) found.push_back({ t->second, 1 }); else ++have->second;
            }
            int taken = 0;
            for (auto it = std::lower_bound(im.calls.begin(), im.calls.end(), std::make_pair(b, (std::uint32_t)0)); it != im.calls.end() && it->first < e && taken < 40; ++it) {
                if (it->second == b || !im.IsStart(it->second)) continue;
                ++taken;
                if (seen.insert(it->second).second) next.push_back(it->second);
            }
        }
        if (next.size() > 200) next.resize(200);
        cur.swap(next);
    }
    std::stable_sort(found.begin(), found.end(), [](const std::pair<std::string, int>& a, const std::pair<std::string, int>& b) { return a.second > b.second; });
    auto noise = [&](const std::string& n) { for (const char* k : kNoise) if (n.compare(0, std::strlen(k), k) == 0) return true; return false; };
    for (const auto& x : found) if (x.first.compare(0, 5, "jag::") == 0 && !noise(x.first)) return x.first;
    if (!found.empty() && found[0].first.compare(0, 5, "jag::") == 0) return found[0].first;
    return {};
}

// A large frame is claimed by a probe routine that is handed the size in rax and leaves it there for
// the `sub rsp, rax` that follows the call.
inline bool StackProbe(const Image& im, std::uint32_t afterCall) {
    std::uint32_t avail = 0;
    const std::uint8_t* p = im.code.At(afterCall, &avail);
    return p && avail >= 3 && p[0] == 0x48 && p[1] == 0x2B && p[2] == 0xE0;
}

// ---- names paired with what they are bound to ----
struct Bound {
    enum Kind : std::uint8_t { None, Frame, Str, CodeAddr, Data, Imm, Inline, Global };   // Global: a value loaded from the exe's own data
    Kind k = None;
    std::int64_t v = 0;
    std::int64_t from = INT64_MIN;   // the frame slot the value was last read from
};
struct Pair { std::uint32_t root, fn, name; Bound value; std::uint32_t consumer; std::int64_t slot, valueSlot; bool settled; std::uint32_t outer; std::uint32_t list = 0; };   // list: the name a list of named numbers is registered under
struct Attach { std::uint32_t root, fn, name; std::uint32_t target; bool closure; };

// A registration routine run for its stack only: where it puts names, what sits beside them, and
// which routines it hands them to.
class Pairing {
public:
    Pairing(const Image& im, const std::unordered_set<std::uint32_t>& cand) : im_(im), cand_(cand) {}
    std::vector<Pair> pairs;
    std::vector<Attach> attach;
    std::set<std::int64_t> settled;   // slots of the names and values whose pairing was settled, and the slots those were copied from

    void Root(std::uint32_t start) {
        mem_.clear(); seen_.clear(); votes_.clear(); origin_.clear(); listed_.clear(); settled.clear(); root_ = start; hasClosure_ = false;
        Bound regs[kRegs];
        regs[kRsp] = { Bound::Frame, 0 };
        Run(start, regs, 0);
    }

private:
    const Image& im_;
    const std::unordered_set<std::uint32_t>& cand_;
    std::unordered_map<std::int64_t, Bound> mem_;
    std::unordered_set<std::uint32_t> seen_;
    std::vector<std::pair<std::int64_t, int>> votes_;   // a name's slot and which side its value was taken from
    std::unordered_map<std::int64_t, std::int64_t> origin_;   // a slot -> the slot its value was copied from
    std::set<std::int64_t> listed_;                           // name slots already given out as part of a named list
    std::uint32_t root_ = 0, closure_ = 0;
    bool hasClosure_ = false; int closureAge_ = 0;

    Bound Resolve(Bound v, int d = 0) const {
        if (v.k != Bound::Frame || d > 4) return v;
        auto it = mem_.find(v.v);
        if (it == mem_.end()) return { Bound::Inline, 0 };
        return it->second.k == Bound::Frame ? Resolve(it->second, d + 1) : it->second;
    }
    void Run(std::uint32_t start, const Bound* in, int depth) {
        std::uint32_t fb, fe;
        if (!im_.Func(start, fb, fe) || fb != start || depth > 5 || !seen_.insert(start).second) return;
        Bound reg[kRegs];
        for (int i = 0; i < kRegs; ++i) reg[i] = in[i];
        std::map<std::int64_t, std::uint32_t> dirty;   // slots given a name since the last call
        std::uint32_t pc = start;
        while (pc < fe) {
            std::uint32_t avail = 0;
            const std::uint8_t* p = im_.code.At(pc, &avail);
            Op op;
            if (!p || !rtx::paths::DecodeOp(p, avail, pc, op) || op.len <= 0) { ++pc; continue; }
            const std::uint32_t next = pc + op.len;
            auto addr = [&](const Opnd& o) -> Bound {
                if (o.rip) return { Bound::Data, o.disp };
                if (o.seg || o.index != rtx::paths::kNoReg || o.base == rtx::paths::kNoReg) return {};
                const Bound& b = reg[o.base];
                return b.k == Bound::Frame ? Bound{ Bound::Frame, b.v + o.disp } : Bound{};
            };
            auto val = [&](const Opnd& o) -> Bound {
                if (o.k == K::Reg) return reg[o.reg];
                if (o.k == K::Imm) return { Bound::Imm, o.imm };
                if (o.k == K::Mem) {
                    const Bound a = addr(o);
                    if (a.k == Bound::Frame) { auto it = mem_.find(a.v); if (it != mem_.end()) { Bound r = it->second; r.from = a.v; return r; } }
                    if (a.k == Bound::Data && !im_.code.InCode((std::uint32_t)a.v)) return { Bound::Global, a.v };
                }
                return {};
            };
            switch (op.m) {
            case M::Push: if (reg[kRsp].k == Bound::Frame) reg[kRsp].v -= 8; break;
            case M::Pop: if (reg[kRsp].k == Bound::Frame) reg[kRsp].v += 8; if (op.n && op.o[0].k == K::Reg) reg[op.o[0].reg] = {}; break;
            case M::Add: case M::Sub:
                if (op.o[0].k == K::Reg) {
                    Bound& r = reg[op.o[0].reg];
                    if (op.o[1].k == K::Imm && r.k == Bound::Frame) r.v += op.m == M::Add ? op.o[1].imm : -op.o[1].imm;
                    else if (op.o[1].k == K::Reg && reg[op.o[1].reg].k == Bound::Imm && r.k == Bound::Frame) r.v += op.m == M::Add ? reg[op.o[1].reg].v : -reg[op.o[1].reg].v;
                    else r = {};
                }
                break;
            case M::Xor:
                if (op.o[0].k == K::Reg) reg[op.o[0].reg] = (op.o[1].k == K::Reg && op.o[1].reg == op.o[0].reg) ? Bound{ Bound::Imm, 0 } : Bound{};
                break;
            case M::Lea:
                if (op.o[0].k == K::Reg) {
                    Bound a = addr(op.o[1]);
                    if (a.k == Bound::Data) {
                        const std::uint32_t t = (std::uint32_t)a.v;
                        if (im_.code.InCode(t)) a.k = Bound::CodeAddr; else if (im_.Ident(t)) a.k = Bound::Str;
                    }
                    reg[op.o[0].reg] = a;
                }
                break;
            case M::Mov: case M::Movzx: case M::Movsx: {
                const Bound v = val(op.o[1]);
                if (op.o[0].k == K::Reg) reg[op.o[0].reg] = v;
                else if (op.o[0].k == K::Mem) {
                    const Bound a = addr(op.o[0]);
                    if (a.k == Bound::Frame) {
                        if (v.k == Bound::None) mem_.erase(a.v); else mem_[a.v] = v;
                        if (v.k == Bound::Str) { dirty[a.v] = (std::uint32_t)v.v; listed_.erase(a.v); } else dirty.erase(a.v);
                        if (v.k != Bound::None && v.from != INT64_MIN && v.from != a.v) origin_[a.v] = v.from; else origin_.erase(a.v);
                    }
                }
                break;
            }
            case M::Call: {
                const std::uint32_t t = op.n == 0 ? op.target : 0;
                static const int kArgs[4] = { kRcx, kRdx, kR8, kR9 };
                if (StackProbe(im_, next)) break;
                // The names stored since the last call, with the slots around them: names and values in
                // turn. Which side of a name its value is on is settled after the call, by how the
                // routine that receives them takes them.
                struct Slot { std::int64_t at; Bound raw, value; };
                struct Block { std::vector<Slot> slots; bool pointed, args, counted; };
                std::vector<Block> blocks;
                std::set<std::int64_t> done;
                for (const auto& d : dirty) {
                    if (done.count(d.first)) continue;
                    std::int64_t lo = d.first, hi = d.first;
                    while (mem_.count(lo - 8)) lo -= 8;
                    while (mem_.count(hi + 8)) hi += 8;
                    Block bl; bl.pointed = false;
                    for (std::int64_t k = lo; k <= hi; k += 8) { done.insert(k); const Bound raw = mem_[k]; bl.slots.push_back({ k, raw, Resolve(raw) }); }
                    // a block is passed by the address of its start: at or below its first name
                    std::int64_t firstName = hi;
                    for (const Slot& sl : bl.slots) if (sl.raw.k == Bound::Str) { firstName = sl.at; break; }
                    for (int a : kArgs) if (reg[a].k == Bound::Frame && reg[a].v >= lo && reg[a].v <= firstName) bl.pointed = true;
                    bl.args = reg[kRsp].k == Bound::Frame && lo <= reg[kRsp].v + 0x20 && hi >= reg[kRsp].v + 0x20;
                    // A list of named numbers: each name followed by its length, then its number, two or
                    // more in a row. It may share its run of slots with other names.
                    const std::size_t n = bl.slots.size();
                    std::vector<char> starts(n, 0), part(n, 0);
                    for (std::size_t i = 0; i + 2 < n; ++i) {
                        std::string text;
                        starts[i] = bl.slots[i].raw.k == Bound::Str && bl.slots[i + 1].raw.k == Bound::Imm && bl.slots[i + 2].raw.k != Bound::Str &&
                                    im_.Ident((std::uint32_t)bl.slots[i].raw.v, &text) && (std::int64_t)text.size() == bl.slots[i + 1].raw.v;
                    }
                    bool any = false;
                    for (std::size_t i = 0; i + 2 < n; ++i) {
                        if (!starts[i] || !((i + 3 < n && starts[i + 3]) || (i >= 3 && starts[i - 3]))) continue;
                        part[i] = part[i + 1] = part[i + 2] = 1; any = true;
                    }
                    bl.counted = false;
                    if (!any) { blocks.push_back(std::move(bl)); continue; }
                    for (std::size_t i = 0; i < n;) {
                        std::size_t j = i;
                        while (j < n && part[j] == part[i]) ++j;
                        Block sub; sub.pointed = bl.pointed; sub.args = bl.args; sub.counted = part[i] != 0;
                        sub.slots.assign(bl.slots.begin() + i, bl.slots.begin() + j);
                        blocks.push_back(std::move(sub));
                        i = j;
                    }
                }
                Bound reg0[kRegs];
                for (int r = 0; r < kRegs; ++r) reg0[r] = reg[r];
                // a name passed on together with the slot next to it
                for (int a : kArgs) {
                    if (reg[a].k != Bound::Str || reg[a].from == INT64_MIN) continue;
                    for (int c : kArgs) {
                        if (c == a || reg[c].k == Bound::None || reg[c].k == Bound::Str || reg[c].from == INT64_MIN) continue;
                        if (reg[c].from == reg[a].from - 8) votes_.push_back({ reg[a].from, -8 });
                        if (reg[c].from == reg[a].from + 8) votes_.push_back({ reg[a].from, 8 });
                    }
                }
                dirty.clear();
                std::vector<std::uint32_t> names;
                for (int a : kArgs) if (reg[a].k == Bound::Str) names.push_back((std::uint32_t)reg[a].v);
                for (int a : kArgs) {
                    if (reg[a].k != Bound::Frame) continue;
                    for (int d : { 8, 0 }) {
                        auto it = mem_.find(reg[a].v + d);
                        if (it != mem_.end() && it->second.k == Bound::Str) { if (std::find(names.begin(), names.end(), (std::uint32_t)it->second.v) == names.end()) names.push_back((std::uint32_t)it->second.v); break; }
                    }
                }
                // A routine written in place is pushed as a closure, then set under its name.
                if (reg[kRdx].k == Bound::CodeAddr) { closure_ = (std::uint32_t)reg[kRdx].v; hasClosure_ = true; closureAge_ = 0; }
                else if (hasClosure_) {
                    ++closureAge_;
                    if (reg[kR8].k == Bound::Str) { attach.push_back({ root_, start, (std::uint32_t)reg[kR8].v, closure_, true }); hasClosure_ = false; }
                    else if (closureAge_ >= 3) hasClosure_ = false;
                }
                if (t && im_.code.InCode(t)) {
                    const bool isCand = cand_.count(t) != 0;
                    if (!isCand) for (std::uint32_t n : names) attach.push_back({ root_, start, n, t, false });
                    bool block = false;
                    if (!isCand && reg[kRsp].k == Bound::Frame) {
                        for (int a : kArgs) {
                            if (reg[a].k != Bound::Frame) continue;
                            for (int d = 0; d < 0x600 && !block; d += 8) { auto it = mem_.find(reg[a].v + d); if (it != mem_.end() && it->second.k == Bound::Str) block = true; }
                        }
                    }
                    for (const Block& bl : blocks) if (bl.args) block = true;
                    if ((isCand || block) && reg[kRsp].k == Bound::Frame) {
                        Bound sub[kRegs];
                        sub[kRsp] = { Bound::Frame, reg[kRsp].v - 8 };
                        for (int a : kArgs) sub[a] = reg[a];
                        Run(t, sub, depth + 1);
                    }
                }
                for (const Block& bl : blocks) {
                    const std::int64_t lo = bl.slots.front().at, hi = bl.slots.back().at;
                    int under = 0, over = 0;
                    for (const auto& v : votes_) if (v.first >= lo && v.first <= hi) (v.second < 0 ? under : over)++;
                    // Unsettled: a block has its address passed or starts with a value, arguments sit where
                    // the call reads its fifth argument onwards with each name under its value.
                    std::int64_t step = bl.pointed ? -8 : bl.args ? 8 : bl.slots.front().raw.k == Bound::Str ? 8 : -8;
                    if (under != over) step = under > over ? -8 : 8;
                    if (bl.counted) {
                        // The list's own name is handed over with it. Until that call the list is still
                        // being laid out; names an earlier list left in the same slots are not part of it.
                        std::uint32_t list = 0;
                        for (int a : kArgs) if (reg0[a].k == Bound::Str) { list = (std::uint32_t)reg0[a].v; break; }
                        for (std::size_t i = 0; i + 2 < bl.slots.size(); ++i) {
                            if (bl.slots[i].raw.k != Bound::Str || bl.slots[i + 1].raw.k != Bound::Imm || listed_.count(bl.slots[i].at)) continue;
                            if (bl.slots[i + 2].raw.k != Bound::Imm && bl.slots[i + 2].raw.k != Bound::None && bl.slots[i + 2].raw.k != Bound::Global) continue;
                            if (!list) { dirty[bl.slots[i].at] = (std::uint32_t)bl.slots[i].raw.v; continue; }
                            Pair pc{ root_, start, (std::uint32_t)bl.slots[i].raw.v, bl.slots[i + 2].raw, t, bl.slots[i].at, bl.slots[i + 2].at, true, 0 };
                            if (pc.value.k == Bound::None) pc.value = { Bound::Imm, 0 };
                            pc.list = list;
                            pairs.push_back(pc);
                            listed_.insert(bl.slots[i].at);
                        }
                        continue;
                    }
                    for (std::size_t i = 0; i < bl.slots.size(); ++i) {
                        if (bl.slots[i].raw.k != Bound::Str) continue;
                        const std::size_t j = step > 0 ? i + 1 : i - 1;
                        if (j >= bl.slots.size() || bl.slots[j].raw.k == Bound::Str || bl.slots[j].raw.k == Bound::Global) continue;
                        pairs.push_back({ root_, start, (std::uint32_t)bl.slots[i].raw.v, bl.slots[j].value, t, bl.slots[i].at, bl.slots[j].at, under != over, 0 });
                        if (under != over) {
                            for (std::int64_t at : { bl.slots[i].at, bl.slots[j].at }) {
                                for (int hop = 0; hop < 6; ++hop) {
                                    settled.insert(at);
                                    auto o = origin_.find(at);
                                    if (o == origin_.end()) break;
                                    at = o->second;
                                }
                            }
                        }
                    }
                }
                for (int r : { kRax, kRcx, kRdx, kR8, kR9, kR10, kR11 }) reg[r] = {};
                break;
            }
            case M::Ret: return;
            case M::Jmp: case M::Jcc: case M::Cmp: case M::Test: case M::Nop: case M::Trap: break;
            case M::Cdq: reg[kRdx] = {}; break;
            default:
                if (op.n && op.o[0].k == K::Reg) reg[op.o[0].reg] = {};
                if (op.m == M::Xadd && op.o[1].k == K::Reg) reg[op.o[1].reg] = {};
                if (op.clobber1 != rtx::paths::kNoReg) reg[op.clobber1] = {};
                if (op.clobber2 != rtx::paths::kNoReg) reg[op.clobber2] = {};
                break;
            }
            pc = next;
        }
    }
};

// ---- what a routine reads ----
// A value is a constant, a place in the routine's own frame, or a chain: a root, the fields read
// through on the way, and an offset left to add.
struct Step { std::int64_t off; int size; };   // size 0: an offset added before an index; size -1: an index, off = its scale
enum : int { kRootL = 1, kRootSelf, kRootArg, kRootCap, kRootExe, kRootTls, kRootUp, kRootIdx, kRootCall = 16 };   // kRootUp: the slot a function's captured state is fetched from; kRootIdx: an index times its element size (the size in off)   // call roots: kRootCall + call * 4 + (0 result, 1 first word written, 2 second word)
struct Val {
    enum Kind : std::uint8_t { None, Const, Frame, Chain };
    Kind k = None;
    int root = 0;
    std::int64_t off = 0;
    std::vector<Step> steps;
    bool IsChain() const { return k == Chain; }
};
inline Val ConstVal(std::int64_t c) { Val v; v.k = Val::Const; v.off = c; return v; }
inline Val FrameVal(std::int64_t o) { Val v; v.k = Val::Frame; v.off = o; return v; }
inline Val RootVal(int root, std::int64_t off = 0) { Val v; v.k = Val::Chain; v.root = root; v.off = off; return v; }

struct Trace {
    struct CallRec { std::uint32_t target; bool direct; };
    std::vector<std::pair<Val, int>> pushes;        // a value handed to the script and its type tag (the value None: not followed)
    std::vector<Val> loads;
    std::vector<CallRec> calls;
    std::vector<std::pair<Val, Val>> rets;           // integer and float results
};

inline std::string RootName(int root, const std::map<int, std::string>* names) {
    if (names) { auto it = names->find(root); if (it != names->end()) return it->second; }
    switch (root) {
    case kRootL: return "L"; case kRootSelf: return "self"; case kRootArg: return "arg"; case kRootCap: return "cap"; case kRootExe: return "exe"; case kRootTls: return "tls"; case kRootUp: return "up"; case kRootIdx: return "i";
    default: break;
    }
    char b[32];
    const int k = (root - kRootCall) / 4, w = (root - kRootCall) % 4;
    std::snprintf(b, sizeof(b), w == 0 ? "ret%d" : w == 1 ? "out%d" : "out%db", k);
    return b;
}
inline std::string Hex(std::int64_t v) { char b[32]; if (v < 0) std::snprintf(b, sizeof(b), "-0x%llx", (unsigned long long)-v); else std::snprintf(b, sizeof(b), "+0x%llx", (unsigned long long)v); return b; }
inline std::string Fmt(const Val& v, const std::map<int, std::string>* names = nullptr) {
    if (v.k == Val::None) return "?";
    if (v.k == Val::Const) { char b[32]; std::snprintf(b, sizeof(b), "%lld", (long long)v.off); return b; }
    if (v.k == Val::Frame) return "frame" + Hex(v.off);
    std::string s = RootName(v.root, names);
    for (const Step& st : v.steps) {
        if (st.size == -1) { s += "[i*" + std::to_string(st.off) + "]"; continue; }
        if (st.size == 0) { s = "(" + s + Hex(st.off) + ")"; continue; }
        s = "[" + s + (st.off ? Hex(st.off) : std::string()) + "]";
        if (st.size != 8) s += ":" + std::to_string(st.size);
    }
    if (v.off) s += Hex(v.off);
    return s;
}

class BodyReader {
public:
    explicit BodyReader(const Image& im) : im_(im) {}
    int maxPaths = 96, maxIns = 1500;

    // A routine no other code shares: part of the one that calls it.
    bool Private(std::uint32_t t) {
        auto it = priv_.find(t);
        if (it != priv_.end()) return it->second;
        const bool p = im_.code.InCode(t) && im_.Refs(t) <= 3;
        priv_[t] = p;
        return p;
    }
    Trace Run(std::uint32_t start, const Val* rcx, const Val* rdx) {
        Trace res;
        State s0;
        s0.reg[kRsp] = FrameVal(0);
        s0.reg[kRcx] = rcx ? *rcx : RootVal(kRootL);
        if (rdx) s0.reg[kRdx] = *rdx;
        std::vector<Item> work;
        work.push_back({ start, s0, 0, {} });
        std::set<std::pair<std::uint32_t, std::uint32_t>> seen;
        std::set<std::pair<std::pair<std::uint32_t, std::uint32_t>, int>> seenKnown;
        std::map<std::pair<std::uint32_t, std::uint32_t>, int> callId;
        std::set<std::string> loadKeys;
        int paths = 0;
        while (!work.empty() && paths < maxPaths) {
            Item it = std::move(work.back());
            work.pop_back();
            ++paths;
            State& s = it.s;
            std::uint32_t pc = it.pc;
            int n = it.n;
            std::vector<std::uint32_t>& frames = it.frames;
            std::vector<Pending> pending;
            std::uint32_t fb = 0, fe = 0;
            bool fell = false, haveFn = false;
            while (n < maxIns) {
                if (!haveFn || pc < fb || pc >= fe) {
                    if (haveFn && fell) break;   // ran off the end of a routine: the call before never returns
                    if (!im_.Func(pc, fb, fe)) { fb = pc; fe = pc + 0x4000; }
                    haveFn = true;
                }
                fell = true;
                std::uint32_t avail = 0;
                const std::uint8_t* p = im_.code.At(pc, &avail);
                Op op;
                if (!p || !rtx::paths::DecodeOp(p, avail, pc, op) || op.len <= 0) break;
                ++n;
                std::uint32_t next = pc + op.len;
                auto addr = [&](const Opnd& o) -> Val {
                    if (o.rip) return RootVal(kRootExe, o.disp);
                    if (o.seg) return RootVal(kRootTls, o.disp);
                    if (o.base == rtx::paths::kNoReg) return {};
                    const Val& b = s.reg[o.base];
                    if (o.index != rtx::paths::kNoReg) {
                        const Val& ix = s.reg[o.index];
                        if (o.scale == 1 && b.k == Val::Const && ix.IsChain()) { Val r = ix; r.off += b.off + o.disp; return r; }
                        if (o.scale == 1 && b.IsChain() && ix.k == Val::Const) { Val r = b; r.off += ix.off + o.disp; return r; }
                        if (o.scale == 1 && b.IsChain() && ix.IsChain() && (b.root == kRootIdx) != (ix.root == kRootIdx)) {
                            const Val& arr = b.root == kRootIdx ? ix : b;
                            const Val& sc = b.root == kRootIdx ? b : ix;
                            Val r = arr;
                            if (r.off) r.steps.push_back({ r.off, 0 });
                            r.steps.push_back({ sc.off, -1 });
                            r.off = o.disp;
                            return r;
                        }
                        // the captured block rounded up to its alignment is still the captured block
                        if (o.scale == 1 && ix.IsChain() && ix.root == kRootCap && ix.steps.empty() && !b.IsChain()) { Val r = ix; r.off += o.disp; return r; }
                        if (o.scale == 1 && b.IsChain() && b.root == kRootCap && b.steps.empty() && !ix.IsChain()) { Val r = b; r.off += o.disp; return r; }
                        if (!b.IsChain()) return {};
                        Val r = b;
                        if (r.off) r.steps.push_back({ r.off, 0 });
                        r.steps.push_back({ o.scale, -1 });
                        r.off = o.disp;
                        return r;
                    }
                    if (b.k == Val::Frame) return FrameVal(b.off + o.disp);
                    if (b.IsChain()) { Val r = b; r.off += o.disp; return r; }
                    return {};
                };
                auto load = [&](const Val& a, int size) -> Val {
                    if (a.k == Val::Frame) { auto m = s.mem.find(a.off); return m == s.mem.end() ? Val{} : m->second; }
                    if (!a.IsChain()) return {};
                    // captured state: the slot holds a pointer to it (and its type tag); the block starts
                    // with a header whose fields are not the game's
                    if (a.root == kRootUp) return a.steps.empty() && a.off == 0 ? RootVal(kRootCap) : Val{};
                    if (a.root == kRootIdx) return {};
                    if (a.root == kRootCap && a.steps.empty() && a.off == 0xa && size == 2) return {};
                    Val r = a;
                    r.steps.push_back({ a.off, size > 0 ? size : 8 });
                    r.off = 0;
                    if (r.steps.size() > 12) return {};
                    if (r.root != kRootL && loadKeys.insert(Fmt(r)).second) res.loads.push_back(r);
                    return r;
                };
                auto val = [&](const Opnd& o) -> Val {
                    if (o.k == K::Reg) return s.reg[o.reg];
                    if (o.k == K::Imm) return ConstVal(o.imm);
                    if (o.k == K::Mem) return load(addr(o), o.size);
                    return {};
                };
                auto store = [&](const Val& a, const Val& v, int size) {
                    if (a.k == Val::Frame) { if (v.k == Val::None) s.mem.erase(a.off); else s.mem[a.off] = v; return; }
                    if (!a.IsChain() || a.steps.empty()) return;
                    // A value handed to the script: written at the top of the script's stack, then its type
                    // tag in the byte eight further on.
                    const Step& last = a.steps.back();
                    if (last.off != 0x10 || last.size != 8) return;
                    if (a.off == 0 && size >= 4) pending.push_back({ a, v, false });
                    else if (a.off == 8 && size == 1 && v.k == Val::Const) {
                        Val key = a; key.off = 0;
                        const std::string ks = Fmt(key);
                        bool hit = false;
                        for (auto pi = pending.rbegin(); pi != pending.rend(); ++pi) {
                            if (pi->tagged || Fmt(pi->at) != ks) continue;
                            pi->tagged = true; hit = true;
                            res.pushes.push_back({ pi->v, (int)v.off });
                            break;
                        }
                        if (!hit) res.pushes.push_back({ Val{}, (int)v.off });
                    }
                };
                bool stop = false;
                switch (op.m) {
                case M::Push:
                    s.reg[kRsp].off -= 8; s.mem.erase(s.reg[kRsp].off);
                    break;
                case M::Pop: {
                    Val v; auto m = s.mem.find(s.reg[kRsp].off); if (m != s.mem.end()) v = m->second;
                    s.reg[kRsp].off += 8;
                    if (op.n && op.o[0].k == K::Reg) s.reg[op.o[0].reg] = v;
                    break;
                }
                case M::Add: case M::Sub:
                    if (op.o[0].k == K::Reg) {
                        Val& r = s.reg[op.o[0].reg];
                        if (op.o[1].k == K::Imm && r.k != Val::None) r.off += op.m == M::Add ? op.o[1].imm : -op.o[1].imm;
                        else if (op.o[1].k == K::Reg && s.reg[op.o[1].reg].k == Val::Const && r.k == Val::Frame) r.off += op.m == M::Add ? s.reg[op.o[1].reg].off : -s.reg[op.o[1].reg].off;
                        else if (r.IsChain() && r.root == kRootCap && r.steps.empty() && op.o[1].k == K::Reg) r.off = 0;   // past the block's header
                        else if (op.m == M::Add && op.o[1].k == K::Reg && s.reg[op.o[1].reg].IsChain() && s.reg[op.o[1].reg].root == kRootCap && s.reg[op.o[1].reg].steps.empty()) { r = s.reg[op.o[1].reg]; r.off = 0; }   // rounded up to its alignment
                        else if (op.m == M::Add && ((r.IsChain() && r.root == kRootIdx) || (op.o[1].k == K::Reg && s.reg[op.o[1].reg].IsChain() && s.reg[op.o[1].reg].root == kRootIdx))) {
                            // an element of an array: the array's start plus an index times the element size
                            const Val other = val(op.o[1]);
                            const Val& ix = r.root == kRootIdx && r.IsChain() ? r : other;
                            const Val& arr = &ix == &r ? other : r;
                            if (arr.IsChain() && arr.root != kRootIdx) {
                                Val n = arr;
                                if (n.off) n.steps.push_back({ n.off, 0 });
                                n.steps.push_back({ ix.off, -1 });
                                n.off = 0;
                                r = n;
                            } else r = {};
                        }
                        else { if (op.o[1].k == K::Mem) load(addr(op.o[1]), op.o[1].size); r = {}; }
                    } else if (op.o[0].k == K::Mem) load(addr(op.o[0]), op.o[0].size);
                    break;
                case M::And:
                    if (op.o[0].k == K::Reg) {
                        Val& r = s.reg[op.o[0].reg];
                        // rounding a pointer up to its alignment leaves the pointer
                        if (op.o[1].k == K::Imm && (op.o[1].imm == -8 || op.o[1].imm == -16) && r.IsChain() && r.off > 0 && r.off < 16) r.off = 0;
                        else { if (op.o[1].k == K::Mem) load(addr(op.o[1]), op.o[1].size); r = {}; }
                    }
                    break;
                case M::Lea: if (op.o[0].k == K::Reg) s.reg[op.o[0].reg] = addr(op.o[1]); break;
                case M::Shl:
                    if (op.o[0].k == K::Reg) s.reg[op.o[0].reg] = op.o[1].k == K::Imm && op.o[1].imm >= 1 && op.o[1].imm <= 8 ? RootVal(kRootIdx, (std::int64_t)1 << op.o[1].imm) : Val{};
                    break;
                case M::Xor:
                    if (op.o[0].k == K::Reg) s.reg[op.o[0].reg] = (op.o[1].k == K::Reg && op.o[1].reg == op.o[0].reg) ? ConstVal(0) : Val{};
                    break;
                case M::Mov: case M::Movzx: case M::Movsx: case M::Cvt: {
                    const Val v = val(op.o[1]);
                    if (op.o[0].k == K::Reg) s.reg[op.o[0].reg] = v;
                    else if (op.o[0].k == K::Mem) store(addr(op.o[0]), v, op.o[0].size);
                    break;
                }
                case M::Cmov:
                    if (op.o[0].k == K::Reg) {
                        const Val src = val(op.o[1]);
                        Val& d = s.reg[op.o[0].reg];
                        if (!d.IsChain()) d = src.IsChain() ? src : Val{};
                    }
                    break;
                case M::Call: {
                    static const int kArgs[4] = { kRcx, kRdx, kR8, kR9 };
                    std::uint32_t t = 0; bool known = false, direct = false;
                    if (StackProbe(im_, next)) break;
                    if (op.n == 0) { t = op.target; known = true; }
                    else {
                        const Val tv = op.o[0].k == K::Reg ? s.reg[op.o[0].reg] : load(addr(op.o[0]), 8);
                        if (tv.IsChain() && tv.root == kRootExe && tv.steps.empty() && im_.code.InCode((std::uint32_t)tv.off)) { t = (std::uint32_t)tv.off; known = true; direct = true; }
                    }
                    bool codeArg = false;
                    for (int a : kArgs) {
                        const Val* c = &s.reg[a];
                        if (c->k == Val::Frame) { auto m = s.mem.find(c->off); c = m == s.mem.end() ? nullptr : &m->second; }
                        if (c && c->IsChain() && c->root == kRootExe && c->steps.empty() && im_.code.InCode((std::uint32_t)c->off)) codeArg = true;
                    }
                    if (known && frames.size() < 3 && (direct || codeArg || Private(t))) {
                        s.reg[kRsp].off -= 8;
                        frames.push_back(next);
                        if (s.reg[kRcx].k == Val::None) s.reg[kRcx] = RootVal(kRootCap);
                        next = t; fell = false;
                        break;
                    }
                    // a fetch of the function's captured state: its index is below the registry's
                    const bool upvalue = s.reg[kRdx].k == Val::Const && (std::int32_t)s.reg[kRdx].off < -1001000 && (std::int32_t)s.reg[kRdx].off > -1001256;
                    const auto key = std::make_pair(pc, known ? t : 0u);
                    auto ci = callId.find(key);
                    if (ci == callId.end()) { ci = callId.emplace(key, (int)res.calls.size()).first; res.calls.push_back({ known ? t : 0u, known }); }
                    const int k = ci->second;
                    for (int a : kArgs) {
                        if (s.reg[a].k != Val::Frame) continue;
                        const std::int64_t at = s.reg[a].off;
                        s.mem[at] = RootVal(kRootCall + k * 4 + 1);
                        s.mem[at + 8] = RootVal(kRootCall + k * 4 + 2);
                        s.mem.erase(at + 16);
                    }
                    for (int r : { kRax, kRcx, kRdx, kR8, kR9 }) s.reg[r] = {};
                    if (!known) { s.reg[kR10] = {}; s.reg[kR11] = {}; }   // a direct callee is known to the compiler, which keeps values in these across it
                    for (int r = kXmm0; r < kXmm0 + 6; ++r) s.reg[r] = {};
                    s.reg[kRax] = upvalue ? RootVal(kRootUp) : RootVal(kRootCall + k * 4);
                    s.reg[kXmm0] = s.reg[kRax];
                    break;
                }
                case M::Ret:
                    if (!frames.empty()) { next = frames.back(); frames.pop_back(); s.reg[kRsp].off += 8; fell = false; }
                    else { res.rets.push_back({ s.reg[kRax], s.reg[kXmm0] }); stop = true; }
                    break;
                case M::Jmp:
                    if (op.n == 0) {
                        if (!seen.insert({ op.target, 0xFFFFFFFFu }).second) { stop = true; break; }
                        next = op.target; fell = false;
                    } else stop = true;
                    break;
                case M::Jcc:
                {
                    // a branch is taken once per amount known: a path that reached it knowing less does not close it
                    int known = 0;
                    for (int r = 0; r < 16; ++r) if (s.reg[r].IsChain()) ++known;
                    if (seen.insert({ pc, op.target }).second | seenKnown.insert({ { pc, op.target }, known }).second) work.push_back({ op.target, s, n, frames });
                    break;
                }
                    break;
                case M::Trap: stop = true; break;
                case M::Cmp: case M::Test: case M::Nop:
                    for (int i = 0; i < op.n; ++i) if (op.o[i].k == K::Mem) load(addr(op.o[i]), op.o[i].size);
                    break;
                case M::Cdq: s.reg[kRdx] = {}; break;
                default:
                    for (int i = 0; i < op.n; ++i) if (op.o[i].k == K::Mem) load(addr(op.o[i]), op.o[i].size);
                    if (op.n && op.o[0].k == K::Reg) s.reg[op.o[0].reg] = {};
                    if (op.m == M::Xadd && op.o[1].k == K::Reg) s.reg[op.o[1].reg] = {};
                    if (op.clobber1 != rtx::paths::kNoReg) s.reg[op.clobber1] = {};
                    if (op.clobber2 != rtx::paths::kNoReg) s.reg[op.clobber2] = {};
                    break;
                }
                if (stop) break;
                pc = next;
            }
        }
        return res;
    }

private:
    struct State { Val reg[kRegs]; std::unordered_map<std::int64_t, Val> mem; };
    struct Item { std::uint32_t pc; State s; int n; std::vector<std::uint32_t> frames; };
    struct Pending { Val at, v; bool tagged; };
    const Image& im_;
    std::unordered_map<std::uint32_t, bool> priv_;
};

// ---- the map ----
struct Prop {
    enum Kind : std::uint8_t { Member, Field, Value, Test, Reads, Method, Constant, Lost, Other };
    std::string cls, name, text;
    Kind kind = Other;
    std::int64_t off = -1;       // the offset when the property is one field of its object (kinds test and reads: the one field it is worked out from)
    int size = 0;                // bytes read (0: the field's address is what is bound; 24: a string member)
    std::int64_t constant = 0;
    std::uint32_t at = 0;        // the getter or wrapper
    std::uint32_t group = 0;     // the routine the names were handed to
    std::uint32_t global = 0;    // where the exe keeps a number the game sets as it starts
    bool unsettled = false;      // its group pairs a function's name with a field: the names there may be one off
    std::int64_t root = -1;      // a function of a part: the root field its captured pointer was taken from
    std::vector<std::int64_t> path;   // a function that hands back one value: the offset of each read on the way to it, the value's own last
};
// A root field one part of the interface is handed (HandedRoots).
// An event plugins can subscribe to: its name, the record the game keeps for it, and the routines
// that refer to that record (the places in the game where the event happens, and the routines that
// listen for it on the plugins' behalf).
struct Event { std::string name; std::uint32_t record = 0; std::vector<std::uint32_t> raisers; std::int64_t inside = -1; };   // inside: the event's object is the game's own record from this offset on (-1: built for the event)

// An object the client root owns: the root field that holds it, the size it is allocated with, the
// routine that builds it (0 when built in place) and its routine table. In the order the game makes them.
struct Member { std::uint32_t field = 0, size = 0, maker = 0, table = 0; };

// The server tick as the routine that raises the ServerLogic event counts it: the global that holds
// the counter's owner (image offset) and the counter's offset in it (inc dword [owner+counter]).
struct TickSite { std::int64_t global = -1, counter = -1; };

// The game's own world-to-screen routine, as the interface's Vector3ToScreen reaches it: the
// world's view-projection matrix (16 floats, offset in the world), the viewport rectangle the result
// is scaled into (x, y, width, height as four ints, offset in the world list), and the camera
// position the interface's Camera.GetPosition hands back (offset in the world). -1: not read.
struct Projection { std::int64_t matrix = -1, viewport = -1, camera = -1; };

struct Handed {
    std::string part;         // the first name of the part's own registration routine, e.g. "MiniMenu"
    std::uint32_t routine = 0;   // that routine
    int arg = 0;              // which argument of that routine (1 = the second)
    std::int64_t slot = 0;    // where the pointer sits in the block
    std::int64_t root = -1;   // the root field it was taken from (-1: not traced back)
    bool embedded = false;    // the field's address is handed over, not a pointer read from it
    std::int64_t plus = 0;    // added to the pointer read: the part works on an object inside the one the field points at
};
struct Map {
    std::vector<Prop> props;
    int candidates = 0, roots = 0, pairs = 0, groups = 0, labelled = 0;
    int kinds[9] = {};
    int unsettled = 0, lists = 0, listed = 0;   // groups not trusted; named lists of numbers and their entries
    std::vector<Handed> handed;                 // the root fields each part of the interface is handed
    std::vector<Event> events;                  // the events plugins can subscribe to, and where each is raised
    std::vector<Member> members;                // the objects the client root owns, in the order they are made
    Projection projection;
    TickSite tick;
    int functions = 0;                          // names attached on their own, each with a wrapper
};

// A load that is bookkeeping, not data: a script value's type byte, a reference count, a virtual
// table slot, a constant.
inline bool Plain(const Val& v) {
    if (!v.IsChain()) return true;
    std::vector<std::int64_t> real;
    for (const Step& s : v.steps) if (s.size > 0) real.push_back(s.off);
    if (v.root == kRootL || v.root == kRootTls) return true;
    if (v.root == kRootExe) return real.size() < 2;
    auto in = [](std::int64_t x, std::initializer_list<std::int64_t> l) { for (std::int64_t y : l) if (x == y) return true; return false; };
    if (real.size() == 1 && in(real[0], { 0, 8, 0xa, 0xc })) return true;
    if (real.size() == 2 && real[0] == 0 && in(real[1], { 0, 8, 0x10, 0x18, 0xa })) return true;
    if (real.size() == 2 && in(real[0], { 0, 8 }) && real[1] == 0xa) return true;
    return false;
}
inline std::vector<std::string> Chains(const Trace& t, const std::map<int, std::string>& names, const char* want) {
    std::set<std::string> all;
    for (const Val& v : t.loads) {
        if (Plain(v)) continue;
        const std::string s = Fmt(v, &names);
        if (!want || s.find(want) != std::string::npos) all.insert(s);
    }
    std::vector<std::string> out;
    for (const std::string& l : all) {
        const std::string head = l.substr(0, l.find(':'));
        bool inner = false;
        for (const std::string& o : all) if (o != l && o.find(head) != std::string::npos) { inner = true; break; }
        if (!inner) out.push_back(l);
    }
    return out;
}
inline std::string Join(const std::vector<std::string>& v, std::size_t most, const char* sep) {
    std::string s;
    for (std::size_t i = 0; i < v.size() && i < most; ++i) { if (i) s += sep; s += v[i]; }
    return s;
}
inline const char* TagName(int tag) {
    switch (tag) { case 0: return "nil"; case 1: case 17: return "bool"; case 3: return "int"; case 19: return "float"; case 2: return "ptr"; case 68: case 84: return "str"; case 69: return "table"; case 71: return "udata"; default: return "value"; }
}
inline void OneField(const Val& v, int root, Prop& p) {
    if (!v.IsChain() || v.root != root) return;
    if (v.steps.empty()) { p.off = v.off; p.size = 0; return; }
    if (v.steps.size() == 1 && v.steps[0].size > 0 && v.off == 0) { p.off = v.steps[0].off; p.size = v.steps[0].size; }
}

// A getter or member function: run from the object it is called on.
inline void DescribeCode(BodyReader& rd, std::uint32_t t, Prop& p) {
    const Val self = RootVal(kRootSelf), arg = RootVal(kRootArg);
    const Trace tr = rd.Run(t, &self, &arg);
    std::set<std::string> simple; Val one;
    for (const auto& r : tr.rets) {
        const Val& v = (r.first.IsChain() && r.first.root == kRootSelf) ? r.first : r.second;
        if (v.IsChain() && v.root == kRootSelf) { if (simple.insert(Fmt(v)).second) one = v; }
    }
    p.at = t;
    // The text of a string member: its own bytes when short, the buffer it points at when long, told
    // apart by the byte 0x17 into it. Nothing else of the object is read; what the routines it calls
    // read of their own does not count.
    if (!tr.loads.empty()) {
        std::int64_t flag = -1; bool fits = true;
        for (const Val& v : tr.loads) if (v.root == kRootSelf && v.steps.size() == 1 && v.steps[0].size == 1) flag = v.steps[0].off;
        bool buffer = false;
        for (const Val& v : tr.loads) {
            if (v.root != kRootSelf && !tr.calls.empty()) continue;
            if (v.root != kRootSelf || v.steps.empty() || v.steps[0].off < flag - 0x17 || v.steps[0].off > flag) fits = false;
            else if (v.steps[0].off == flag - 0x17 && v.steps[0].size == 8) buffer = true;
        }
        if (flag >= 0x17 && fits && buffer && (simple.size() != 1 || !tr.calls.empty())) { p.kind = Prop::Field; p.off = flag - 0x17; p.size = 24; p.text = "string self" + Hex(flag - 0x17); return; }
    }
    if (simple.size() == 1 && tr.calls.empty() && tr.loads.size() <= 3) {
        p.kind = Prop::Field; p.text = *simple.begin();
        OneField(one, kRootSelf, p);
        return;
    }
    const std::map<int, std::string> none;
    std::vector<std::string> reads = Chains(tr, none, "self");
    if (reads.empty()) reads = Chains(tr, none, "arg");
    p.kind = Prop::Method;
    p.text = "reads " + (reads.empty() ? std::string("-") : Join(reads, 6, " "));
    if (!tr.calls.empty()) p.text += " (+" + std::to_string(tr.calls.size()) + " calls)";
}

// A routine written in place, through its wrapper: the object is whatever its data loads start from.
// Returns how much of the property the trace explains (3: one value of the object).
inline int DescribeInline(BodyReader& rd, std::uint32_t t, Prop& p) {
    const Trace tr = rd.Run(t, nullptr, nullptr);
    std::map<int, int> use;
    for (const Val& v : tr.loads) if (v.root >= kRootCall && !Plain(v)) ++use[v.root];
    std::map<int, std::string> names;
    int obj = 0, best = 0;
    for (const auto& u : use) if (u.second > best) { best = u.second; obj = u.first; }
    if (obj) names[obj] = "obj";
    for (std::size_t k = 0; k < tr.calls.size(); ++k) {
        char b[24];
        if (tr.calls[k].direct) std::snprintf(b, sizeof(b), "<%x>", tr.calls[k].target); else std::snprintf(b, sizeof(b), "<call>");
        for (int w = 0; w < 3; ++w) names.emplace(kRootCall + (int)k * 4 + w, b);
    }
    std::set<std::string> pushes, data; Val one; bool test = false;
    for (const auto& pv : tr.pushes) {
        if (pv.second == 1 || pv.second == 17) test = true;
        if (!pv.first.IsChain() || pv.second == 22) continue;
        const std::string s = Fmt(pv.first, &names) + " as " + TagName(pv.second);
        pushes.insert(s);
        if (s.find("obj") != std::string::npos || s.find("cap") != std::string::npos || s.find("exe") != std::string::npos) { if (data.insert(s).second) one = pv.first; }
    }
    std::vector<std::string> reads = Chains(tr, names, "obj");
    if (reads.empty()) reads = Chains(tr, names, nullptr);
    p.at = t; p.off = -1; p.size = 0;
    if (!data.empty()) {
        p.kind = Prop::Value;
        p.text = Join(std::vector<std::string>(data.begin(), data.end()), 3, " ; ");
        if (data.size() == 1 && obj) OneField(one, obj, p);
        if (data.size() == 1) for (const Step& st : one.steps) if (st.size > 0) p.path.push_back(st.off);
        return p.text.find("obj") != std::string::npos ? 3 : 2;
    }
    if (obj) {
        // a string member handed over as text: its length byte and its bytes are both read
        std::set<std::int64_t> flags, heads;
        for (const Val& v : tr.loads) {
            if (v.root != obj || v.steps.empty() || v.steps[0].size <= 0) continue;
            if (v.steps.size() == 1 && v.steps[0].size == 1) flags.insert(v.steps[0].off);
            if (v.steps.size() >= 2 && v.steps[0].size == 8) heads.insert(v.steps[0].off);
        }
        std::vector<std::int64_t> strs;
        for (std::int64_t h : heads) if (flags.count(h + 0x17)) strs.push_back(h);
        if (strs.size() == 1 && reads.size() <= 3) { p.kind = Prop::Value; p.off = strs[0]; p.size = 24; p.text = "string obj" + Hex(strs[0]); return 3; }
        // one field of the object, whatever is then made of it
        std::set<std::string> fields; Val only;
        for (const Val& v : tr.loads) if (v.root == obj && !Plain(v)) { if (fields.insert(Fmt(v, &names)).second) only = v; }
        if (fields.size() == 1) OneField(only, obj, p);
    }
    if (!reads.empty() && reads.size() <= 4 && test) { p.kind = Prop::Test; p.text = "test " + Join(reads, 4, " "); return 1; }
    if (!reads.empty()) { p.kind = Prop::Reads; p.text = "reads " + Join(reads, 6, " ") + " (+" + std::to_string(tr.calls.size()) + " calls)"; return obj ? 1 : 0; }
    p.kind = Prop::Reads;
    p.text = !pushes.empty() ? Join(std::vector<std::string>(pushes.begin(), pushes.end()), 2, " ; ") : "calls " + std::to_string(tr.calls.size());
    return 0;
}

// ---- the game objects each part of the interface is handed ---------------------------------------
// The game starts its scripting interface from one block of pointers it takes from its own root, and
// hands each part of the interface the pointers it works on. Read back, that names root fields by the
// part that uses them.

struct Origin {
    enum Kind : std::uint8_t { None, Param, Frame, Load, Addr, Imm, Code, Data, Slot } k = None;   // Load: read from [reg + v]; Addr: reg + v; Code: a routine's address; Data: an address in the exe's data; Slot: what frame slot v held, written by someone else
    std::int64_t v = 0;
    int reg = -1;     // Load, Addr: the register read through
    int param = -1;   // Load, Addr: the argument that register held, if it did
    std::int64_t plus = 0;   // Load: a constant added to the value read
};

// One straight pass over a routine, first instruction to last: where each register's value and each
// frame slot's value came from. `onCall` sees the state at every direct call, `onStore` every 8-byte
// store through a register that is not the frame.
template <class OnCall, class OnStore>
inline void Sweep(const Image& im, std::uint32_t b, std::uint32_t e, OnCall onCall, OnStore onStore) {
    using rtx::paths::Op; using rtx::paths::Opnd; using rtx::paths::M; using rtx::paths::K;
    Origin reg[kRegs];
    std::map<std::int64_t, Origin> mem;
    std::set<std::int64_t> fresh;   // the frame slots written since the last call
    reg[kRcx] = { Origin::Param, 0 }; reg[kRdx] = { Origin::Param, 1 }; reg[kR8] = { Origin::Param, 2 }; reg[kR9] = { Origin::Param, 3 };
    reg[kRsp] = { Origin::Frame, 0 };
    for (std::uint32_t pc = b; pc < e;) {
        std::uint32_t avail = 0;
        const std::uint8_t* p = im.code.At(pc, &avail);
        Op op;
        if (!p || !rtx::paths::DecodeOp(p, avail, pc, op) || op.len <= 0) { ++pc; continue; }
        const std::uint32_t next = pc + op.len;
        auto through = [&](const Opnd& o, Origin::Kind kind) -> Origin {
            if (o.rip && kind == Origin::Addr) return { im.code.InCode((std::uint32_t)o.disp) ? Origin::Code : Origin::Data, o.disp };
            if (o.rip || o.seg || o.index != rtx::paths::kNoReg || o.base == rtx::paths::kNoReg) return {};
            const Origin& bs = reg[o.base];
            if (bs.k == Origin::Frame) {
                if (kind == Origin::Addr) return { Origin::Frame, bs.v + o.disp };
                auto it = mem.find(bs.v + o.disp);
                return it != mem.end() ? it->second : Origin{ Origin::Slot, bs.v + o.disp };
            }
            Origin r; r.k = kind; r.v = o.disp; r.reg = o.base; r.param = bs.k == Origin::Param ? (int)bs.v : -1;
            return r;
        };
        switch (op.m) {
        case M::Push: if (reg[kRsp].k == Origin::Frame) reg[kRsp].v -= 8; break;
        case M::Pop: if (reg[kRsp].k == Origin::Frame) reg[kRsp].v += 8; if (op.n && op.o[0].k == K::Reg) reg[op.o[0].reg] = {}; break;
        case M::Add: case M::Sub:
            if (op.o[0].k == K::Reg) {
                Origin& r = reg[op.o[0].reg];
                const std::int64_t sign = op.m == M::Add ? 1 : -1;
                if (r.k == Origin::Frame && op.o[1].k == K::Imm) r.v += sign * op.o[1].imm;
                else if (r.k == Origin::Frame && op.o[1].k == K::Reg && reg[op.o[1].reg].k == Origin::Imm) r.v += sign * reg[op.o[1].reg].v;
                else if ((r.k == Origin::Load || r.k == Origin::Slot) && op.o[1].k == K::Imm) r.plus += sign * op.o[1].imm;
                else r = {};
            }
            break;
        case M::Lea: if (op.o[0].k == K::Reg) reg[op.o[0].reg] = through(op.o[1], Origin::Addr); break;
        case M::Mov: {
            Origin v;
            if (op.o[1].k == K::Reg) v = reg[op.o[1].reg];
            else if (op.o[1].k == K::Imm) v = { Origin::Imm, op.o[1].imm };
            else if (op.o[1].k == K::Mem && op.o[1].size == 8) v = through(op.o[1], Origin::Load);
            if (op.o[0].k == K::Reg) reg[op.o[0].reg] = v;
            else if (op.o[0].k == K::Mem && !op.o[0].rip && !op.o[0].seg && op.o[0].index == rtx::paths::kNoReg && op.o[0].base != rtx::paths::kNoReg && reg[op.o[0].base].k == Origin::Frame) {
                if (v.k == Origin::None) mem.erase(reg[op.o[0].base].v + op.o[0].disp); else mem[reg[op.o[0].base].v + op.o[0].disp] = v;
                fresh.insert(reg[op.o[0].base].v + op.o[0].disp);
            } else if (op.o[0].k == K::Mem && op.o[0].size == 8 && !op.o[0].rip && !op.o[0].seg && op.o[0].index == rtx::paths::kNoReg && op.o[0].base != rtx::paths::kNoReg) onStore(op.o[0].base, op.o[0].disp, v, reg);
            break;
        }
        case M::Call:
            if (StackProbe(im, next)) break;
            if (op.n == 0) onCall(pc, op.target, reg, mem, fresh);
            for (int r : { kRax, kRcx, kRdx, kR8, kR9, kR10, kR11 }) reg[r] = {};
            fresh.clear();   // the arguments laid out for this call are not the next call's
            break;
        case M::Jmp:   // a routine that ends by jumping to another hands it its arguments like a call
            if (op.n == 0 && (op.target < b || op.target >= e) && im.IsStart(op.target)) onCall(pc, op.target, reg, mem, fresh);
            break;
        case M::Jcc: case M::Cmp: case M::Test: case M::Nop: case M::Trap: case M::Ret: break;
        case M::Cdq: reg[kRdx] = {}; break;
        default:
            if (op.n && op.o[0].k == K::Reg) reg[op.o[0].reg] = {};
            if (op.m == M::Xadd && op.o[1].k == K::Reg) reg[op.o[1].reg] = {};
            if (op.clobber1 != rtx::paths::kNoReg) reg[op.clobber1] = {};
            if (op.clobber2 != rtx::paths::kNoReg) reg[op.clobber2] = {};
            break;
        }
        pc = next;
    }
}
template <class OnCall>
inline void Sweep(const Image& im, std::uint32_t b, std::uint32_t e, OnCall onCall) {
    Sweep(im, b, e, onCall, [](int, std::int64_t, const Origin&, const Origin*) {});
}

// What each function a registration routine attaches was given to keep: per wrapper or name, where the words
// of its captured block came from (an argument of the routine, or a pointer read through one).
inline std::map<std::uint32_t, std::vector<Origin>> Captures(const Image& im, std::uint32_t routine) {
    std::map<std::uint32_t, std::vector<Origin>> out;
    std::uint32_t b, e;
    if (!im.Func(routine, b, e)) return out;
    std::vector<Origin> pending; int age = 9;
    Sweep(im, b, e, [&](std::uint32_t, std::uint32_t, const Origin* reg, const std::map<std::int64_t, Origin>& mem, const std::set<std::int64_t>&) {
        ++age;
        if (reg[kRdx].k == Origin::Code) { if (age <= 2 && !pending.empty()) out.emplace((std::uint32_t)reg[kRdx].v, pending); pending.clear(); return; }
        if (reg[kRdx].k != Origin::Frame) return;
        std::vector<Origin> block;
        for (int w = 0; w < 4; ++w) {
            auto it = mem.find(reg[kRdx].v + w * 8);
            if (it == mem.end() || (it->second.k != Origin::Param && it->second.k != Origin::Load && it->second.k != Origin::Addr)) break;
            block.push_back(it->second);
        }
        if (block.empty()) return;
        pending = block; age = 0;
        // a helper that attaches one function: handed the table with the function's name, and the block
        if (reg[kRcx].k == Origin::Frame) {
            auto nm = mem.find(reg[kRcx].v + 8);
            if (nm != mem.end() && nm->second.k == Origin::Data && im.Ident((std::uint32_t)nm->second.v)) out.emplace((std::uint32_t)nm->second.v, block);
        }
    });
    return out;
}

// The events are announced by one routine: for each, the name is made into a string, then the string
// goes to the same registering call together with the event's record.
inline std::vector<Event> Events(const Image& im) {
    std::vector<Event> best; std::uint32_t announcer = 0;
    // routines that refer to ten or more capitalised names
    std::map<std::uint32_t, int> named;
    {
        std::uint32_t fb = 0, fe = 0;
        for (const auto& l : im.leas) {
            if (l.first < fb || l.first >= fe) { if (!im.Func(l.first, fb, fe)) { fb = fe = 0; continue; } }
            std::string n;
            if (im.code.InData(l.second) && im.Ident(l.second, &n) && n[0] >= 'A' && n[0] <= 'Z') ++named[fb];
        }
    }
    for (const auto& c : named) {
        if (c.second < 10) continue;
        std::uint32_t b, e;
        if (!im.Func(c.first, b, e)) continue;
        std::vector<Event> found; std::map<std::uint32_t, int> via; std::uint32_t name = 0;
        Sweep(im, b, e, [&](std::uint32_t, std::uint32_t t, const Origin* reg, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {
            if (reg[kRdx].k != Origin::Data) { return; }
            const std::uint32_t at = (std::uint32_t)reg[kRdx].v;
            std::string n;
            if (im.Ident(at, &n) && n[0] >= 'A' && n[0] <= 'Z') { name = at; return; }
            if (!name || im.code.InCode(at) || (at & 7)) return;
            Event ev; im.Ident(name, &ev.name); ev.record = at; name = 0;
            found.push_back(std::move(ev)); ++via[t];
        });
        if (found.size() < 10 || via.size() != 1 || found.size() <= best.size()) continue;
        std::set<std::uint32_t> records;
        for (const Event& ev : found) records.insert(ev.record);
        if (records.size() != found.size() || *records.rbegin() - *records.begin() > 0x2000) continue;
        best = std::move(found); announcer = b;
    }
    if (best.empty()) return best;
    // every routine that takes the address of a record
    std::uint32_t lo = best[0].record, hi = best[0].record;
    std::map<std::uint32_t, std::size_t> byRecord;
    for (std::size_t i = 0; i < best.size(); ++i) { lo = std::min(lo, best[i].record); hi = std::max(hi, best[i].record); byRecord[best[i].record] = i; }
    std::map<std::uint32_t, std::set<std::uint32_t>> refs;   // routine -> records
    for (const rtx::paths::Code::Sec& sec : im.code.secs) {
        if (!sec.exec) continue;
        const std::uint8_t* d = im.code.base + sec.raw;
        for (std::uint32_t i = 0; i + 7 <= sec.size; ++i) {
            if ((d[i] != 0x48 && d[i] != 0x4C) || d[i + 1] != 0x8D || (d[i + 2] & 0xC7) != 0x05) continue;
            std::int32_t r; std::memcpy(&r, d + i + 3, 4);
            const std::uint32_t t = sec.rva + i + 7 + (std::uint32_t)r;
            if (t < lo || t > hi || !byRecord.count(t)) continue;
            std::uint32_t fb, fe;
            if (im.Func(sec.rva + i, fb, fe) && fb != announcer) refs[fb].insert(t);
        }
    }
    for (const auto& r : refs) {
        if (r.second.size() > 8) continue;   // start-up code that sets every record up
        for (std::uint32_t rec : r.second) best[byRecord[rec]].raisers.push_back(r.first);
        // what the raise is handed as the event's object: a pointer the routine already held, plus an offset
        std::uint32_t b, e;
        if (!im.Func(r.first, b, e)) continue;
        std::uint32_t armed = 0; int left = 0;
        Sweep(im, b, e, [&](std::uint32_t, std::uint32_t, const Origin* reg, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {
            if (reg[kRdx].k == Origin::Data && byRecord.count((std::uint32_t)reg[kRdx].v)) { armed = (std::uint32_t)reg[kRdx].v; left = 3; return; }
            if (!armed || left-- <= 0) return;
            const Origin& o = reg[kR9];
            if (o.k == Origin::Frame) { armed = 0; return; }
            if (o.k != Origin::Slot && o.k != Origin::Load) return;
            Event& ev = best[byRecord[armed]];
            if (ev.inside < 0) ev.inside = o.plus;
            armed = 0;
        });
    }
    return best;
}

// The routine table an object's maker gives it: the last table address stored at the object's start.
inline std::uint32_t TableOf(const Image& im, std::uint32_t maker) {
    std::uint32_t b, e, table = 0;
    if (!im.Func(maker, b, e) || b != maker) return 0;
    Sweep(im, b, e, [](std::uint32_t, std::uint32_t, const Origin*, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {},
        [&](int base, std::int64_t disp, const Origin& v, const Origin* reg) {
            if (disp == 0 && v.k == Origin::Data && reg[base].k == Origin::Param && reg[base].v == 0) table = (std::uint32_t)v.v;
        });
    return table;
}

// The client root's members are made by one routine: each is allocated with its size, built, and put
// in its field of the root (the field's address is taken, the object stored through it).
inline std::vector<Member> Members(const Image& im) {
    // routines with a dozen or more allocations of a constant size
    std::map<std::uint32_t, int> allocs;
    for (const Code::Sec& sec : im.code.secs) {
        if (!sec.exec) continue;
        const std::uint8_t* d = im.code.base + sec.raw;
        for (std::uint32_t i = 0; i + 10 <= sec.size; ++i) {
            if (d[i] != 0xB9 || d[i + 5] != 0xE8 || d[i + 3] || d[i + 4]) continue;
            std::uint32_t fb, fe;
            if (im.Func(sec.rva + i, fb, fe)) ++allocs[fb];
        }
    }
    std::vector<Member> best; std::uint32_t bestAt = 0;
    auto read = [&](std::uint32_t routine) {
        std::uint32_t b, e;
        std::vector<Member> found; Member cur; bool open = false; int since = 0;
        if (!im.Func(routine, b, e)) return found;
        Sweep(im, b, e, [&](std::uint32_t, std::uint32_t t, const Origin* reg, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {
            if (reg[kRcx].k == Origin::Imm && reg[kRdx].k == Origin::Imm && reg[kRcx].v >= 0x10 && reg[kRcx].v < 0x4000000 && reg[kRdx].v <= 0x40) {
                cur = {}; cur.size = (std::uint32_t)reg[kRcx].v; open = true; since = 0;
                return;
            }
            if (open && ++since == 1 && reg[kRdx].k != Origin::Imm) cur.maker = t;   // the call right after the allocation builds the object
        }, [&](int base, std::int64_t disp, const Origin& v, const Origin* reg) {
            if (!open) return;
            if (disp == 0 && v.k == Origin::Data && reg[base].k == Origin::None) { cur.table = (std::uint32_t)v.v; return; }   // built in place
            if (disp != 0 || reg[base].k != Origin::Addr || reg[base].param != 0 || reg[base].v < 0x1000 || reg[base].v >= 0x100000 || (reg[base].v & 7)) return;
            cur.field = (std::uint32_t)reg[base].v; open = false;
            found.push_back(cur);
        });
        return found;
    };
    for (const auto& c : allocs) {
        if (c.second < 12) continue;
        std::vector<Member> found = read(c.first);
        if (found.size() > best.size()) { best = std::move(found); bestAt = c.first; }
    }
    if (best.size() < 12) { best.clear(); return best; }
    // the root's other routines sit beside that one and make a few members each
    for (const auto& c : allocs) {
        if (c.first == bestAt || c.first + 0x10000 < bestAt || c.first > bestAt + 0x10000) continue;
        for (const Member& m : read(c.first)) {
            bool have = false;
            for (const Member& x : best) if (x.field == m.field) have = true;
            if (!have && m.field >= best.front().field - 0x2000 && m.field <= best.front().field + 0x2000) best.push_back(m);
        }
    }
    for (Member& m : best) if (m.maker && !m.table) m.table = TableOf(im, m.maker);
    return best;
}

// The name of the part a registration routine sets up: the first capitalised mixed-case name it refers to.
inline std::string PartName(const Image& im, std::uint32_t routine) {
    std::uint32_t b, e;
    if (!im.Func(routine, b, e)) return {};
    for (auto it = std::lower_bound(im.leas.begin(), im.leas.end(), std::make_pair(b, (std::uint32_t)0)); it != im.leas.end() && it->first < e; ++it) {
        std::string n;
        if (!im.Ident(it->second, &n) || n[0] < 'A' || n[0] > 'Z') continue;
        for (char c : n) if (c >= 'a' && c <= 'z') return n;
    }
    return {};
}

// A starter nobody calls is run later, from an object that was given a copy of the block. `filler`
// is the routine that made that object and `param` its argument holding the block. Gives how far
// the block's start lies past the starter's own argument; INT64_MIN when the object is not found.
inline std::int64_t KeptBlock(const Image& im, std::uint32_t starter, std::uint32_t filler, int param) {
    // the object's routine table holds the starter, or a jump to it that moves the object pointer first
    std::uint32_t entry = starter; std::int64_t shift = 0;
    for (auto lo = std::lower_bound(im.toTarget.begin(), im.toTarget.end(), std::make_pair(starter, (std::uint32_t)0)); lo != im.toTarget.end() && lo->first == starter; ++lo) {
        if (lo->second < 4) continue;
        std::uint32_t avail = 0;
        const std::uint8_t* p = im.code.At(lo->second - 4, &avail);
        if (p && avail >= 5 && p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xC1 && p[4] == 0xE9) { entry = lo->second - 4; shift = (std::int8_t)p[3]; break; }
    }
    std::uint32_t lfanew; std::memcpy(&lfanew, im.code.base + 0x3C, 4);
    std::uint64_t imageBase; std::memcpy(&imageBase, im.code.base + lfanew + 24 + 24, 8);
    const std::uint64_t want = imageBase + entry;
    std::vector<std::uint32_t> held;
    for (const auto& sec : im.code.secs) {
        if (!sec.data) continue;
        const std::uint8_t* d = im.code.base + sec.raw;
        for (std::uint32_t o = 0; o + 8 <= sec.size; o += 8) if (std::memcmp(d + o, &want, 8) == 0) held.push_back(sec.rva + o);
    }
    std::uint32_t fb, fe;
    if (held.empty() || !im.Func(filler, fb, fe)) return INT64_MIN;
    std::int64_t table = -1;
    for (const auto& l : im.leas) {
        if (l.first < fb || l.first >= fe) continue;
        for (std::uint32_t h : held) if (l.second <= h && h - l.second <= 0x80) table = l.second;
    }
    if (table < 0) return INT64_MIN;
    // where the filler copies the block to in its frame, and which frame slots it then puts in the object
    int obj = -1; std::int64_t copyAt = INT64_MIN; std::uint32_t copier = 0;
    std::vector<std::pair<std::int64_t, std::int64_t>> puts;
    Sweep(im, fb, fe, [&](std::uint32_t, std::uint32_t t, const Origin* reg, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {
        if (copyAt == INT64_MIN && reg[kRdx].k == Origin::Param && reg[kRdx].v == param && reg[kRcx].k == Origin::Frame) { copyAt = reg[kRcx].v; copier = t; }
    }, [&](int base, std::int64_t disp, const Origin& v, const Origin*) {
        if (v.k == Origin::Data && v.v == table && disp == 0) obj = base;
        else if (base == obj && v.k == Origin::Slot) puts.push_back({ disp, v.v });
    });
    std::uint32_t cb, ce;
    if (copyAt == INT64_MIN || !im.Func(copier, cb, ce) || cb != copier) return INT64_MIN;
    int straight = 0;   // the copy is word for word
    Sweep(im, cb, ce, [](std::uint32_t, std::uint32_t, const Origin*, const std::map<std::int64_t, Origin>&, const std::set<std::int64_t>&) {},
        [&](int base, std::int64_t disp, const Origin& v, const Origin* reg) {
            if (reg[base].k == Origin::Param && reg[base].v == 0 && v.k == Origin::Load && v.param == 1 && v.v == disp && !v.plus) ++straight;
        });
    if (straight < 8) return INT64_MIN;
    std::map<std::int64_t, int> votes;
    for (const auto& pt : puts) if (pt.second >= copyAt && pt.second < copyAt + 0x400) ++votes[pt.first - (pt.second - copyAt)];
    std::int64_t at = 0; int best = 0;
    for (const auto& v : votes) if (v.second > best) { best = v.second; at = v.first; }
    return best >= 8 ? at - shift : INT64_MIN;
}

inline std::vector<Handed> HandedRoots(const Image& im, const std::unordered_set<std::uint32_t>& registering) {
    static const int kArgReg[4] = { kRcx, kRdx, kR8, kR9 };
    // the routines that start several parts, each with pointers read out of one block
    std::map<std::uint32_t, int> starters;
    for (const auto& c : im.calls) {
        std::uint32_t b, e;
        if (registering.count(c.second) && im.Func(c.first, b, e) && b != c.second) ++starters[b];
    }
    struct Use { std::uint32_t starter, part; int arg; std::int64_t slot; int param; };
    std::vector<Use> uses;
    for (const auto& s : starters) {
        if (s.second < 2) continue;
        std::uint32_t b, e;
        if (!im.Func(s.first, b, e)) continue;
        Sweep(im, b, e, [&](std::uint32_t, std::uint32_t t, const Origin* reg, const std::map<std::int64_t, Origin>& mem, const std::set<std::int64_t>& fresh) {
            if (!registering.count(t)) return;
            for (int a = 1; a < 4; ++a) if (reg[kArgReg[a]].k == Origin::Load && reg[kArgReg[a]].param >= 0 && !reg[kArgReg[a]].plus) uses.push_back({ b, t, a, reg[kArgReg[a]].v, reg[kArgReg[a]].param });
            if (reg[kRsp].k != Origin::Frame) return;
            for (int a = 4; a < 12; ++a) {
                auto it = mem.find(reg[kRsp].v + 0x20 + (a - 4) * 8);
                if (it != mem.end() && fresh.count(it->first) && it->second.k == Origin::Load && it->second.param >= 0 && !it->second.plus) uses.push_back({ b, t, a, it->second.v, it->second.param });
            }
        });
    }
    std::vector<Handed> out;
    if (uses.empty()) return out;
    // Per starter: up through its callers to the routine that fills the block, and what that one stores.
    std::map<std::uint32_t, std::map<std::int64_t, Origin>> blocks;   // starter -> block slot -> where its value came from
    std::set<std::pair<std::uint32_t, int>> seenStarter;
    std::map<std::uint32_t, std::pair<std::uint32_t, int>> fillers;   // traced starter -> its caller and the argument holding the block there
    for (const Use& u : uses) {
        if (!seenStarter.insert({ u.starter, u.param }).second || blocks.count(u.starter)) continue;
        std::uint32_t fn = u.starter; int param = u.param;
        for (int hop = 0; hop < 4 && fn; ++hop) {
            std::uint32_t site = 0; int sites = 0;
            for (const auto& c : im.calls) if (c.second == fn) { site = c.first; ++sites; }
            if (sites != 1) break;
            std::uint32_t b, e;
            if (!im.Func(site, b, e)) break;
            Origin handed; std::map<std::int64_t, Origin> at;
            Sweep(im, b, e, [&](std::uint32_t pc, std::uint32_t, const Origin* reg, const std::map<std::int64_t, Origin>& mem, const std::set<std::int64_t>&) {
                if (pc + 5 < site || pc > site) return;   // the call instruction that holds `site`
                handed = reg[kArgReg[param]]; at = mem;
            });
            if (handed.k == Origin::Param) { if (hop == 0) fillers[u.starter] = { b, (int)handed.v }; fn = b; param = (int)handed.v; continue; }
            if (handed.k == Origin::Frame) {
                std::map<std::int64_t, Origin>& bl = blocks[u.starter];
                for (const auto& m : at) if (m.first >= handed.v && m.first < handed.v + 0x400 && (m.second.k == Origin::Load || m.second.k == Origin::Addr)) bl[m.first - handed.v] = m.second;
            }
            break;
        }
    }
    // starters run later from a kept copy of the block
    for (const Use& u : uses) {
        if (u.param != 0 || blocks.count(u.starter) || im.Refs(u.starter) > 2) continue;
        for (const auto& f : fillers) {
            auto src = blocks.find(f.first);
            if (src == blocks.end()) continue;
            const std::int64_t lead = KeptBlock(im, u.starter, f.second.first, f.second.second);
            if (lead == INT64_MIN) continue;
            std::map<std::int64_t, Origin> moved;
            for (const auto& m : src->second) moved[m.first + lead] = m.second;
            blocks[u.starter] = std::move(moved);
            break;
        }
    }
    for (const Use& u : uses) {
        Handed h; h.arg = u.arg; h.slot = u.slot;
        h.part = PartName(im, u.part); h.routine = u.part;
        auto bl = blocks.find(u.starter);
        if (bl == blocks.end()) continue;   // not started from a block of the root's pointers
        {
            // the root is the register most of the block was read through
            std::map<int, int> votes;
            for (const auto& m : bl->second) ++votes[m.second.reg];
            int root = -1, best = 0;
            for (const auto& v : votes) if (v.second > best) { best = v.second; root = v.first; }
            auto sl = bl->second.find(u.slot);
            if (sl != bl->second.end() && sl->second.reg == root && best >= 8) { h.root = sl->second.v; h.embedded = sl->second.k == Origin::Addr; h.plus = sl->second.plus; }
        }
        if (!h.part.empty()) out.push_back(std::move(h));
    }
    return out;
}

// The root field handed to `part` as its argument `arg`: -1 unless every use of that argument agrees.
// `inner`: the part may be handed an object inside the one the field points at.
inline std::int64_t RootOf(const std::vector<Handed>& handed, const std::string& part, int arg, bool inner = false) {
    std::int64_t r = -1;
    for (const Handed& h : handed) {
        if (h.part != part || h.arg != arg || h.root < 0 || (h.plus && !inner) || h.embedded) continue;
        if (r >= 0 && r != h.root) return -1;
        r = h.root;
    }
    return r;
}

// The routines reached from `start` through direct calls and jumps, nearest first.
inline std::vector<std::pair<std::uint32_t, std::uint32_t>> Reached(const Image& im, std::uint32_t start, int depth, std::size_t cap) {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    std::vector<std::pair<std::uint32_t, int>> todo{ { start, 0 } };
    std::set<std::uint32_t> seen;
    for (std::size_t i = 0; i < todo.size() && out.size() < cap; ++i) {
        std::uint32_t b, e;
        if (!im.Func(todo[i].first, b, e) || !seen.insert(b).second) continue;
        // a routine's later pieces are listed as starts of their own: nothing outside the routine refers to them
        for (int k = 0; k < 12; ++k) {
            std::uint32_t nb, ne;
            if (!im.Func(e, nb, ne) || nb != e || (im.Refs(nb) && !im.OnlyFrom(nb, b, e))) break;
            e = ne;
        }
        out.push_back({ b, e });
        if (todo[i].second >= depth) continue;
        for (auto c = std::lower_bound(im.calls.begin(), im.calls.end(), std::make_pair(b, (std::uint32_t)0)); c != im.calls.end() && c->first < e; ++c)
            if (c->second < b || c->second >= e) todo.push_back({ c->second, todo[i].second + 1 });
    }
    return out;
}

inline Projection ProjectionOf(const Image& im, const Map& m) {
    Projection p;
    auto wrapper = [&](const char* part, const char* name) -> std::uint32_t {
        for (const Prop& x : m.props) if (x.name == name && x.cls == std::string("functions ") + part) return x.at;
        return 0;
    };
    // the routine that multiplies a vector by four rows 16 bytes apart, then turns two ints into floats twice
    if (const std::uint32_t w = wrapper("ScreenConvert", "Vector3ToScreen")) {
        for (const auto& fn : Reached(im, w, 3, 120)) {
            std::uint32_t avail = 0;
            const std::uint8_t* d = im.code.At(fn.first, &avail);
            if (!d || avail < fn.second - fn.first) continue;
            const std::uint32_t n = fn.second - fn.first;
            std::set<std::int64_t> rows, ints;
            for (std::uint32_t i = 0; i + 7 <= n; ++i) {
                if (d[i] != 0x0F || (d[i + 2] >> 6) != 2 || (d[i + 2] & 7) == 4) continue;
                std::int32_t disp; std::memcpy(&disp, d + i + 3, 4);
                if (d[i + 1] == 0x59 && disp >= 0x1000) rows.insert(disp);
                if (d[i + 1] == 0x2A && disp > 0 && disp < 0x1000 && i >= 1 && (d[i - 1] == 0xF3 || (i >= 2 && d[i - 2] == 0xF3))) ints.insert(disp);
            }
            for (std::int64_t r : rows) {
                if (!rows.count(r + 0x10) || !rows.count(r + 0x20) || !rows.count(r + 0x30)) continue;
                p.matrix = r;
                if (ints.size() == 4 && *ints.rbegin() - *ints.begin() == 12) p.viewport = *ints.begin();
                break;
            }
            if (p.matrix >= 0) break;
        }
    }
    // the camera's position sits near the matrix: three floats, read as eight bytes and four
    if (p.matrix >= 0) if (const std::uint32_t w = wrapper("Camera", "GetPosition")) {
        std::map<std::int64_t, int> beside;
        for (const auto& fn : Reached(im, w, 2, 40)) {
            std::uint32_t avail = 0;
            const std::uint8_t* d = im.code.At(fn.first, &avail);
            if (!d || avail < fn.second - fn.first) continue;
            for (std::uint32_t i = 0; i + 4 <= fn.second - fn.first; ++i) {
                std::int32_t v; std::memcpy(&v, d + i, 4);
                if (v > p.matrix - 0x800 && v < p.matrix + 0x800 && !(v & 3)) ++beside[v];
            }
        }
        for (const auto& kv : beside) if (beside.count(kv.first + 8)) { p.camera = kv.first; break; }
    }
    return p;
}

// mov rcx, [rip+owner] then, within a few instructions, inc dword [rcx+counter]
inline TickSite TickOf(const Image& im, const Map& m) {
    TickSite t;
    for (const Event& ev : m.events) {
        if (ev.name != "ServerLogic") continue;
        for (std::uint32_t r : ev.raisers) {
            std::uint32_t b, e, avail = 0;
            if (!im.Func(r, b, e)) continue;
            const std::uint8_t* c = im.code.At(b, &avail);
            if (!c || avail < e - b) continue;
            const std::uint32_t n = e - b;
            for (std::uint32_t i = 0; i + 7 <= n; ++i) {
                if (c[i] != 0x48 || c[i + 1] != 0x8B || c[i + 2] != 0x0D) continue;
                std::int32_t d = 0; std::memcpy(&d, c + i + 3, 4);
                const std::int64_t g = (std::int64_t)b + i + 7 + d;
                for (std::uint32_t j = i + 7; j + 3 <= n && j < i + 7 + 24; ++j) {
                    if (c[j] != 0xFF) continue;
                    if (c[j + 1] == 0x81 && j + 6 <= n) { std::int32_t o = 0; std::memcpy(&o, c + j + 2, 4); if (o > 0) { t.global = g; t.counter = o; return t; } }
                    if (c[j + 1] == 0x41) { t.global = g; t.counter = c[j + 2]; return t; }
                }
            }
        }
    }
    return t;
}

inline bool Build(const std::uint8_t* file, std::size_t size, Map& out) {
    Image im;
    if (!OpenImage(file, size, im)) return false;
    // Registration routines: the ones that take the address of at least two names.
    std::unordered_map<std::uint32_t, int> named;
    std::unordered_map<std::uint32_t, bool> isName;
    for (const auto& l : im.leas) {
        auto it = isName.find(l.second);
        if (it == isName.end()) it = isName.emplace(l.second, im.Ident(l.second)).first;
        if (!it->second) continue;
        std::uint32_t b, e;
        if (im.Func(l.first, b, e)) ++named[b];
    }
    std::unordered_set<std::uint32_t> cand;
    for (const auto& n : named) if (n.second >= 2) cand.insert(n.first);
    out.candidates = (int)cand.size();
    std::unordered_set<std::uint32_t> called;
    for (const auto& c : im.calls) {
        if (!cand.count(c.second)) continue;
        std::uint32_t b, e;
        if (im.Func(c.first, b, e) && b != c.second && cand.count(b)) called.insert(c.second);
    }
    std::vector<std::uint32_t> roots;
    for (std::uint32_t c : cand) if (!called.count(c)) roots.push_back(c);
    std::sort(roots.begin(), roots.end());
    out.roots = (int)roots.size();
    out.handed = HandedRoots(im, cand);
    out.events = Events(im);
    out.members = Members(im);
    Pairing pr(im, cand);
    std::vector<Pair> pairs;
    for (std::uint32_t r : roots) {
        const std::size_t from = pr.pairs.size();
        pr.Root(r);
        // A block still being filled is seen at every call on the way; the reading that counts is the one
        // the receiving routine settled.
        std::set<std::pair<std::uint32_t, std::uint32_t>> laid;                              // (routine, name) it laid out
        std::map<std::uint32_t, std::uint32_t> handedBy;                                      // a routine -> the routine that handed it names
        for (std::size_t i = from; i < pr.pairs.size(); ++i) {
            const Pair& p = pr.pairs[i];
            laid.insert({ p.fn, p.name });
            if (p.consumer && p.consumer != p.fn) handedBy.emplace(p.consumer, p.fn);
        }
        std::set<std::pair<std::pair<std::uint32_t, std::uint32_t>, std::pair<int, std::int64_t>>> have;
        for (std::size_t i = from; i < pr.pairs.size(); ++i) {
            const Pair& p = pr.pairs[i];
            if (!p.settled && (pr.settled.count(p.slot) || pr.settled.count(p.valueSlot))) continue;
            // The routine a block was handed to laid the same name out again in a block of its own: that
            // one is nearer the routine that attaches the names, and is the one read.
            if (p.consumer && p.consumer != p.fn && laid.count({ p.consumer, p.name })) continue;
            // The first routine the name was handed to is the class's own; the ones further in are shared
            // by every class with the same kinds of property.
            Pair q = p;
            q.outer = p.consumer;
            std::uint32_t cur = p.fn;
            for (int hop = 0; hop < 6; ++hop) {
                auto up = handedBy.find(cur);
                if (up == handedBy.end()) break;
                q.outer = cur; cur = up->second;
            }
            if (have.insert({ { p.name, p.list }, { (int)p.value.k, p.value.v } }).second) pairs.push_back(q);
        }
    }
    out.pairs = (int)pairs.size();
    // names attached one at a time, each with its own wrapper: the functions of the interface's parts
    std::vector<Attach> alone;
    {
        std::set<std::pair<std::uint32_t, std::uint32_t>> paired, have;
        for (const Pair& p : pairs) paired.insert({ p.root, p.name });
        for (const Attach& a : pr.attach) if (a.closure && !paired.count({ a.root, a.name }) && have.insert({ a.fn, a.name }).second) alone.push_back(a);
    }
    // where each name's wrapper may be: pushed as a closure, or inside a routine only that name is handed to
    std::map<std::uint32_t, std::set<std::uint32_t>> handed;
    for (const Attach& a : pr.attach) if (!a.closure) handed[a.target].insert(a.name);
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::uint32_t>> closures, privates;
    for (const Attach& a : pr.attach) {
        auto& v = a.closure ? closures[{ a.root, a.name }] : privates[{ a.root, a.name }];
        if (!a.closure && handed[a.target].size() != 1) continue;
        if (std::find(v.begin(), v.end(), a.target) == v.end()) v.push_back(a.target);
    }
    // what a function was given to keep, as the root field it came from
    std::map<std::uint32_t, std::map<std::uint32_t, std::vector<Origin>>> kept;
    auto keep = [&](Prop& q, std::uint32_t fn, std::uint32_t target, std::uint32_t name) {
        auto kp = kept.find(fn);
        if (kp == kept.end()) kp = kept.emplace(fn, Captures(im, fn)).first;
        auto cp = kp->second.find(target);
        if (cp == kp->second.end()) cp = kp->second.find(name);
        if (cp != kp->second.end()) {
            for (std::size_t w = 0; w < cp->second.size(); ++w) {
                const Origin& o = cp->second[w];
                std::string as;
                if (o.k == Origin::Param) {
                    as = "arg" + std::to_string(o.v);
                    for (const Handed& h : out.handed) {
                        if (h.routine != fn || h.arg != (int)o.v || h.root < 0) continue;
                        as = h.embedded ? "(root" + Hex(h.root) + ")" : "[root" + Hex(h.root) + "]";
                        if (h.plus) as = "(" + as + Hex(h.plus) + ")";
                        if (w == 0) q.root = h.root;
                        break;
                    }
                } else if (o.param >= 0) as = (o.k == Origin::Load ? "[arg" : "(arg") + std::to_string(o.param) + Hex(o.v) + (o.k == Origin::Load ? "]" : ")");
                if (as.empty()) continue;
                const std::string from = w ? "[cap" + Hex((std::int64_t)w * 8) + "]" : std::string("[cap]");
                for (std::size_t at = q.text.find(from); at != std::string::npos; at = q.text.find(from, at + as.size())) q.text.replace(at, from.size(), as);
            }
        }
    };
    BodyReader rd(im);
    using Key = std::array<std::uint32_t, 3>;   // the class's routine, the routine that laid the names out, the list's name
    std::map<Key, std::vector<const Pair*>> groups;
    std::vector<Key> order;
    for (const Pair& p : pairs) {
        const Key key = p.list ? Key{ 0, p.fn, p.list } : Key{ p.outer, p.fn, 0 };
        if (!groups.count(key)) order.push_back(key);
        groups[key].push_back(&p);
    }
    out.groups = (int)order.size();
    std::unordered_map<std::uint32_t, std::string> labels;
    for (const auto& key : order) {
        const auto& items = groups[key];
        auto li = labels.find(key[0]);
        if (li == labels.end()) li = labels.emplace(key[0], key[0] ? ClassOf(im, key[0]) : std::string()).first;
        std::string label = li->second;
        const bool list = key[2] != 0;
        if (list) {
            std::string n;
            label = "enum " + (im.Ident(key[2], &n) && n[0] >= 'A' && n[0] <= 'Z' ? n : std::string("(unnamed)"));
            ++out.lists; out.listed += (int)items.size();
        }
        bool allUpper = true;
        std::vector<std::string> names(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) {
            im.Ident(items[i]->name, &names[i]);
            for (char c : names[i]) if (c >= 'a' && c <= 'z') { allUpper = false; break; }
        }
        std::vector<Prop> rows;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const Pair& p = *items[i];
            Prop q; q.name = names[i]; q.group = key[0] ? key[0] : key[1];
            switch (p.value.k) {
            case Bound::Imm: {
                const bool lower = !q.name.empty() && q.name[0] >= 'a' && q.name[0] <= 'z';
                if (!list && !label.empty() && lower && p.value.v >= 0 && p.value.v < 0x4000 && !allUpper) { q.kind = Prop::Member; q.off = p.value.v; q.text = "member " + Hex(p.value.v); }
                else { q.kind = Prop::Constant; q.constant = p.value.v; q.text = "= " + std::to_string(p.value.v); }
                break;
            }
            case Bound::Global: {
                // set when the game starts; what the file holds is its value until then
                q.kind = Prop::Constant; q.global = (std::uint32_t)p.value.v;
                std::uint32_t avail = 0;
                const std::uint8_t* d = im.code.At(q.global, &avail);
                std::int32_t v = 0;
                if (d && avail >= 4) std::memcpy(&v, d, 4);
                q.constant = v;
                q.text = "= [exe+" + Hex(q.global).substr(1) + "]:4" + (v ? " (" + std::to_string(v) + " in the file)" : std::string());
                break;
            }
            case Bound::CodeAddr: DescribeCode(rd, (std::uint32_t)p.value.v, q); break;
            case Bound::Inline: {
                std::vector<std::uint32_t> ts;
                auto c = closures.find({ p.root, p.name });
                if (c != closures.end()) ts = c->second;
                auto pv = privates.find({ p.root, p.name });
                if (pv != privates.end()) {
                    for (std::uint32_t t : pv->second) {
                        std::uint32_t b, e;
                        if (!im.Func(t, b, e)) continue;
                        for (auto it = std::lower_bound(im.leas.begin(), im.leas.end(), std::make_pair(b, (std::uint32_t)0)); it != im.leas.end() && it->first < e; ++it) {
                            const std::uint32_t x = it->second;
                            if (!im.code.InCode(x) || std::find(ts.begin(), ts.end(), x) != ts.end()) continue;
                            if (im.OnlyFrom(x, b, e)) ts.push_back(x);
                        }
                    }
                }
                int best = -1;
                for (std::size_t k = 0; k < ts.size() && k < 6 && best < 3; ++k) {
                    Prop cand2 = q;
                    const int score = DescribeInline(rd, ts[k], cand2);
                    if (score > best) { best = score; q = cand2; }
                }
                if (best < 0) { q.kind = Prop::Lost; q.text = "wrapper not found"; }
                else if (label.empty()) label = ClassOf(im, q.at, 4);
                break;
            }
            default: q.kind = Prop::Other; q.text = p.value.k == Bound::Str ? "name" : "data"; break;
            }
            rows.push_back(std::move(q));
        }
        // The object a wrapper checks it was handed is the class itself; the routine the names went to
        // may register several.
        std::vector<std::pair<std::string, int>> seenTypes; int asked = 0;
        for (const Prop& q : rows) {
            if (!q.at || q.kind < Prop::Value || q.kind > Prop::Reads || asked >= 8) continue;
            ++asked;
            const std::string c = ClassOf(im, q.at, 4);
            if (c.empty()) continue;
            auto have = std::find_if(seenTypes.begin(), seenTypes.end(), [&](const std::pair<std::string, int>& x) { return x.first == c; });
            if (have == seenTypes.end()) seenTypes.push_back({ c, 1 }); else ++have->second;
        }
        for (const auto& t : seenTypes) if (t.second >= 2 && t.second * 2 > asked) label = t.first;
        // Functions are named in capitals, properties are not: a function's name on a plain field means
        // the names of this group sit one off from their values.
        bool unsettled = false;
        for (const Prop& q : rows) if (!list && !q.name.empty() && q.name[0] >= 'A' && q.name[0] <= 'Z' && !allUpper && (q.kind == Prop::Field || q.kind == Prop::Member)) unsettled = true;
        if (unsettled) { ++out.unsettled; for (Prop& q : rows) q.unsettled = true; }
        // one function attached by a routine of its own belongs to the part that laid its name out
        if (label.empty() && !list && rows.size() == 1 && rows[0].at && rows[0].kind >= Prop::Value && rows[0].kind <= Prop::Method
            && !rows[0].name.empty() && rows[0].name[0] >= 'A' && rows[0].name[0] <= 'Z' && !allUpper) {
            const std::string part = PartName(im, key[1]);
            if (!part.empty()) {
                label = "functions " + part; rows[0].group = key[1];
                keep(rows[0], key[1], rows[0].at, items[0]->name);
                ++out.functions;
            }
        }
        if (!label.empty()) ++out.labelled;
        for (Prop& q : rows) { q.cls = label; ++out.kinds[q.kind]; out.props.push_back(std::move(q)); }
    }
    std::map<std::uint32_t, std::string> parts;
    for (const Attach& a : alone) {
        Prop q; q.group = a.fn;
        if (!im.Ident(a.name, &q.name)) continue;
        DescribeInline(rd, a.target, q);
        keep(q, a.fn, a.target, a.name);
        auto pn = parts.find(a.fn);
        if (pn == parts.end()) pn = parts.emplace(a.fn, PartName(im, a.fn)).first;
        q.cls = "functions " + (pn->second.empty() ? std::string("(unnamed)") : pn->second);
        ++out.kinds[q.kind]; ++out.functions;
        out.props.push_back(std::move(q));
    }
    out.projection = ProjectionOf(im, out);
    out.tick = TickOf(im, out);
    return true;
}

// The field a property of a class is, when it is one field: its offset and width.
// A function of the interface that hands back one value read from the game, by its name: nullptr
// unless exactly one function carries the name.
inline const Prop* FindFunction(const Map& m, const std::string& name) {
    const Prop* hit = nullptr;
    for (const Prop& p : m.props) {
        if (p.name != name || p.cls.compare(0, 10, "functions ") != 0) continue;
        if (hit) return nullptr;
        hit = &p;
    }
    return hit && hit->kind == Prop::Value && !hit->path.empty() ? hit : nullptr;
}

inline const Prop* Find(const Map& m, const std::string& cls, const std::string& name) {
    const Prop* hit = nullptr;
    for (const Prop& p : m.props) {
        if (p.name != name || p.cls != cls || p.off < 0 || p.kind > Prop::Value || p.unsettled) continue;
        if (hit && (hit->off != p.off || hit->size != p.size)) return nullptr;   // two answers: neither is trusted
        hit = &p;
    }
    return hit;
}

// A named number of one of the interface's lists, e.g. ("ChatType", "PUBLIC").
inline bool Number(const Map& m, const std::string& list, const std::string& name, std::int64_t& out, std::uint32_t* global = nullptr) {
    const std::string cls = "enum " + list;
    for (const Prop& p : m.props) {
        if (p.kind != Prop::Constant || p.name != name || p.cls != cls) continue;
        out = p.constant;
        if (global) *global = p.global;
        return true;
    }
    return false;
}

inline std::string Text(const Map& m) {
    static const char* kKind[] = { "member", "field", "value", "test", "reads", "method", "const", "lost", "other" };
    std::string s;
    char b[256];
    std::snprintf(b, sizeof(b), "bindings: %d registration routines (%d roots), %d names paired, %d groups (%d with a class, %d unsettled), %d lists of %d named numbers, %d functions\n",
                  m.candidates, m.roots, m.pairs, m.groups, m.labelled, m.unsettled, m.lists, m.listed, m.functions);
    s += b;
    for (int k = 0; k < 9; ++k) { std::snprintf(b, sizeof(b), "  %-7s %d\n", kKind[k], m.kinds[k]); s += b; }
    for (const Handed& h : m.handed) {
        char plus[32] = "";
        if (h.plus) std::snprintf(plus, sizeof(plus), "+0x%llx", (unsigned long long)h.plus);
        if (h.root >= 0) std::snprintf(b, sizeof(b), "  handed %-24s arg %d = %sroot+0x%llx%s%s   (block +0x%llx)\n", h.part.c_str(), h.arg, h.embedded ? "" : "[", (unsigned long long)h.root, h.embedded ? "" : "]", plus, (unsigned long long)h.slot);
        else std::snprintf(b, sizeof(b), "  handed %-24s arg %d = not traced   (block +0x%llx)\n", h.part.c_str(), h.arg, (unsigned long long)h.slot);
        s += b;
    }
    std::snprintf(b, sizeof(b), "  tick  owner [exe+0x%llx]   counter +0x%llx\n", (unsigned long long)m.tick.global, (unsigned long long)m.tick.counter);
    s += b;
    std::snprintf(b, sizeof(b), "  projection  matrix world+0x%llx   viewport worlds+0x%llx   camera world+0x%llx\n", (unsigned long long)m.projection.matrix, (unsigned long long)m.projection.viewport, (unsigned long long)m.projection.camera);
    s += b;
    for (std::size_t i = 0; i < m.members.size(); ++i) {
        const Member& mb = m.members[i];
        std::snprintf(b, sizeof(b), "  member %2d root+0x%x   size 0x%x   maker %x   table %x  ", (int)i, mb.field, mb.size, mb.maker, mb.table);
        s += b;
        for (const Handed& h : m.handed) if (h.root == (std::int64_t)mb.field && !h.embedded && !h.plus && s.find(" " + h.part + ";", s.rfind('\n')) == std::string::npos) s += " " + h.part + ";";
        s += "\n";
    }
    for (const Event& ev : m.events) {
        std::snprintf(b, sizeof(b), "  event %-28s record exe+%x   in", ev.name.c_str(), ev.record);
        s += b;
        for (std::uint32_t r : ev.raisers) { std::snprintf(b, sizeof(b), " %x", r); s += b; }
        if (ev.inside >= 0) { std::snprintf(b, sizeof(b), "   object = the game's record +0x%llx", (unsigned long long)ev.inside); s += b; }
        s += "\n";
    }
    std::vector<const Prop*> rows;
    for (const Prop& p : m.props) rows.push_back(&p);
    std::stable_sort(rows.begin(), rows.end(), [](const Prop* a, const Prop* c) {
        if (a->cls.empty() != c->cls.empty()) return c->cls.empty();
        if (a->cls != c->cls) return a->cls < c->cls;
        return a->group < c->group;
    });
    std::string lastCls; std::uint32_t lastGroup = 0xFFFFFFFF;
    for (const Prop* p : rows) {
        if (p->cls != lastCls || p->group != lastGroup) {
            std::snprintf(b, sizeof(b), "== %s   (handed to %x)%s\n", p->cls.empty() ? "unlabelled" : p->cls.c_str(), p->group, p->unsettled ? "   unsettled" : "");
            s += b; lastCls = p->cls; lastGroup = p->group;
        }
        std::snprintf(b, sizeof(b), "  %-30s %-6s ", p->name.c_str(), kKind[p->kind]);
        s += b; s += p->text;
        if (p->off >= 0 && p->kind != Prop::Member) { std::snprintf(b, sizeof(b), "   = +0x%llx:%d", (unsigned long long)p->off, p->size); s += b; }
        if (p->at) { std::snprintf(b, sizeof(b), "   @%x", p->at); s += b; }
        s += "\n";
    }
    return s;
}

}  // namespace rtx::bindings

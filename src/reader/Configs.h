#pragma once
// The game's cache record formats, read from the game's own decoders.
//
// Every kind of record the game loads (items, NPCs, scenery, and the smaller kinds) is a class with
// four routines in a row: destroy, decode one opcode, decode a whole record, after decode. The whole
// record routine is shared: it reads one byte and hands it to "decode one opcode" until the byte is
// zero. That loop is found by its shape, and every table holding it names one record kind.
//
// A kind's "decode one opcode" routine is then walked once per opcode value with the opcode known,
// so the walk goes down that opcode's branch only. Along the way every move of the buffer's read
// position is noted: a fixed number of bytes, a short-or-long number, a text, a counted repeat. The
// result per opcode is its shape (cache/GameFormat.h), or ? where the read was not followed.
//
// Nothing here is tied to a build: no address, no field offset beyond the buffer's own two fields
// (data, position), which every reader in the exe uses.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "Bindings.h"

namespace rtx::configs {

using rtx::bindings::Image;
using rtx::paths::K;
using rtx::paths::M;
using rtx::paths::Op;
using rtx::paths::Opnd;

struct Format {
    std::uint32_t table = 0, decoder = 0;
    std::map<int, std::string> shape;   // opcode -> shape, for every opcode the routine handles
    std::map<int, std::set<std::int64_t>> wrote;   // opcode -> the object's fields its branch writes
    std::string kind;                   // the interface's class for these records, when one fits
    std::map<int, std::string> field;   // opcode -> the interface's name(s) for what it writes
};

struct V {
    enum Kind : std::uint8_t { None, Num, Buf, Obj, Pos, Data, Ptr, Read } k = None;
    std::int64_t v = 0; int epoch = 0;
};
struct State {
    V reg[16];
    std::map<std::int64_t, V> frame;
    std::int64_t cur = 0; int epoch = 0;
    bool flags = false, text = false, wrote = false;
    std::uint64_t fa = 0, fb = 0;
    std::string ev;
    std::set<std::int64_t> st;   // the object's fields written
    std::set<std::uint32_t> seen;
    std::uint32_t pc = 0;
};

inline void Fixed(std::string& ev, std::int64_t n) {
    if (n < 0 || n > 64) { ev += '?'; return; }
    while (n >= 8) { ev += 'q'; n -= 8; }
    if (n >= 4) { ev += 'i'; n -= 4; }
    if (n == 3) { ev += 't'; n = 0; }
    if (n == 2) { ev += 'w'; n = 0; }
    if (n == 1) ev += 'b';
}
inline int Bytes(const std::string& s) {
    int n = 0;
    for (char c : s) { switch (c) { case 'b': n += 1; break; case 'w': n += 2; break; case 't': n += 3; break; case 'i': n += 4; break; case 'q': n += 8; break; default: return -1; } }
    return n;
}

class Walker {
public:
    explicit Walker(const Image& im) : im_(im) {}

    // Every way through `start` with the opcode known (kReader: a routine handed the buffer in rcx;
    // kPart: one handed the object and the buffer, no opcode). Each path's reads, with a trailing !
    // when it wrote to the object. False when the walk gave up.
    enum { kReader = -1, kPart = -2 };
    bool Paths(std::uint32_t start, int opcode, std::set<std::string>& out, int depth = 0, std::set<std::int64_t>* wrote = nullptr) {
        State s0;
        if (opcode == kReader) s0.reg[1] = { V::Buf };
        else { s0.reg[1] = { V::Obj }; s0.reg[2] = { V::Buf }; if (opcode >= 0) s0.reg[8] = { V::Num, opcode }; }
        s0.pc = start;
        std::vector<State> stack; stack.push_back(std::move(s0));
        int steps = 0, paths = 0;
        while (!stack.empty()) {
            State s = std::move(stack.back()); stack.pop_back();
            bool dropped = false;
            for (;;) {
                if (++steps > 60000) return false;
                if (!s.seen.insert(s.pc).second) {
                    if (s.text) dropped = true; else s.ev += '*';   // going round while looking for a text's end is no repeat of the record's
                    break;
                }
                std::uint32_t avail = 0;
                const std::uint8_t* p = im_.code.At(s.pc, &avail);
                Op op;
                if (!p || !im_.code.InCode(s.pc) || !rtx::paths::DecodeOp(p, avail, s.pc, op)) { s.ev += '?'; break; }
                const std::uint32_t next = s.pc + op.len;
                if (op.m == M::Ret || op.m == M::Trap) break;
                if (op.m == M::Jmp) {
                    if (op.target) {
                        if (opcode >= 0 && (op.target < start || op.target >= start + 0x6000)) {   // handed on to another routine
                            if (s.reg[1].k == V::Buf) s.ev += depth < 3 ? ReaderShape(op.target, depth + 1) : std::string("?");
                            else if (s.reg[2].k == V::Buf) { s.ev += depth < 3 ? PartShape(op.target, depth + 1) : std::string("?"); s.wrote = true; }
                            else if (s.reg[1].k == V::Obj) s.wrote = true;
                            break;
                        }
                        s.pc = op.target; continue;
                    }
                    const V t = op.o[0].k == K::Reg && op.o[0].reg < 16 ? s.reg[op.o[0].reg] : V{};
                    if (t.k != V::Num) break;
                    s.pc = (std::uint32_t)t.v; continue;
                }
                if (op.m == M::Jcc) {
                    if (s.flags) { s.pc = Taken(op.cc, s.fa, s.fb) ? op.target : next; continue; }
                    State other = s; other.pc = op.target;
                    stack.push_back(std::move(other));
                    if (stack.size() > 600) return false;
                    s.pc = next; continue;
                }
                if (op.m == M::Call) {
                    const V rc = s.reg[1], rd = s.reg[2];
                    if (rc.k == V::Buf && op.target) {
                        const std::string r = depth < 3 ? ReaderShape(op.target, depth + 1) : std::string("?");
                        const int n = Bytes(r);
                        s.ev += r;
                        if (n >= 0) s.cur += n; else { ++s.epoch; s.cur = 0; }
                    } else if (rc.k == V::Buf) { s.ev += '?'; ++s.epoch; s.cur = 0; }
                    else if (rd.k == V::Buf && op.target) {
                        // the buffer may only be left over in rdx: the routine is a part of the decoder when it reads
                        const std::string r = depth < 3 ? PartShape(op.target, depth + 1) : std::string("?");
                        if (!r.empty()) { s.ev += r; ++s.epoch; s.cur = 0; }
                        s.wrote = true;
                    } else if (rd.k == V::Buf) { s.ev += '?'; ++s.epoch; s.cur = 0; }
                    else if (rc.k == V::Obj) s.wrote = true;
                    if (rc.k == V::Obj) s.st.insert(rc.v);   // a field handed to a routine: a text or a list being filled
                    for (int r : { 0, 1, 2, 8, 9, 10, 11 }) s.reg[r] = {};
                    s.flags = false; s.pc = next; continue;
                }
                Step(s, op, p);
                s.pc = next;
            }
            if (!dropped) out.insert(s.ev + (s.wrote ? "!" : ""));
            if (wrote) wrote->insert(s.st.begin(), s.st.end());
            if (++paths > 400) return false;
        }
        return true;
    }

    // What a routine handed the buffer takes from it: a fixed run, m or n, s, or ?.
    std::string ReaderShape(std::uint32_t target, int depth) {
        auto it = readers_.find(target);
        if (it != readers_.end()) return it->second;
        readers_[target] = "?";
        std::set<std::string> paths, plain;
        std::string r = "?";
        if (Paths(target, -1, paths, depth)) {
            for (std::string p : paths) { if (!p.empty() && p.back() == '!') p.pop_back(); plain.insert(p); }
            if (plain.size() == 1 && plain.begin()->find_first_of("?*") == std::string::npos) r = *plain.begin();
            else {
                std::set<int> sizes; bool text = false, other = false;
                for (const std::string& p : plain) {
                    const int n = Bytes(p);
                    if (n >= 0) sizes.insert(n);
                    else if (p.find('s') != std::string::npos && p.find('?') == std::string::npos) text = true;
                    else other = true;
                }
                if (text && !other) r = "s";
                else if (!text && !other && sizes == std::set<int>{ 2, 4 }) r = "m";
                else if (!text && !other && sizes == std::set<int>{ 1, 2 }) r = "n";
            }
        }
        readers_[target] = r;
        return r;
    }

    // What a routine handed the object and the buffer reads: nothing (the buffer was only left over
    // in the register), a shape, or ?.
    std::string PartShape(std::uint32_t target, int depth);

private:
    static bool Taken(int cc, std::uint64_t a, std::uint64_t b) {
        const std::int64_t sa = (std::int32_t)a, sb = (std::int32_t)b;
        const std::uint32_t ua = (std::uint32_t)a, ub = (std::uint32_t)b;
        switch (cc & 15) {
            case 2: return ua < ub;  case 3: return ua >= ub; case 4: return ua == ub; case 5: return ua != ub;
            case 6: return ua <= ub; case 7: return ua > ub;  case 8: return (std::int32_t)(ua - ub) < 0; case 9: return (std::int32_t)(ua - ub) >= 0;
            case 12: return sa < sb; case 13: return sa >= sb; case 14: return sa <= sb; case 15: return sa > sb;
            default: return false;
        }
    }
    static bool IsFrame(const Opnd& o) { return o.k == K::Mem && !o.rip && !o.seg && o.index == rtx::paths::kNoReg && (o.base == rtx::paths::kRsp || o.base == rtx::paths::kRbp); }
    static std::int64_t FrameKey(const Opnd& o) { return ((std::int64_t)o.base << 40) ^ (o.disp & 0xFFFFFFFFFFll); }
    V RegOf(const State& s, int r) const { return r >= 0 && r < 16 ? s.reg[r] : V{}; }

    // The address a memory operand names.
    V Addr(const State& s, const Opnd& o) const {
        if (o.rip) return { V::Num, o.disp };
        if (o.seg || o.base == rtx::paths::kNoReg) return {};
        const V b = RegOf(s, o.base);
        if (o.index != rtx::paths::kNoReg) {
            const V x = RegOf(s, o.index);
            if (b.k == V::Num && x.k == V::Num) return { V::Num, b.v + x.v * o.scale + o.disp };
            if (o.scale == 1 && ((b.k == V::Pos && x.k == V::Data) || (b.k == V::Data && x.k == V::Pos) || b.k == V::Ptr || x.k == V::Ptr)) return { V::Ptr };
            return {};
        }
        if (b.k == V::Num || b.k == V::Obj) return { b.k, b.v + o.disp };
        if (b.k == V::Pos) return { V::Pos, b.v + o.disp, b.epoch };
        if (b.k == V::Ptr) return { V::Ptr };
        return {};
    }
    // What a memory operand holds.
    V Load(const State& s, const Opnd& o) const {
        if (o.rip || o.seg) return {};
        if (IsFrame(o)) { auto it = s.frame.find(FrameKey(o)); return it == s.frame.end() ? V{} : it->second; }
        const V b = RegOf(s, o.base);
        if (b.k == V::Buf && o.index == rtx::paths::kNoReg) {
            if (o.disp == 0x18) return { V::Pos, s.cur, s.epoch };
            if (o.disp == 0x10) return { V::Data };
            return {};
        }
        const V a = Addr(s, o);
        if (a.k == V::Ptr) return { V::Read };
        if (a.k == V::Num && o.index != rtx::paths::kNoReg && im_.code.InCode((std::uint32_t)a.v)) {   // a switch's tables sit in the code
            std::uint32_t avail = 0;
            const std::uint8_t* p = im_.code.At((std::uint32_t)a.v, &avail);
            if (p && avail >= 4) { std::uint32_t v = 0; std::memcpy(&v, p, o.size == 1 ? 1 : 4); return { V::Num, (std::int64_t)v }; }
        }
        return {};
    }
    V Value(const State& s, const Opnd& o) const {
        if (o.k == K::Reg) return RegOf(s, o.reg);
        if (o.k == K::Imm) return { V::Num, o.imm };
        if (o.k == K::Mem) return Load(s, o);
        return {};
    }
    void SetReg(State& s, const Opnd& o, V v) const {
        if (o.k != K::Reg || o.reg < 0 || o.reg >= 16) return;
        if (v.k == V::Num && o.size == 4) v.v &= 0xFFFFFFFFll;
        s.reg[o.reg] = v;
    }
    // A write of the buffer's position: the bytes just read.
    void Moved(State& s, const V& v) const {
        if (s.text) { s.text = false; ++s.epoch; s.cur = 0; return; }
        if (v.k == V::Pos && v.epoch == s.epoch && v.v >= s.cur) { Fixed(s.ev, v.v - s.cur); s.cur = v.v; return; }
        s.ev += '?'; ++s.epoch; s.cur = 0;
    }
    void Step(State& s, const Op& op, const std::uint8_t* p) const {
        const Opnd& a = op.o[0]; const Opnd& b = op.o[1];
        const bool toBuf = a.k == K::Mem && !a.rip && !a.seg && a.index == rtx::paths::kNoReg && RegOf(s, a.base).k == V::Buf && a.disp == 0x18;
        switch (op.m) {
            case M::Mov: case M::Movzx: case M::Movsx:
                if (a.k == K::Reg) { SetReg(s, a, Value(s, b)); return; }
                if (a.k == K::Mem) {
                    const V v = Value(s, b);
                    if (IsFrame(a)) s.frame[FrameKey(a)] = v;
                    else if (toBuf) Moved(s, v);
                    else if (Addr(s, a).k == V::Obj) { s.wrote = true; s.st.insert(Addr(s, a).v); }
                }
                return;
            case M::Lea: SetReg(s, a, Addr(s, b)); return;
            case M::Add: case M::Sub: case M::Inc: case M::Dec: {
                const V k = op.m == M::Inc || op.m == M::Dec ? V{ V::Num, 1 } : Value(s, b);
                const std::int64_t sign = op.m == M::Add || op.m == M::Inc ? 1 : -1;
                if (a.k == K::Mem) {
                    s.flags = false;
                    if (toBuf) { if (!s.text && k.k == V::Num && sign > 0) { Fixed(s.ev, k.v); s.cur += k.v; } else Moved(s, {}); }
                    else if (Addr(s, a).k == V::Obj) { s.wrote = true; s.st.insert(Addr(s, a).v); }
                    return;
                }
                const V v = Value(s, a);
                s.flags = op.m == M::Sub && v.k == V::Num && k.k == V::Num;
                if (s.flags) { s.fa = (std::uint64_t)v.v; s.fb = (std::uint64_t)k.v; }
                if (k.k == V::Num && (v.k == V::Num || v.k == V::Obj)) SetReg(s, a, { v.k, v.v + sign * k.v });
                else if (k.k == V::Num && v.k == V::Pos) SetReg(s, a, { V::Pos, v.v + sign * k.v, v.epoch });
                else if (op.m == M::Add && ((v.k == V::Pos && k.k == V::Data) || (v.k == V::Data && k.k == V::Pos) || v.k == V::Ptr)) SetReg(s, a, { V::Ptr });
                else SetReg(s, a, {});
                return;
            }
            case M::Cmp: {
                const V v = Value(s, a), k = Value(s, b);
                s.flags = false;
                if (a.k == K::Mem && a.rip && b.k == K::Imm && (std::uint32_t)b.imm == 0x03020100u) { s.flags = true; s.fa = s.fb = 0; }   // the host byte order test before a swap
                else if (v.k == V::Num && k.k == V::Num) { s.flags = true; s.fa = (std::uint64_t)v.v; s.fb = (std::uint64_t)k.v; }
                else if (a.k == K::Mem && a.size == 1 && b.k == K::Imm && b.imm == 0 && Addr(s, a).k == V::Ptr && !s.text) { s.text = true; s.ev += 's'; }   // looking for a text's end
                return;
            }
            case M::Test: {
                const V v = Value(s, a), k = Value(s, b);
                s.flags = v.k == V::Num && k.k == V::Num;
                if (s.flags) { s.fa = (std::uint64_t)(v.v & k.v); s.fb = 0; }
                return;
            }
            case M::Xor:
                s.flags = false;
                if (a.k == K::Reg && b.k == K::Reg && a.reg == b.reg) { SetReg(s, a, { V::Num, 0 }); return; }
                break;
            case M::And: case M::Shl: case M::Shr: {
                const V v = Value(s, a), k = Value(s, b);
                s.flags = false;
                if (a.k == K::Reg && v.k == V::Num && k.k == V::Num) {
                    SetReg(s, a, { V::Num, op.m == M::And ? (v.v & k.v) : op.m == M::Shl ? (std::int64_t)((std::uint64_t)v.v << (k.v & 63)) : (std::int64_t)((std::uint64_t)v.v >> (k.v & 63)) });
                    return;
                }
                break;
            }
            case M::Push: case M::Pop: case M::Nop:
                if (op.m == M::Pop && a.k == K::Reg && a.reg < 16) s.reg[a.reg] = {};
                return;
            default: break;
        }
        if (p[0] == 0x48 && p[1] == 0x98) return;                                  // widening rax keeps a small number
        if (p[0] == 0x48 && p[1] == 0x63 && a.k == K::Reg && b.k == K::Reg) { SetReg(s, a, RegOf(s, b.reg)); return; }
        if (op.m != M::Cvt && op.m != M::Unknown) s.flags = false;
        if (a.k == K::Mem && Addr(s, a).k == V::Obj) { s.wrote = true; s.st.insert(Addr(s, a).v); }
        if (a.k == K::Mem && toBuf) Moved(s, {});
        if (a.k == K::Reg && a.reg >= 0 && a.reg < 16) s.reg[a.reg] = {};
        if (op.clobber1 >= 0 && op.clobber1 < 16) s.reg[op.clobber1] = {};
        if (op.clobber2 >= 0 && op.clobber2 < 16) s.reg[op.clobber2] = {};
    }

    const Image& im_;
    std::map<std::uint32_t, std::string> readers_, parts_;
};

// One opcode's shape from the ways through its branch: one way, or a count and what repeats.
inline std::string ShapeOf(const std::set<std::string>& paths) {
    std::set<std::string> plain;
    for (std::string p : paths) { if (!p.empty() && p.back() == '!') p.pop_back(); plain.insert(p); }
    for (const std::string& p : plain) if (p.find('?') != std::string::npos) return "?";
    if (plain.size() == 1) return plain.begin()->find('*') == std::string::npos ? *plain.begin() : std::string("?");
    std::string loop;
    for (const std::string& p : plain) if (!p.empty() && p.back() == '*') { if (!loop.empty()) return "?"; loop = p.substr(0, p.size() - 1); }
    if (loop.empty() || loop.find('*') != std::string::npos) return "?";
    std::string head;   // the shortest way: the count read and nothing repeated
    bool first = true;
    for (const std::string& p : plain) if (p.find('*') == std::string::npos && (first || p.size() < head.size())) { head = p; first = false; }
    if (first || head.empty() || head.size() >= loop.size() || loop.compare(0, head.size(), head) != 0) return "?";
    if (std::string("bwmn").find(head.back()) == std::string::npos) return "?";
    for (const std::string& p : plain) if (p != head && p != loop && p != loop + "*") return "?";
    return head + "(" + loop.substr(head.size()) + ")";
}

inline std::string Walker::PartShape(std::uint32_t target, int depth) {
    auto it = parts_.find(target);
    if (it != parts_.end()) return it->second;
    parts_[target] = "?";
    std::set<std::string> paths;
    const std::string r = Paths(target, kPart, paths, depth) ? ShapeOf(paths) : std::string("?");
    parts_[target] = r;
    return r;
}

inline std::vector<Format> Read(const Image& im) {
    std::vector<Format> out;
    if (!im.code.base) return out;
    std::uint32_t lfanew = 0; std::memcpy(&lfanew, im.code.base + 0x3C, 4);
    std::uint64_t imageBase = 0; std::memcpy(&imageBase, im.code.base + lfanew + 24 + 24, 8);
    // the shared loop: within its first bytes a byte is loaded and handed to the object's second routine
    std::set<std::uint32_t> loops;
    for (const auto& sec : im.code.secs) {
        if (!sec.exec) continue;
        const std::uint8_t* d = im.code.base + sec.raw;
        for (std::uint32_t i = 0; i + 3 <= sec.size; ++i) {
            if (d[i] != 0xFF || d[i + 1] != 0x50 || d[i + 2] != 0x08) continue;
            std::uint32_t b, e;
            if (!im.Func(sec.rva + i, b, e) || sec.rva + i - b > 0x90) continue;
            bool byteLoad = false, zeroTest = false, position = false;
            const std::uint8_t* h = d + (b - sec.rva);
            for (std::uint32_t k = 0; k + 4 <= sec.rva + i - b; ++k) {
                if (h[k] == 0x0F && h[k + 1] == 0xB6) byteLoad = true;
                if (h[k] == 0x45 && (h[k + 1] == 0x85 || h[k + 1] == 0x84) && h[k + 2] == 0xC0) zeroTest = true;
                if ((h[k] == 0x48 || h[k] == 0x4C) && h[k + 1] == 0x8B && (h[k + 2] & 0xC0) == 0x40 && h[k + 3] == 0x18) position = true;
            }
            if (byteLoad && zeroTest && position) loops.insert(b);
        }
    }
    if (loops.empty()) return out;
    auto code = [&](std::uint64_t v, std::uint32_t& rva) {
        if (v < imageBase || v - imageBase > 0xFFFFFFFFull) return false;
        rva = (std::uint32_t)(v - imageBase);
        return im.code.InCode(rva);
    };
    Walker w(im);
    std::set<std::uint32_t> done;
    for (const auto& sec : im.code.secs) {
        if (!sec.data) continue;
        const std::uint8_t* d = im.code.base + sec.raw;
        for (std::uint32_t i = 0; i + 32 <= sec.size; i += 8) {
            std::uint64_t q[4]; std::memcpy(q, d + i, 32);
            std::uint32_t r[4];
            if (!code(q[2], r[2]) || !loops.count(r[2]) || !code(q[0], r[0]) || !code(q[1], r[1]) || !code(q[3], r[3])) continue;
            if (!im.IsStart(r[1]) || !done.insert(r[1]).second) continue;
            std::uint32_t avail = 0;
            const std::uint8_t* p = im.code.At(r[1], &avail);
            if (!p || p[0] == 0xFF || p[0] == 0xCC) continue;   // a kind with no decoder of its own
            Format f; f.table = sec.rva + i; f.decoder = r[1];
            std::set<std::string> none; std::set<std::int64_t> noneWrote;
            if (!w.Paths(r[1], 0, none, 0, &noneWrote)) continue;
            for (int op = 1; op < 256; ++op) {
                std::set<std::string> paths; std::set<std::int64_t> st;
                if (!w.Paths(r[1], op, paths, 0, &st)) { f.shape[op] = "?"; continue; }
                if (paths == none && st == noneWrote) continue;   // falls to the routine's "no such opcode" end (a flag reads nothing but sets its own field)
                f.shape[op] = ShapeOf(paths);
                f.wrote[op] = std::move(st);
            }
            if (!f.shape.empty()) out.push_back(std::move(f));
        }
    }
    return out;
}

// Names for the opcodes: the scripting interface names the fields of the same record classes, with
// their offsets. A kind of record is the class most of whose named fields its decoder writes; an
// opcode is then named by the fields its branch writes.
inline void Name(std::vector<Format>& all, const rtx::bindings::Map& m) {
    struct Fld { std::string name; std::int64_t off; int size; };
    // the interface marks its record classes itself: each names its config and its type
    std::map<std::string, int> marks;
    for (const rtx::bindings::Prop& p : m.props) if (p.name == "configName" || p.name == "typeName") ++marks[p.cls];
    std::map<std::string, std::vector<Fld>> classes;
    for (const rtx::bindings::Prop& p : m.props) {
        if (p.off < 0 || p.unsettled || marks[p.cls] < 2) continue;
        if (p.kind == rtx::bindings::Prop::Method || p.kind == rtx::bindings::Prop::Constant || p.name.empty() || !std::islower((unsigned char)p.name[0])) continue;   // properties only
        classes[p.cls].push_back({ p.name, p.off, p.size > 0 && p.size <= 32 ? p.size : 8 });
    }
    auto hit = [](const Fld& f, const std::set<std::int64_t>& st) { auto it = st.lower_bound(f.off); return it != st.end() && *it < f.off + f.size; };
    std::set<std::string> taken;
    for (Format& f : all) {
        std::set<std::int64_t> every;
        for (const auto& kv : f.wrote) if (f.shape[kv.first].find('?') == std::string::npos) every.insert(kv.second.begin(), kv.second.end());
        const std::vector<Fld>* best = nullptr; std::string bestName; int bestHits = 0, second = 0;
        for (const auto& c : classes) {
            if (c.second.size() < 3) continue;
            int hits = 0;
            for (const Fld& x : c.second) if (hit(x, every)) ++hits;
            if (hits * 3 < (int)c.second.size() * 2) continue;   // two of three named fields written
            if (hits > bestHits) { second = bestHits; bestHits = hits; best = &c.second; bestName = c.first; }
            else if (hits > second) second = hits;
        }
        if (!best || bestHits < 3 || bestHits == second) continue;
        f.kind = bestName;
        for (const auto& kv : f.wrote) {
            if (f.shape[kv.first].find('?') != std::string::npos) continue;   // a branch not followed: its writes are not all known
            std::string names;
            for (const Fld& x : *best) if (hit(x, kv.second)) names += (names.empty() ? "" : "+") + x.name;
            if (!names.empty()) f.field[kv.first] = names;
        }
    }
}

inline std::string Text(const std::vector<Format>& all) {
    std::string s; char b[96];
    for (const Format& f : all) {
        int unknown = 0;
        for (const auto& kv : f.shape) if (kv.second.find('?') != std::string::npos) ++unknown;
        std::snprintf(b, sizeof(b), "record kind  table %x  decoder %x  %d opcodes, %d not followed, %d named", f.table, f.decoder, (int)f.shape.size(), unknown, (int)f.field.size());
        s += b;
        s += f.kind.empty() ? "\n " : "  = " + f.kind + "\n ";
        for (const auto& kv : f.shape) {
            std::snprintf(b, sizeof(b), " %d=", kv.first); s += b; s += kv.second.empty() ? "-" : kv.second;
            auto n = f.field.find(kv.first);
            if (n != f.field.end()) s += ":" + n->second;
        }
        s += "\n";
    }
    return s;
}

}  // namespace rtx::configs

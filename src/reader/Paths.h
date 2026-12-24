#pragma once
// What each engine operation reads, as paths from the client's own code.
//
// Every operation handler is a routine the client compiled to hand its scripts a value: the run
// energy, a friend's world, the mouse position. Run symbolically from its two arguments (the client
// root and the script state), a handler's instructions say where that value lives: the run energy
// is [[[root+0x19930]+0x72E8]+0x18], four bytes. A path is the chain of displacements from the root
// (with the stride of any element index on the way), so it does not depend on which registers or
// encodings the compiler picked, and an operation names the same path in every build: comparing two
// builds' paths by operation says what an update moved, and the paths themselves are the layout of
// everything the scripts can read.
//
// The executor follows every branch of a handler (each path separately, a bounded number of them),
// follows a called routine one level down with its arguments in place, and keeps the script stacks
// symbolically: a value taken from below the stack's top is an argument, one written at or above the
// final top is a result. Memory a path stored to is read back from what it stored.
//
// Static: works on the exe's bytes as a file and needs nothing else.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../companion/OpPrints.h"

namespace rtx::paths {

// ---- instructions with their operands ----
enum Reg : int { kNoReg = -1, kRax = 0, kRcx = 1, kRdx = 2, kRbx = 3, kRsp = 4, kRbp = 5, kR8 = 8, kR9 = 9, kXmm0 = 16, kRegs = 32 };
enum class K : std::uint8_t { None, Reg, Mem, Imm };
struct Opnd {
    K k = K::None;
    int reg = kNoReg;                     // K::Reg
    int base = kNoReg, index = kNoReg;    // K::Mem (base kNoReg with rip = true: rip-relative)
    int scale = 1; std::int64_t disp = 0; bool rip = false, seg = false;
    std::int64_t imm = 0;                 // K::Imm
    int size = 0;                         // bytes
};
enum class M : std::uint8_t {
    Unknown, Mov, Movsx, Movzx, Lea, Add, Sub, And, Or, Xor, Cmp, Test, Imul, Shl, Shr, Sar, Inc, Dec, Neg, Not, Xadd,
    Call, Jmp, Jcc, Ret, Setcc, Cmov, Push, Pop, Nop, Cvt, FMul, FDiv, FAdd, FSub, Cdq, Trap,
};
struct Op {
    M m = M::Unknown;
    int len = 0, cc = 0, n = 0;   // cc: condition code 0..15 for jcc/setcc/cmov
    Opnd o[3];
    std::uint32_t target = 0;     // rva of a direct call or jump
    int clobber1 = kNoReg, clobber2 = kNoReg;   // registers an unknown instruction may write
    std::uint16_t code = 0;       // the opcode (0x1xx: the two-byte map), for telling which ones are not followed
};

inline const char* CcName(int cc) {
    static const char* n[16] = { "o", "no", "<u", ">=u", "==", "!=", "<=u", ">u", "s", "ns", "p", "np", "<", ">=", "<=", ">" };
    return n[cc & 15];
}

// One instruction at rva `at` (bytes `p`, `avail` of them). False when its length is unknown.
inline bool DecodeOp(const std::uint8_t* p, std::size_t avail, std::uint32_t at, Op& out) {
    out = Op{};
    rtx::opprints::Insn ln;
    if (!rtx::opprints::Decode(p, avail < 15 ? avail : 15, ln)) return false;
    out.len = ln.len;
    std::size_t i = 0;
    bool p66 = false, pF2 = false, pF3 = false, seg = false;
    for (;; ++i) {
        const std::uint8_t b = p[i];
        if (b == 0x66) p66 = true; else if (b == 0xF2) pF2 = true; else if (b == 0xF3) pF3 = true;
        else if (b == 0x64 || b == 0x65) seg = true;
        else if (b == 0x67 || b == 0xF0 || b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26) {}
        else break;
    }
    int rexW = 0, rexR = 0, rexX = 0, rexB = 0; bool rex = false;
    if ((p[i] & 0xF0) == 0x40) { rex = true; rexW = (p[i] >> 3) & 1; rexR = (p[i] >> 2) & 1; rexX = (p[i] >> 1) & 1; rexB = p[i] & 1; ++i; }
    std::uint8_t op = p[i++];
    int map = 0;
    if (op == 0xC4 || op == 0xC5) { out.m = M::Unknown; out.code = (std::uint16_t)(0x300 | p[i + (op == 0xC4 ? 2 : 1)]); return true; }   // VEX: length known, operands not followed
    if (op == 0x0F) { op = p[i++]; map = 1; if (op == 0x38 || op == 0x3A) { out.m = M::Unknown; out.code = (std::uint16_t)(0x200 | op); return true; } }
    out.code = (std::uint16_t)((map << 8) | op);
    const int osz = rexW ? 8 : (p66 ? 2 : 4);
    auto gpr8 = [&](int r) { return (!rex && r >= 4 && r < 8) ? r - 4 : r; };   // ah..bh name the low four registers
    std::uint8_t mrm = 0; int regf = 0;
    auto modrm = [&](Opnd& rm, int rmSize, bool xmm) {
        mrm = p[i++];
        const int mod = mrm >> 6, rmb = mrm & 7;
        regf = ((mrm >> 3) & 7) | (rexR << 3);
        rm = Opnd{}; rm.size = rmSize;
        if (mod == 3) { rm.k = K::Reg; const int r = rmb | (rexB << 3); rm.reg = xmm ? kXmm0 + r : (rmSize == 1 ? gpr8(r) : r); return; }
        rm.k = K::Mem; rm.seg = seg;
        int base = rmb;
        if (rmb == 4) {
            const std::uint8_t sib = p[i++];
            rm.scale = 1 << (sib >> 6);
            const int idx = ((sib >> 3) & 7) | (rexX << 3);
            if (idx != 4) rm.index = idx;
            base = sib & 7;
            if (base == 5 && mod == 0) { std::int32_t d; std::memcpy(&d, p + i, 4); i += 4; rm.disp = d; rm.base = kNoReg; return; }
        } else if (rmb == 5 && mod == 0) {
            std::int32_t d; std::memcpy(&d, p + i, 4); i += 4;
            rm.rip = true; rm.disp = (std::int64_t)at + out.len + d; return;   // the address itself (rva)
        }
        rm.base = base | (rexB << 3);
        if (mod == 1) { rm.disp = (std::int8_t)p[i]; i += 1; }
        else if (mod == 2) { std::int32_t d; std::memcpy(&d, p + i, 4); i += 4; rm.disp = d; }
    };
    auto reg = [&](int r, int size, bool xmm) { Opnd o; o.k = K::Reg; o.size = size; o.reg = xmm ? kXmm0 + r : (size == 1 ? gpr8(r) : r); return o; };
    auto imm = [&](int size, int width) {
        Opnd o; o.k = K::Imm; o.size = width;
        if (size == 1) o.imm = (std::int8_t)p[i]; else if (size == 2) { std::int16_t v; std::memcpy(&v, p + i, 2); o.imm = v; }
        else { std::int32_t v; std::memcpy(&v, p + i, 4); o.imm = v; }
        i += size; return o;
    };
    auto two = [&](M m, Opnd a, Opnd b) { out.m = m; out.o[0] = a; out.o[1] = b; out.n = 2; };
    Opnd rm;
    if (map == 0) {
        if (op < 0x40 && (op & 7) < 6) {
            static const M alu[8] = { M::Add, M::Or, M::Unknown, M::Unknown, M::And, M::Sub, M::Xor, M::Cmp };
            const M m = alu[op >> 3]; const int k = op & 7; const int sz = (k & 1) ? osz : 1;
            if (k < 4) { modrm(rm, sz, false); Opnd r = reg(regf, sz, false); if (k < 2) two(m, rm, r); else two(m, r, rm); }
            else two(m, reg(0, sz, false), imm(sz == 1 ? 1 : (osz == 2 ? 2 : 4), sz));
            if (m == M::Unknown) { out.clobber1 = out.o[0].k == K::Reg ? out.o[0].reg : kNoReg; }
        }
        else if (op >= 0x50 && op <= 0x57) { out.m = M::Push; }
        else if (op >= 0x58 && op <= 0x5F) { out.m = M::Pop; out.o[0] = reg((op & 7) | (rexB << 3), 8, false); out.n = 1; }
        else if (op == 0x63) { modrm(rm, 4, false); two(M::Movsx, reg(regf, osz, false), rm); }
        else if (op == 0x69 || op == 0x6B) { modrm(rm, osz, false); Opnd r = reg(regf, osz, false); Opnd v = imm(op == 0x6B ? 1 : (osz == 2 ? 2 : 4), osz); out.m = M::Imul; out.o[0] = r; out.o[1] = rm; out.o[2] = v; out.n = 3; }
        else if (op >= 0x70 && op <= 0x7F) { out.m = M::Jcc; out.cc = op & 15; out.target = at + out.len + (std::int8_t)p[out.len - 1]; }
        else if (op == 0x80 || op == 0x81 || op == 0x83) {
            const int sz = op == 0x80 ? 1 : osz;
            modrm(rm, sz, false);
            static const M g[8] = { M::Add, M::Or, M::Unknown, M::Unknown, M::And, M::Sub, M::Xor, M::Cmp };
            two(g[regf & 7], rm, imm(op == 0x81 ? (osz == 2 ? 2 : 4) : 1, sz));
            if (out.m == M::Unknown && rm.k == K::Reg) out.clobber1 = rm.reg;
        }
        else if (op == 0x84 || op == 0x85) { const int sz = op == 0x84 ? 1 : osz; modrm(rm, sz, false); two(M::Test, rm, reg(regf, sz, false)); }
        else if (op >= 0x88 && op <= 0x8B) { const int sz = (op & 1) ? osz : 1; modrm(rm, sz, false); Opnd r = reg(regf, sz, false); if (op < 0x8A) two(M::Mov, rm, r); else two(M::Mov, r, rm); }
        else if (op == 0x8D) { modrm(rm, osz, false); two(M::Lea, reg(regf, osz, false), rm); }
        else if (op == 0x90) out.m = M::Nop;
        else if (op == 0x98) out.m = M::Nop;
        else if (op == 0x99) { out.m = M::Cdq; }
        else if (op == 0xA8 || op == 0xA9) { const int sz = op == 0xA8 ? 1 : osz; two(M::Test, reg(0, sz, false), imm(sz == 1 ? 1 : 4, sz)); }
        else if (op >= 0xB0 && op <= 0xB7) { two(M::Mov, reg((op & 7) | (rexB << 3), 1, false), imm(1, 1)); }
        else if (op >= 0xB8 && op <= 0xBF) {
            Opnd v; v.k = K::Imm; v.size = osz;
            if (rexW) { std::int64_t q; std::memcpy(&q, p + i, 8); v.imm = q; } else { std::uint32_t d; std::memcpy(&d, p + i, 4); v.imm = d; }
            two(M::Mov, reg((op & 7) | (rexB << 3), osz, false), v);
        }
        else if (op == 0xC0 || op == 0xC1 || op == 0xD0 || op == 0xD1 || op == 0xD3) {
            const int sz = (op & 1) ? osz : 1;
            modrm(rm, sz, false);
            Opnd c; c.k = K::Imm; c.size = 1;
            if (op == 0xC0 || op == 0xC1) c = imm(1, 1); else if (op == 0xD0 || op == 0xD1) c.imm = 1; else c.k = K::None;
            const int s = regf & 7;
            if (c.k == K::Imm && (s == 4 || s == 5 || s == 7)) two(s == 4 ? M::Shl : s == 5 ? M::Shr : M::Sar, rm, c);
            else { out.m = M::Unknown; if (rm.k == K::Reg) out.clobber1 = rm.reg; }
        }
        else if (op == 0xC2 || op == 0xC3) out.m = M::Ret;
        else if (op == 0xC6 || op == 0xC7) { const int sz = op == 0xC6 ? 1 : osz; modrm(rm, sz, false); two(M::Mov, rm, imm(sz == 1 ? 1 : (osz == 2 ? 2 : 4), sz)); }
        else if (op == 0xCC) out.m = M::Trap;
        else if (op == 0xE8) { out.m = M::Call; std::int32_t r; std::memcpy(&r, p + out.len - 4, 4); out.target = at + out.len + r; }
        else if (op == 0xE9) { out.m = M::Jmp; std::int32_t r; std::memcpy(&r, p + out.len - 4, 4); out.target = at + out.len + r; }
        else if (op == 0xEB) { out.m = M::Jmp; out.target = at + out.len + (std::int8_t)p[out.len - 1]; }
        else if (op == 0xF6 || op == 0xF7) {
            const int sz = op == 0xF6 ? 1 : osz;
            modrm(rm, sz, false);
            const int s = regf & 7;
            if (s == 0 || s == 1) two(M::Test, rm, imm(sz == 1 ? 1 : (osz == 2 ? 2 : 4), sz));
            else if (s == 2) { out.m = M::Not; out.o[0] = rm; out.n = 1; }
            else if (s == 3) { out.m = M::Neg; out.o[0] = rm; out.n = 1; }
            else { out.m = M::Unknown; out.clobber1 = kRax; out.clobber2 = kRdx; }
        }
        else if (op == 0xFE || op == 0xFF) {
            const int sz = op == 0xFE ? 1 : osz;
            modrm(rm, (regf & 7) == 2 || (regf & 7) == 4 ? 8 : sz, false);
            const int s = regf & 7;
            if (s == 0 || s == 1) { out.m = s == 0 ? M::Inc : M::Dec; out.o[0] = rm; out.n = 1; }
            else if (s == 2) { out.m = M::Call; out.o[0] = rm; out.n = 1; }
            else if (s == 4) { out.m = M::Jmp; out.o[0] = rm; out.n = 1; }
            else if (s == 6) out.m = M::Push;
        }
        else if (op == 0xAA || op == 0xAB) { out.m = M::Unknown; out.clobber1 = 7; out.clobber2 = kRcx; }   // stos: rdi, rcx
        else if (op == 0xA4 || op == 0xA5) { out.m = M::Unknown; out.clobber1 = 7; out.clobber2 = 6; }      // movs: rdi, rsi
        else if (ln.dispSize || ln.immSize) {
            out.m = M::Unknown;
        }
    } else {
        if (op == 0x10 || op == 0x11 || op == 0x28 || op == 0x29) {
            const int sz = pF3 ? 4 : pF2 ? 8 : 16;
            modrm(rm, sz, true); Opnd r = reg(regf, sz, true);
            if (op == 0x10 || op == 0x28) two(M::Mov, r, rm); else two(M::Mov, rm, r);
        }
        else if (op == 0x6E) { modrm(rm, osz, false); two(M::Mov, reg(regf, osz, true), rm); }
        else if (op == 0x6F && (p66 || pF3)) { modrm(rm, 16, true); two(M::Mov, reg(regf, 16, true), rm); }   // sixteen bytes at once:
        else if (op == 0x7F && (p66 || pF3)) { modrm(rm, 16, true); two(M::Mov, rm, reg(regf, 16, true)); }   // a pair of fields copied together
        else if (op == 0x73 && p66) {   // psrldq by 8 leaves the upper field of such a pair in the lower half
            modrm(rm, 16, true);
            if ((regf & 7) == 3 && rm.k == K::Reg) two(M::Shr, rm, imm(1, 1));
            else { out.m = M::Unknown; if (rm.k == K::Reg) out.clobber1 = rm.reg; }
        }
        else if (op == 0x71 || op == 0x72 || op == 0x73) { modrm(rm, 16, true); out.m = M::Unknown; if (rm.k == K::Reg) out.clobber1 = rm.reg; }
        else if (op == 0x5B || (op == 0xE6 && (pF3 || pF2 || p66))) { modrm(rm, 16, true); two(M::Cvt, reg(regf, 16, true), rm); }
        else if (op == 0x54 || op == 0x56) { modrm(rm, 16, true); two(op == 0x54 ? M::And : M::Or, reg(regf, 16, true), rm); }
        else if (op == 0xA3) { modrm(rm, osz, false); out.m = M::Unknown; }   // bit tests change flags only
        else if (op == 0xBA) { modrm(rm, osz, false); out.m = M::Unknown; if ((regf & 7) != 4 && rm.k == K::Reg) out.clobber1 = rm.reg; }
        else if (op == 0x7E && p66) { modrm(rm, osz, false); two(M::Mov, rm, reg(regf, osz, true)); }
        else if (op == 0x7E && pF3) { modrm(rm, 8, true); two(M::Mov, reg(regf, 8, true), rm); }
        else if (op == 0xD6 && p66) { modrm(rm, 8, true); two(M::Mov, rm, reg(regf, 8, true)); }
        else if (op == 0x2A) { modrm(rm, osz, false); two(M::Cvt, reg(regf, pF2 ? 8 : 4, true), rm); }
        else if (op == 0x2C || op == 0x2D) { modrm(rm, pF2 ? 8 : 4, true); two(M::Cvt, reg(regf, osz, false), rm); }
        else if (op == 0x5A) { modrm(rm, pF3 ? 4 : 8, true); two(M::Cvt, reg(regf, pF3 ? 8 : 4, true), rm); }
        else if ((op == 0x58 || op == 0x59 || op == 0x5C || op == 0x5E) && (pF3 || pF2)) {
            modrm(rm, pF3 ? 4 : 8, true);
            two(op == 0x58 ? M::FAdd : op == 0x59 ? M::FMul : op == 0x5C ? M::FSub : M::FDiv, reg(regf, pF3 ? 4 : 8, true), rm);
        }
        else if (op == 0x2E || op == 0x2F) { modrm(rm, p66 ? 8 : 4, true); two(M::Cmp, reg(regf, p66 ? 8 : 4, true), rm); }
        else if (op == 0x57 || op == 0xEF) { modrm(rm, 16, true); Opnd r = reg(regf, 16, true); two(M::Xor, r, rm); }
        else if (op >= 0x40 && op <= 0x4F) { modrm(rm, osz, false); two(M::Cmov, reg(regf, osz, false), rm); out.cc = op & 15; }
        else if (op >= 0x80 && op <= 0x8F) { out.m = M::Jcc; out.cc = op & 15; std::int32_t r; std::memcpy(&r, p + out.len - 4, 4); out.target = at + out.len + r; }
        else if (op >= 0x90 && op <= 0x9F) { modrm(rm, 1, false); out.m = M::Setcc; out.cc = op & 15; out.o[0] = rm; out.n = 1; }
        else if (op == 0xAF) { modrm(rm, osz, false); out.m = M::Imul; out.o[0] = reg(regf, osz, false); out.o[1] = rm; out.n = 2; }
        else if (op == 0xB6 || op == 0xB7 || op == 0xBE || op == 0xBF) { modrm(rm, (op & 1) ? 2 : 1, false); two(op < 0xB8 ? M::Movzx : M::Movsx, reg(regf, osz, false), rm); }
        else if (op == 0x1F) out.m = M::Nop;
        else if (op == 0x0B) out.m = M::Trap;
        else if (op == 0xC0 || op == 0xC1) { const int sz = op == 0xC0 ? 1 : osz; modrm(rm, sz, false); two(M::Xadd, rm, reg(regf, sz, false)); }
        else {
            out.m = M::Unknown;
            const bool hasModrm = ln.len > (int)i;
            if (hasModrm) { modrm(rm, osz, (op >= 0x10 && op < 0x80) || op >= 0xC2); out.clobber1 = (op >= 0x10 && op < 0x80) || op >= 0xC2 ? kXmm0 + regf : regf; if (rm.k == K::Reg) out.clobber2 = rm.reg; }
        }
    }
    if (out.m == M::Unknown && out.clobber1 == kNoReg && ln.len > (int)i && map == 0) {
        Opnd t; modrm(t, osz, false); out.clobber1 = regf; if (t.k == K::Reg) out.clobber2 = t.reg;
    }
    return true;
}

// ---- symbolic values ----
// A value is a linear form over atoms: c + sum(coef * atom). Atoms are interned; a load's address is
// itself a linear form.
// CompRef and Ctx are the two holders an interface callback is handed: the component is [CompRef+8], the
// interface it belongs to [Ctx+8].
enum class A : std::uint8_t { Root, State, Arg, Count0, Load, Global, GlobalValue, Call, VCall, Cond, Fn, Choice, CompRef, Ctx };
struct Lin {
    bool known = false;
    std::int64_t c = 0;
    std::vector<std::pair<std::uint32_t, std::int64_t>> t;   // (atom, coef), sorted by atom
};
struct Atom {
    A a = A::Root;
    std::int64_t x = 0, y = 0;          // Arg: stack, position; Count0: stack; Global*: rva, value; Call: target; Cond: cc; Fn: code
    int size = 0;                        // Load
    std::vector<Lin> in;                 // Load: {address}; Call: args; Cond/Fn: operands; Choice: options
};

enum Stack : int { kInt = 0, kStr = 1, kLong = 2, kStacks = 3 };
struct StackDef { std::int64_t base, count, stride; const char* name; };
inline constexpr StackDef kStackDefs[kStacks] = { { 0x100, 0x10A0, 4, "int" }, { 0x10A8, 0x8DA8, 0x20, "str" }, { 0x8DB0, 0xACF0, 8, "long" } };

class Pool {
public:
    std::vector<Atom> atoms;
    std::unordered_map<std::string, std::uint32_t> index;

    std::uint32_t Intern(Atom a) {
        const std::string k = Key(a);
        auto it = index.find(k);
        if (it != index.end()) return it->second;
        atoms.push_back(std::move(a));
        index.emplace(k, (std::uint32_t)atoms.size() - 1);
        return (std::uint32_t)atoms.size() - 1;
    }
    static Lin Unknown() { return Lin{}; }
    static Lin Const(std::int64_t c) { Lin l; l.known = true; l.c = c; return l; }
    Lin Of(Atom a) { Lin l; l.known = true; l.t.push_back({ Intern(std::move(a)), 1 }); return l; }
    static Lin Add(const Lin& x, const Lin& y) {
        if (!x.known || !y.known) return Lin{};
        Lin r; r.known = true; r.c = x.c + y.c;
        std::size_t i = 0, j = 0;
        while (i < x.t.size() || j < y.t.size()) {
            if (j >= y.t.size() || (i < x.t.size() && x.t[i].first < y.t[j].first)) r.t.push_back(x.t[i++]);
            else if (i >= x.t.size() || y.t[j].first < x.t[i].first) r.t.push_back(y.t[j++]);
            else { const std::int64_t c = x.t[i].second + y.t[j].second; if (c) r.t.push_back({ x.t[i].first, c }); ++i; ++j; }
        }
        return r;
    }
    static Lin Mul(const Lin& x, std::int64_t k) {
        if (!x.known) return Lin{};
        if (!k) return Const(0);
        Lin r = x; r.c *= k; for (auto& t : r.t) t.second *= k; return r;
    }
    static Lin Plus(const Lin& x, std::int64_t k) { if (!x.known) return x; Lin r = x; r.c += k; return r; }
    std::string KeyOf(const Lin& l) const {
        if (!l.known) return "?";
        std::string s = std::to_string(l.c);
        for (const auto& t : l.t) { s += '|'; s += std::to_string(t.first); s += '*'; s += std::to_string(t.second); }
        return s;
    }
    std::string Key(const Atom& a) const {
        std::string s = std::to_string((int)a.a) + ':' + std::to_string(a.x) + ':' + std::to_string(a.y) + ':' + std::to_string(a.size);
        for (const Lin& l : a.in) { s += '{'; s += KeyOf(l); s += '}'; }
        return s;
    }
    bool HasUnknown(const Lin& l, int depth = 0) const {
        if (!l.known) return true;
        if (depth > 24) return true;
        for (const auto& t : l.t) for (const Lin& in : atoms[t.first].in) if (HasUnknown(in, depth + 1)) return true;
        return false;
    }
    std::string Text(const Lin& l, int depth = 0) const {
        if (!l.known) return "?";
        if (depth > 16) return "...";
        std::string s;
        char buf[64];
        for (const auto& t : l.t) {
            std::string a = AtomText(t.first, depth);
            if (!s.empty()) s += t.second < 0 ? "-" : "+";
            else if (t.second < 0) s += "-";
            s += a;
            const std::int64_t m = t.second < 0 ? -t.second : t.second;
            if (m != 1) { std::snprintf(buf, sizeof(buf), "*%lld", (long long)m); s += buf; }
        }
        if (l.c || s.empty()) {
            const std::int64_t m = l.c < 0 ? -l.c : l.c;
            if (m > 9) std::snprintf(buf, sizeof(buf), "%s0x%llx", l.c < 0 ? "-" : (s.empty() ? "" : "+"), (unsigned long long)m);
            else std::snprintf(buf, sizeof(buf), "%s%lld", l.c < 0 ? "-" : (s.empty() ? "" : "+"), (long long)m);
            s += buf;
        }
        return s;
    }
    std::string AtomText(std::uint32_t id, int depth) const {
        const Atom& a = atoms[id];
        char buf[96];
        switch (a.a) {
        case A::Root: return "ROOT";
        case A::State: return "ST";
        case A::CompRef: return "CREF";
        case A::Ctx: return "CTX";
        case A::Arg: std::snprintf(buf, sizeof(buf), "%s_arg%lld", kStackDefs[a.x].name, (long long)-a.y); return buf;
        case A::Count0: std::snprintf(buf, sizeof(buf), "%s_top", kStackDefs[a.x].name); return buf;
        case A::Load: {
            static const char* sz[] = { "", "b", "w", "", "d", "", "", "", "" };
            return "[" + Text(a.in[0], depth + 1) + "]" + (a.size <= 8 ? sz[a.size] : "x");
        }
        case A::Global: std::snprintf(buf, sizeof(buf), "G%llx", (unsigned long long)a.x); return buf;
        case A::GlobalValue: std::snprintf(buf, sizeof(buf), "G%llx=%lld", (unsigned long long)a.x, (long long)a.y); return buf;
        case A::Call: case A::VCall: {
            std::string s;
            if (a.a == A::Call) { std::snprintf(buf, sizeof(buf), "f%llx(", (unsigned long long)a.x); s = buf; }
            else { std::snprintf(buf, sizeof(buf), "->v%llx(", (unsigned long long)a.x); s = "(" + Text(a.in[0], depth + 1) + ")" + buf; }
            for (std::size_t i = a.a == A::VCall ? 1 : 0; i < a.in.size(); ++i) { if (s.back() != '(') s += ','; s += Text(a.in[i], depth + 1); }
            return s + ")";
        }
        case A::Cond: return "(" + Text(a.in[0], depth + 1) + " " + (a.y ? "&" : "") + CcName((int)a.x) + " " + Text(a.in[1], depth + 1) + ")";
        case A::Fn: {
            static const char* fn[] = { "and", "or", "xor", "shr", "sar", "mul", "fmul", "fdiv", "fadd", "fsub", "cvt", "not" };
            std::string s = std::string(fn[a.x]) + "(";
            for (std::size_t i = 0; i < a.in.size(); ++i) { if (i) s += ','; s += Text(a.in[i], depth + 1); }
            return s + ")";
        }
        case A::Choice: {
            std::string s = "one_of(";
            for (std::size_t i = 0; i < a.in.size(); ++i) { if (i) s += ','; s += Text(a.in[i], depth + 1); }
            return s + ")";
        }
        }
        return "?";
    }
};
enum Fn : int { kAnd, kOr, kXor, kShr, kSar, kMul, kFMul, kFDiv, kFAdd, kFSub, kCvt, kNot };

// ---- what one handler does ----
struct Result {
    std::map<std::pair<int, int>, std::vector<Lin>> pushes;   // (stack, result index) -> values, one per path that differs
    std::vector<Lin> reads, stores;                          // addresses
    std::vector<std::pair<Lin, Lin>> sets;                   // what was stored where: (address, value)
    int args[kStacks] = { 0, 0, 0 };
    std::vector<std::uint32_t> calls;
    std::vector<std::uint32_t> callbacks;                    // code addresses the handler put in a function object
    bool component = false;                                  // the results are those of an interface callback
};

struct Code {
    const std::uint8_t* base = nullptr;   // file bytes
    struct Sec { std::uint32_t rva, size, raw; bool data, exec; };
    std::vector<Sec> secs;
    const std::uint8_t* At(std::uint32_t rva, std::uint32_t* avail) const {
        for (const Sec& s : secs) if (rva >= s.rva && rva < s.rva + s.size) { if (avail) *avail = s.rva + s.size - rva; return base + s.raw + (rva - s.rva); }
        return nullptr;
    }
    bool InData(std::uint32_t rva) const { for (const Sec& s : secs) if (rva >= s.rva && rva < s.rva + s.size) return s.data; return false; }
    bool InCode(std::uint32_t rva) const { for (const Sec& s : secs) if (rva >= s.rva && rva < s.rva + s.size) return s.exec; return false; }
};
// Sections of the exe's file bytes; false when it is no 64-bit PE.
inline bool OpenCode(const std::uint8_t* f, std::size_t size, Code& c) {
    if (size < 0x400 || f[0] != 'M' || f[1] != 'Z') return false;
    std::uint32_t lfanew; std::memcpy(&lfanew, f + 0x3C, 4);
    if ((std::uint64_t)lfanew + 0x108 > size) return false;
    const std::uint8_t* nt = f + lfanew;
    std::uint16_t nsec, opt; std::memcpy(&nsec, nt + 6, 2); std::memcpy(&opt, nt + 20, 2);
    const std::uint8_t* s = nt + 24 + opt;
    c.base = f;
    for (unsigned i = 0; i < nsec; ++i, s += 40) {
        if ((std::size_t)(s + 40 - f) > size) return false;
        std::uint32_t vs, rva, rs, raw, ch; std::memcpy(&vs, s + 8, 4); std::memcpy(&rva, s + 12, 4); std::memcpy(&rs, s + 16, 4); std::memcpy(&raw, s + 20, 4); std::memcpy(&ch, s + 36, 4);
        std::uint32_t n = vs && vs < rs ? vs : rs;
        if ((std::uint64_t)raw + n > size) n = raw < size ? (std::uint32_t)(size - raw) : 0;
        if (!n) continue;
        c.secs.push_back({ rva, n, raw, (ch & 0x20000000) == 0, (ch & 0x20000000) != 0 });
    }
    return !c.secs.empty();
}

class Tracer {
public:
    Tracer(const Code& code, Pool& pool) : code_(code), pool_(pool) { for (int k = 0; k < kStacks; ++k) defs_[k] = kStackDefs[k]; }
    void SetStacks(const StackDef* d) { for (int k = 0; k < kStacks; ++k) defs_[k] = d[k]; }
    // count field -> (element size, base) -> how many handlers push one value that way
    using StackVotes = std::map<std::int64_t, std::map<std::pair<std::int64_t, std::int64_t>, int>>;
    // Where the script stacks are, read from a handler that knows nothing of them: a field of the state it
    // raises by one, and the one place it writes that the same field indexes. That handler pushes one value.
    void Learn(std::uint32_t rva, StackVotes& votes) {
        learn_ = true; learnArgs_.clear();
        Result r;
        State s;
        s.r[kRcx] = pool_.Of(Atom{ A::Root });
        s.r[kRdx] = pool_.Of(Atom{ A::State });
        Run(rva, s, r, true, 0, 300, 16);
        learn_ = false;
        auto fieldOf = [&](const Lin& a, std::int64_t& c) { Lin rest; if (!StatePart(a, rest) || !rest.t.empty()) return false; c = rest.c; return true; };
        auto countIn = [&](std::uint32_t atom, std::int64_t& c) { const Atom& a = pool_.atoms[atom]; return a.a == A::Load && a.in.size() == 1 && fieldOf(a.in[0], c); };
        std::map<std::int64_t, std::int64_t> delta;
        std::map<std::int64_t, std::set<std::pair<std::int64_t, std::int64_t>>> elems;
        auto element = [&](const Lin& a) {
            Lin rest; std::int64_t c = 0;
            if (!StatePart(a, rest) || rest.t.size() != 1 || !countIn(rest.t[0].first, c)) return;
            const std::int64_t m = rest.t[0].second;
            if (m == 4 || m == 8 || m == 0x20) elems[c].insert({ m, rest.c });
        };
        for (const auto& set : r.sets) {
            std::int64_t c = 0, c2 = 0;
            if (!fieldOf(set.first, c)) { element(set.first); continue; }
            const Lin& v = set.second;
            const bool moved = v.known && v.c && v.t.size() == 1 && v.t[0].second == 1 && countIn(v.t[0].first, c2) && c2 == c;
            auto d = delta.find(c);
            if (!moved) delta[c] = 0;
            else if (d == delta.end()) delta[c] = v.c;
            else if (d->second != v.c) d->second = 0;
        }
        for (const Lin& a : learnArgs_) element(a);
        for (const auto& d : delta) {
            auto e = elems.find(d.first);
            if (d.second == 1 && e != elems.end() && e->second.size() == 1) ++votes[d.first][*e->second.begin()];
        }
    }
    std::map<std::uint16_t, int> unknown;   // instructions met that are not followed, by opcode

    Result Trace(std::uint32_t rva) {
        Result r;
        State s;
        s.r[kRcx] = pool_.Of(Atom{ A::Root });
        s.r[kRdx] = pool_.Of(Atom{ A::State });
        Run(rva, s, r, true, 1, 600, 64);
        // An interface operation does nothing itself: it wraps a callback in a function object and hands
        // it to the routine that finds the component. The callback is the operation: it is run with the
        // component holder, the interface holder, the root and the script state as its four arguments.
        std::sort(r.callbacks.begin(), r.callbacks.end());
        r.callbacks.erase(std::unique(r.callbacks.begin(), r.callbacks.end()), r.callbacks.end());
        if (r.pushes.empty() && r.callbacks.size() == 1) {
            Result cb;
            State c;
            c.r[kRcx] = pool_.Of(Atom{ A::CompRef });
            c.r[kRdx] = pool_.Of(Atom{ A::Ctx });
            c.r[kR8] = pool_.Of(Atom{ A::Root });
            c.r[kR9] = pool_.Of(Atom{ A::State });
            Run(r.callbacks[0], c, cb, true, 1, 600, 64);
            cb.calls = r.calls;
            cb.callbacks = r.callbacks;
            cb.component = true;
            return cb;
        }
        return r;
    }

private:
    struct State {
        Lin r[kRegs];
        std::int64_t cnt[kStacks] = { 0, 0, 0 }, low[kStacks] = { 0, 0, 0 };
        std::map<std::string, Lin> mem;
        std::map<std::pair<int, std::int64_t>, Lin> writes;
        int cmpKind = 0; Lin cmpA, cmpB;   // cmpKind: 0 none, 1 cmp, 2 test
    };
    const Code& code_;
    Pool& pool_;
    std::vector<Lin> rets_;
    StackDef defs_[kStacks];
    std::map<std::uint32_t, bool> pusher_;
    // A string is not stored by the handler: it hands the string stack and the text to a routine that
    // raises the count and copies the text in. Such a routine is known by doing just that to the count.
    bool Pusher(std::uint32_t target) {
        auto it = pusher_.find(target);
        if (it != pusher_.end()) return it->second;
        pusher_[target] = false;
        const bool was = learn_;
        const std::vector<Lin> keep = std::move(learnArgs_);
        learn_ = true; learnArgs_.clear();
        Result r;
        State s;
        s.r[kRcx] = Pool::Plus(pool_.Of(Atom{ A::State }), defs_[kStr].base);
        Run(target, s, r, true, 0, 120, 8);
        learn_ = was; learnArgs_ = keep;
        bool raised = false, other = false;
        for (const auto& set : r.sets) {
            Lin rest;
            if (!StatePart(set.first, rest)) continue;
            const Lin& v = set.second;
            if (rest.t.empty() && rest.c == defs_[kStr].count && v.known && v.c == 1 && v.t.size() == 1 && v.t[0].second == 1 && pool_.atoms[v.t[0].first].a == A::Load) raised = true;
            else if (rest.t.empty()) other = true;
        }
        return pusher_[target] = raised && !other;
    }
    bool learn_ = false;            // Learn: the stacks are not known, the state is plain memory
    std::vector<Lin> learnArgs_;    // Learn: the first argument of every call (a string is pushed by a routine)

    static bool Volatile(int r) { return r == kRax || r == kRcx || r == kRdx || (r >= kR8 && r <= 11) || (r >= kXmm0 && r < kXmm0 + 6); }
    static void Note(std::vector<Lin>& v, const Lin& l, const Pool& p) {
        const std::string k = p.KeyOf(l);
        for (const Lin& x : v) if (p.KeyOf(x) == k) return;
        if (v.size() < 64) v.push_back(l);
    }
    // ST + rest, rest returned; known false when the address is not the state plus constants and atoms
    bool StatePart(const Lin& a, Lin& rest) const {
        if (!a.known) return false;
        int n = 0;
        rest = Lin{}; rest.known = true; rest.c = a.c;
        for (const auto& t : a.t) {
            if (pool_.atoms[t.first].a == A::State) { if (t.second != 1) return false; ++n; }
            else rest.t.push_back(t);
        }
        return n == 1;
    }
    bool CountField(const Lin& a, int& stack) const {
        Lin rest;
        if (learn_ || !StatePart(a, rest) || !rest.t.empty()) return false;
        for (int k = 0; k < kStacks; ++k) if (rest.c == defs_[k].count) { stack = k; return true; }
        return false;
    }
    bool Slot(const Lin& a, int& stack, std::int64_t& pos) const {
        Lin rest;
        if (learn_ || !StatePart(a, rest) || rest.t.size() != 1) return false;
        const Atom& at = pool_.atoms[rest.t[0].first];
        if (at.a != A::Count0) return false;
        const int k = (int)at.x;
        if (rest.t[0].second != defs_[k].stride) return false;
        const std::int64_t off = rest.c - defs_[k].base;
        if (off % defs_[k].stride) return false;
        stack = k; pos = off / kStackDefs[k].stride; return true;
    }
    Lin Addr(const State& s, const Opnd& o) {
        if (o.rip) return pool_.Of(Atom{ A::Global, o.disp });
        Lin v = Pool::Const(o.disp);
        if (o.seg) return Lin{};
        if (o.base != kNoReg) v = Pool::Add(v, s.r[o.base]);
        if (o.index != kNoReg) v = Pool::Add(v, Pool::Mul(s.r[o.index], o.scale));
        return v;
    }
    Lin Load(State& s, const Opnd& o, Result& res) {
        if (o.rip) {
            const std::uint32_t t = (std::uint32_t)o.disp;
            std::uint32_t avail = 0;
            const std::uint8_t* p = code_.At(t, &avail);
            if (p && avail >= 4 && o.size <= 4 && code_.InData(t)) {
                std::int64_t v = 0;
                if (o.size == 1) v = (std::int8_t)p[0]; else if (o.size == 2) { std::int16_t x; std::memcpy(&x, p, 2); v = x; } else { std::int32_t x; std::memcpy(&x, p, 4); v = x; }
                return pool_.Of(Atom{ A::GlobalValue, t, v });
            }
            Atom a{ A::Load }; a.size = o.size; a.in.push_back(pool_.Of(Atom{ A::Global, t }));
            return pool_.Of(a);
        }
        const Lin a = Addr(s, o);
        if (!a.known) return Lin{};
        int k; std::int64_t pos;
        if (CountField(a, k)) return Pool::Plus(pool_.Of(Atom{ A::Count0, k }), s.cnt[k]);
        if (Slot(a, k, pos)) {
            auto w = s.writes.find({ k, pos });
            if (w != s.writes.end()) return w->second;
            if (pos < 0) return pool_.Of(Atom{ A::Arg, k, pos });
        }
        const std::string key = pool_.KeyOf(a);
        auto m = s.mem.find(key);
        if (m != s.mem.end()) return m->second;
        Note(res.reads, a, pool_);
        Atom at{ A::Load }; at.size = o.size; at.in.push_back(a);
        return pool_.Of(at);
    }
    Lin Value(State& s, const Opnd& o, Result& res) {
        if (o.k == K::Reg) return s.r[o.reg];
        if (o.k == K::Imm) return Pool::Const(o.imm);
        if (o.k == K::Mem) return Load(s, o, res);
        return Lin{};
    }
    void SetCount(State& s, int k, std::int64_t v) { s.cnt[k] = v; if (v < s.low[k]) s.low[k] = v; }
    void Store(State& s, const Opnd& d, const Lin& v, Result& res) {
        if (d.k == K::Reg) { s.r[d.reg] = v; return; }
        if (d.k != K::Mem || d.rip) return;
        // a code address put in memory: the callback of a function object
        if (v.known && !v.c && v.t.size() == 1 && v.t[0].second == 1 && pool_.atoms[v.t[0].first].a == A::Global &&
            code_.InCode((std::uint32_t)pool_.atoms[v.t[0].first].x)) res.callbacks.push_back((std::uint32_t)pool_.atoms[v.t[0].first].x);
        const Lin a = Addr(s, d);
        if (!a.known) return;
        int k; std::int64_t pos;
        if (CountField(a, k)) {
            if (v.known && v.t.size() == 1 && pool_.atoms[v.t[0].first].a == A::Count0 && pool_.atoms[v.t[0].first].x == k && v.t[0].second == 1) SetCount(s, k, v.c);
            return;
        }
        if (Slot(a, k, pos)) { s.writes[{ k, pos }] = v; return; }
        s.mem[pool_.KeyOf(a)] = v;
        Note(res.stores, a, pool_);
        if (v.known && res.sets.size() < 64) res.sets.push_back({ a, v });
    }
    void Finish(const State& s, Result& res) {
        for (const auto& w : s.writes) {
            const int k = w.first.first; const std::int64_t p = w.first.second;
            if (p >= s.low[k] && p < s.cnt[k]) Note(res.pushes[{ k, (int)(p - s.low[k]) }], w.second, pool_);
        }
        for (int k = 0; k < kStacks; ++k) if (-s.low[k] > res.args[k]) res.args[k] = (int)-s.low[k];
    }
    // A value that is sixteen bytes read at once, cut to `size` bytes at `off` of them: the field there.
    // Anything else is itself at offset 0 (`must`: or unknown, when the cut is what gives it meaning).
    Lin Part(const Lin& v, std::int64_t off, int size, bool must = false) {
        if (v.known && !v.c && v.t.size() == 1 && v.t[0].second == 1) {
            const Atom& a = pool_.atoms[v.t[0].first];
            if (a.a == A::Load && a.size == 16) {
                Atom at{ A::Load }; at.size = size; at.in.push_back(Pool::Plus(a.in[0], off));
                return pool_.Of(at);
            }
        }
        return must ? Lin{} : v;
    }
    Lin FnOf(int fn, const Lin& a, const Lin& b) {
        if (!a.known || (!b.known && fn != kNot && fn != kCvt)) return Lin{};
        Atom at{ A::Fn, fn }; at.in.push_back(a); if (fn != kNot && fn != kCvt) at.in.push_back(b);
        return pool_.Of(at);
    }

    void Run(std::uint32_t entry, const State& start, Result& res, bool top, int depth, int limit, int maxPaths) {
        // A handler that hands the script state on to a routine leaves its pops and pushes to it: that
        // routine is run as part of the handler (one deep), and returns into it with the registers a
        // routine must keep put back.
        struct Frame { std::uint32_t ret; std::vector<Lin> kept; };
        struct Item { std::uint32_t pc; State s; int n; std::shared_ptr<std::unordered_set<std::uint32_t>> seen; std::vector<Frame> frames; };
        std::vector<Item> work;
        work.push_back({ entry, start, 0, std::make_shared<std::unordered_set<std::uint32_t>>(), {} });
        int paths = 0;
        while (!work.empty() && paths < maxPaths) {
            Item it = std::move(work.back()); work.pop_back();
            ++paths;
            State& s = it.s;
            std::unordered_set<std::uint32_t> seen = *it.seen;
            std::uint32_t pc = it.pc;
            int n = it.n;
            bool ended = false;
            while (n < limit) {
                if (ended) {   // the end of a routine run as part of the handler: back into the handler
                    if (it.frames.empty()) break;
                    const Frame f = std::move(it.frames.back()); it.frames.pop_back();
                    for (int r = 0; r < kRegs; ++r) if (!Volatile(r)) s.r[r] = f.kept[(std::size_t)r];
                    for (int r : { (int)kRcx, (int)kRdx, (int)kR8, (int)kR9, 10, 11 }) s.r[r] = Lin{};
                    for (int r = kXmm0 + 1; r < kXmm0 + 6; ++r) s.r[r] = Lin{};
                    pc = f.ret; ended = false;
                    seen.erase(pc);
                }
                if (!seen.insert(pc).second) break;
                std::uint32_t avail = 0;
                const std::uint8_t* p = code_.At(pc, &avail);
                Op op;
                if (!p || !DecodeOp(p, avail, pc, op)) break;
                ++n;
                const std::uint32_t here = pc;
                pc += op.len;
                (void)here;
                switch (op.m) {
                case M::Ret: ended = true; continue;
                case M::Trap: break;
                case M::Jmp:
                    // a jump to another routine ends this one in it: followed like the rest of the body
                    if (op.n == 0 && code_.InCode(op.target) && !seen.count(op.target)) { pc = op.target; continue; }
                    if (op.n != 0 || !code_.InCode(op.target)) s.r[kRax] = Lin{};
                    ended = true;
                    continue;
                case M::Jcc:
                    if (code_.InCode(op.target)) work.push_back({ op.target, s, n, std::make_shared<std::unordered_set<std::uint32_t>>(seen), it.frames });
                    continue;
                case M::Call: {
                    Lin args[4] = { s.r[kRcx], s.r[kRdx], s.r[kR8], s.r[kR9] };
                    if (learn_ && args[0].known && learnArgs_.size() < 64) learnArgs_.push_back(args[0]);
                    Lin rv;
                    if (op.n == 0 && !learn_ && code_.InCode(op.target)) {
                        Lin rest;
                        if (StatePart(args[0], rest) && rest.t.empty() && rest.c == defs_[kStr].base && Pusher(op.target)) {
                            Lin text;
                            if (args[1].known) { Atom at{ A::Load }; at.size = 24; at.in.push_back(args[1]); text = pool_.Of(at); }
                            s.writes[{ (int)kStr, s.cnt[kStr] }] = text;
                            SetCount(s, kStr, s.cnt[kStr] + 1);
                            res.calls.push_back(op.target);
                            for (int r : { (int)kRax, (int)kRcx, (int)kRdx, (int)kR8, (int)kR9, 10, 11 }) s.r[r] = Lin{};
                            for (int r = kXmm0; r < kXmm0 + 6; ++r) s.r[r] = Lin{};
                            continue;
                        }
                    }
                    // (not the routine an interface operation hands its callback to: the callback is the operation)
                    if (op.n == 0 && !learn_ && top && it.frames.empty() && res.callbacks.empty() && code_.InCode(op.target) && !seen.count(op.target)) {
                        bool state = false;
                        for (const Lin& a : args) { Lin rest; if (StatePart(a, rest) && rest.t.empty() && !rest.c) state = true; }
                        if (state) {
                            res.calls.push_back(op.target);
                            Frame f; f.ret = pc; f.kept.assign(s.r, s.r + kRegs);
                            it.frames.push_back(std::move(f));
                            pc = op.target;
                            continue;
                        }
                    }
                    if (op.n == 0) {
                        res.calls.push_back(op.target);
                        Atom a{ A::Call, op.target }; for (int i = 0; i < 3; ++i) a.in.push_back(args[i]);
                        rv = pool_.Of(a);
                        if (depth > 0 && code_.InCode(op.target) && (args[0].known || args[1].known || args[2].known)) {
                            State in;
                            for (int i = 0; i < 4; ++i) in.r[i == 0 ? kRcx : i == 1 ? kRdx : i == 2 ? kR8 : kR9] = args[i];
                            const std::vector<Lin> keep = std::move(rets_);
                            rets_.clear();
                            Result sub;
                            Run(op.target, in, sub, false, depth - 1, 240, 16);
                            for (const Lin& x : sub.reads) Note(res.reads, x, pool_);
                            for (const Lin& x : sub.stores) Note(res.stores, x, pool_);
                            for (const auto& x : sub.sets) if (res.sets.size() < 64) res.sets.push_back(x);
                            if (rets_.size() == 1 && !pool_.HasUnknown(rets_[0])) rv = rets_[0];
                            rets_ = keep;
                        }
                    } else if (op.o[0].k == K::Mem && !op.o[0].rip) {
                        const Lin a = Addr(s, op.o[0]);
                        Atom v{ A::VCall, a.known ? a.c : 0 };
                        Lin base = a; if (base.known) base.c = 0;
                        v.in.push_back(base.known ? base : Lin{});
                        for (int i = 0; i < 3; ++i) v.in.push_back(args[i]);
                        rv = a.known ? pool_.Of(v) : Lin{};
                    }
                    for (int r : { (int)kRax, (int)kRcx, (int)kRdx, (int)kR8, (int)kR9, 10, 11 }) s.r[r] = Lin{};
                    for (int r = kXmm0; r < kXmm0 + 6; ++r) s.r[r] = Lin{};
                    s.r[kRax] = rv;
                    s.r[kXmm0] = rv;
                    continue;
                }
                default: break;
                }
                if (op.m == M::Trap) break;
                Step(s, op, res);
            }
            if (ended && it.frames.empty()) {
                if (top) Finish(s, res);
                else Note(rets_, s.r[kRax], pool_);
            }
        }
    }

    void Step(State& s, const Op& op, Result& res) {
        const Opnd& d = op.o[0];
        const Opnd& a1 = op.o[1];
        switch (op.m) {
        case M::Mov: case M::Movzx: case M::Movsx: {
            Lin v = Value(s, a1, res);
            if (d.size && d.size <= 8) v = Part(v, 0, d.size);   // the lower field of a pair read together
            Store(s, d, v, res); return;
        }
        case M::Lea: s.r[d.reg] = Addr(s, a1); return;
        case M::Cvt: { Lin v = Value(s, a1, res); s.r[d.reg] = v.known ? FnOf(kCvt, v, Lin{}) : v; return; }
        case M::Add: case M::Sub: {
            Lin v = Value(s, a1, res);
            if (d.k == K::Mem) {
                const Lin a = Addr(s, d); int k;
                if (a.known && CountField(a, k) && a1.k == K::Imm) { SetCount(s, k, s.cnt[k] + (op.m == M::Add ? a1.imm : -a1.imm)); return; }
                Lin cur = Load(s, d, res);
                Store(s, d, op.m == M::Add ? Pool::Add(cur, v) : Pool::Add(cur, Pool::Mul(v, -1)), res);
                return;
            }
            if (d.k == K::Reg) s.r[d.reg] = op.m == M::Add ? Pool::Add(s.r[d.reg], v) : Pool::Add(s.r[d.reg], Pool::Mul(v, -1));
            return;
        }
        case M::Inc: case M::Dec: {
            const std::int64_t k1 = op.m == M::Inc ? 1 : -1;
            if (d.k == K::Mem) {
                const Lin a = Addr(s, d); int k;
                if (a.known && CountField(a, k)) { SetCount(s, k, s.cnt[k] + k1); return; }
                Store(s, d, Pool::Plus(Load(s, d, res), k1), res);
                return;
            }
            if (d.k == K::Reg) s.r[d.reg] = Pool::Plus(s.r[d.reg], k1);
            return;
        }
        case M::Xadd: {   // the old value comes out in the register, the sum goes in
            const Lin old = Value(s, d, res), add = s.r[a1.reg];
            Store(s, d, Pool::Add(old, add), res);
            s.r[a1.reg] = old;
            return;
        }
        case M::Neg: if (d.k == K::Reg) s.r[d.reg] = Pool::Mul(s.r[d.reg], -1); return;
        case M::Not: if (d.k == K::Reg) s.r[d.reg] = FnOf(kNot, s.r[d.reg], Lin{}); return;
        case M::Imul: {
            if (op.n == 3) { s.r[d.reg] = Pool::Mul(Value(s, a1, res), op.o[2].imm); return; }
            Lin v = Value(s, a1, res), cur = s.r[d.reg];
            if (v.known && v.t.empty()) s.r[d.reg] = Pool::Mul(cur, v.c);
            else if (cur.known && cur.t.empty()) s.r[d.reg] = Pool::Mul(v, cur.c);
            else s.r[d.reg] = FnOf(kMul, cur, v);
            return;
        }
        case M::Shl: if (d.k == K::Reg) s.r[d.reg] = Pool::Mul(s.r[d.reg], (std::int64_t)1 << (a1.imm & 63)); return;
        case M::Shr: case M::Sar:
            if (d.k == K::Reg && d.reg >= kXmm0) { s.r[d.reg] = a1.imm == 8 ? Part(s.r[d.reg], 8, 8, true) : Lin{}; return; }
            if (d.k == K::Reg) s.r[d.reg] = FnOf(op.m == M::Shr ? kShr : kSar, s.r[d.reg], Pool::Const(a1.imm)); return;
        case M::Xor:
            if (d.k == K::Reg && a1.k == K::Reg && a1.reg == d.reg) { s.r[d.reg] = Pool::Const(0); return; }
            [[fallthrough]];
        case M::And: case M::Or: {
            if (d.k != K::Reg) return;
            s.r[d.reg] = FnOf(op.m == M::And ? kAnd : op.m == M::Or ? kOr : kXor, s.r[d.reg], Value(s, a1, res));
            return;
        }
        case M::FMul: case M::FDiv: case M::FAdd: case M::FSub:
            s.r[d.reg] = FnOf(op.m == M::FMul ? kFMul : op.m == M::FDiv ? kFDiv : op.m == M::FAdd ? kFAdd : kFSub, s.r[d.reg], Value(s, a1, res));
            return;
        case M::Cmp: case M::Test: {
            s.cmpKind = op.m == M::Cmp ? 1 : 2;
            s.cmpA = Value(s, d, res);
            s.cmpB = (op.m == M::Test && d.k == K::Reg && a1.k == K::Reg && d.reg == a1.reg) ? Pool::Const(0) : Value(s, a1, res);
            return;
        }
        case M::Setcc: {
            Lin v;
            if (s.cmpKind) { Atom a{ A::Cond, op.cc, s.cmpKind == 2 ? 1 : 0 }; a.in.push_back(s.cmpA); a.in.push_back(s.cmpB); v = (s.cmpA.known && s.cmpB.known) ? pool_.Of(a) : Lin{}; }
            Store(s, d, v, res);
            return;
        }
        case M::Cmov: {
            Lin src = Value(s, a1, res), cur = s.r[d.reg];
            if (cur.known && src.known) { Atom a{ A::Choice }; a.in.push_back(cur); a.in.push_back(src); s.r[d.reg] = pool_.Of(a); }
            else s.r[d.reg] = Lin{};
            return;
        }
        case M::Pop: s.r[d.reg] = Lin{}; return;
        case M::Cdq: s.r[kRdx] = Lin{}; return;
        case M::Push: case M::Nop: return;
        default:
            ++unknown[op.code];
            s.cmpKind = 0;
            if (op.clobber1 != kNoReg && op.clobber1 < kRegs) s.r[op.clobber1] = Lin{};
            if (op.clobber2 != kNoReg && op.clobber2 < kRegs) s.r[op.clobber2] = Lin{};
            return;
        }
    }
};

// ---- chains: a value as displacements from an origin ----
// [[[ROOT+0x19930]+0x72E8]+0x18]d is origin ROOT, steps 0x19930, 0x72E8, 0x18, size 4. A step that
// indexes an array carries the element stride ([arg*0x78+[[ROOT+0x19988]+0x18]+0x30] is steps
// 0x19988, 0x18, 0x30 with stride 0x78 on the last).
// An element of an array of arrays has two strides. `via`: the step is a routine that is handed what the
// chain reached so far (1: the value there, 2: its address) and returns the next structure, a lookup by key.
struct Step { std::int64_t disp = 0, stride = 0, stride2 = 0; int via = 0; };
struct Chain { A origin = A::Root; std::vector<Step> steps; int size = 0; };

// The chain of a value that is one load, or of an address; false for anything else.
inline bool ChainOf(const Pool& p, const Lin& v, Chain& out, bool isAddress = false, int depth = 0) {
    if (!v.known || depth > 12) return false;
    Lin addr; int size = 0;
    if (isAddress) addr = v;
    else {
        if (v.c || v.t.size() != 1 || v.t[0].second != 1) return false;
        const Atom& a = p.atoms[v.t[0].first];
        if (a.a != A::Load) return false;
        addr = a.in[0]; size = a.size;
    }
    int bases = 0; std::uint32_t base = 0; std::int64_t stride = 0, stride2 = 0;
    for (const auto& t : addr.t) {
        const Atom& a = p.atoms[t.first];
        const bool pointer = a.a == A::Root || a.a == A::State || a.a == A::Load || a.a == A::Global || a.a == A::CompRef || a.a == A::Ctx || a.a == A::Call;
        if (pointer && t.second == 1) { ++bases; base = t.first; }
        else if (!stride) stride = t.second;
        else if (!stride2) stride2 = t.second;
        else return false;
    }
    if (bases != 1) return false;
    const Atom& b = p.atoms[base];
    if (b.a == A::Load) {
        Lin inner; inner.known = true; inner.t.push_back({ base, 1 });
        if (!ChainOf(p, inner, out, false, depth + 1)) return false;
    } else if (b.a == A::Call) {
        if (b.in.empty() || !b.in[0].known) return false;
        Step via;
        if (ChainOf(p, b.in[0], out, false, depth + 1)) via.via = 1;
        else if (ChainOf(p, b.in[0], out, true, depth + 1)) via.via = 2;
        else return false;
        out.steps.push_back(via);
    } else {
        out = Chain{}; out.origin = b.a;
        if (b.a == A::Global) out.steps.push_back({ b.x, 0 });
    }
    if (stride2 > stride) std::swap(stride, stride2);
    out.steps.push_back({ addr.c, stride, stride2 });
    out.size = size;
    return true;
}
// Every load inside a value (each as a value of its own), outermost first.
inline void LoadsIn(const Pool& p, const Lin& v, std::vector<Lin>& out, int depth = 0) {
    if (!v.known || depth > 12 || out.size() > 64) return;
    for (const auto& t : v.t) {
        const Atom& a = p.atoms[t.first];
        if (a.a == A::Load) { Lin l; l.known = true; l.t.push_back({ t.first, 1 }); out.push_back(l); }
        for (const Lin& in : a.in) LoadsIn(p, in, out, depth + 1);
    }
}
inline std::string ChainText(const Chain& c) {
    std::string s = c.origin == A::Root ? "ROOT" : c.origin == A::State ? "ST" : c.origin == A::Global ? "G" : c.origin == A::CompRef ? "CREF" : c.origin == A::Ctx ? "CTX" : "?";
    char buf[64];
    for (const Step& st : c.steps) {
        if (st.via) { s += st.via == 1 ? " ()" : " (&)"; continue; }
        if (st.stride2) std::snprintf(buf, sizeof(buf), " +0x%llx[i*0x%llx][j*0x%llx]", (unsigned long long)st.disp, (unsigned long long)st.stride, (unsigned long long)st.stride2);
        else if (st.stride) std::snprintf(buf, sizeof(buf), " +0x%llx[i*0x%llx]", (unsigned long long)st.disp, (unsigned long long)st.stride);
        else std::snprintf(buf, sizeof(buf), " +0x%llx", (unsigned long long)st.disp);
        s += buf;
    }
    if (c.size) { std::snprintf(buf, sizeof(buf), " :%d", c.size); s += buf; }
    return s;
}

// Every handler traced: number -> result, with the pool their values live in.
struct Atlas {
    StackDef stacks[kStacks] = { kStackDefs[0], kStackDefs[1], kStackDefs[2] };
    int stackVotes[kStacks] = { 0, 0, 0 };   // handlers that agree on each stack; 0: not read, the usual place assumed
    Pool pool;
    std::map<std::uint32_t, Result> byOp;
    std::map<std::uint16_t, int> unknown;
};
inline void Build(const std::uint8_t* file, std::size_t size, const std::map<std::uint32_t, std::uint32_t>& handlers, Atlas& out) {
    Code code;
    if (!OpenCode(file, size, code)) return;
    Tracer t(code, out.pool);
    {   // the script stacks first: every other reading rests on them
        Tracer::StackVotes votes;
        std::set<std::uint32_t> seen;
        for (const auto& kv : handlers) if (seen.insert(kv.second).second) t.Learn(kv.second, votes);
        for (int k = 0; k < kStacks; ++k) {
            std::int64_t count = 0, base = 0; int best = 0, total = 0;
            for (const auto& c : votes) {
                int sum = 0, top = 0; std::int64_t at = 0;
                for (const auto& e : c.second) if (e.first.first == kStackDefs[k].stride) { sum += e.second; if (e.second > top) { top = e.second; at = e.first.second; } }
                if (sum > total) { total = sum; best = top; count = c.first; base = at; }
            }
            if (best >= 5 && best * 10 >= total * 7) { out.stacks[k].base = base; out.stacks[k].count = count; out.stackVotes[k] = best; }
        }
        t.SetStacks(out.stacks);
    }
    std::map<std::uint32_t, std::uint32_t> first;   // operations folded onto one handler share its result
    for (const auto& kv : handlers) {
        auto f = first.find(kv.second);
        if (f != first.end()) { out.byOp[kv.first] = out.byOp[f->second]; continue; }
        first[kv.second] = kv.first;
        out.byOp[kv.first] = t.Trace(kv.second);
    }
    out.unknown = t.unknown;
}

}  // namespace rtx::paths

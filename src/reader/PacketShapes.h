// Server packets read by what their handlers do with them, beside the paired layouts of PacketReads.h.
// Two groups:
//
// Shapes: packets whose bytes move with every build. Their values are taken from the running exe's
// own handler and told apart by width and by where the handler stores them, which no build has
// changed. A packet carrying one text between its numbers is read the same way: followed with an
// empty text, the one byte no value takes is the text's place.
//
// Records: variable-length packets the handlers read front to back in network order, the same in
// every build checked. A record that does not use up its packet exactly is not reported.
#pragma once
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include "../../companion/PacketReads.h"
#include "EventZone.h"   // the loaded map's base tile

namespace rtx::shapes {

using Escape = std::string (*)(const std::uint8_t* s, std::uint32_t n);

// One value: the only field of this width whose value goes to every place in `sink`, separated by
// spaces ("" any, "!x" not to x). A name starting with '@' is a tile counted from the map's base
// (an even one of a pair is x, the other y; 255 is none), one starting with '^' the high byte of
// the value after it.
struct Want { const char* name; int width; const char* sink; };
// `fixed`: the packet's length, for a text packet the bytes beside its text and terminator.
struct Shape { int op; int fixed; const char* text; std::vector<Want> want; const char* list; };   // list: the fields no Want took, in wire order

inline const std::vector<Shape>& All() {
    static const std::vector<Shape> k = {
        { 0x1E,  2, "value", { { "id", 2, "" } }, nullptr },
        { 0x51,  2, "value", { { "id", 2, "" } }, nullptr },
        { 0x73,  4, "text",  { { "component", 4, "" } }, nullptr },
        { 0x8E,  4, "text",  { { "npc", 2, "" } }, nullptr },
        { 0x63,  4, "text",  { { "slot", 1, "cmp:8" }, { "top", 1, "!cmp:8" }, { "cursor", 2, "" } }, nullptr },
        { 0x01, 19, nullptr, { { "interface", 2, "" } }, nullptr },
        { 0x64, 23, nullptr, { { "interface", 2, "" }, { "parent", 4, "" }, { "type", 1, "" } }, nullptr },
        { 0x0D, 25, nullptr, { { "interface", 2, "arg:rdx" }, { "parent", 4, "" }, { "type", 1, "" }, { "player", 2, "!arg:rdx" } }, nullptr },
        { 0x2A, 25, nullptr, { { "interface", 2, "arg:rdx" }, { "parent", 4, "" }, { "type", 1, "" }, { "npc", 2, "!arg:rdx" } }, nullptr },
        { 0x5B, 30, nullptr, { { "interface", 2, "" }, { "parent", 4, "!cmp:-1" }, { "type", 1, "" }, { "item", 3, "" }, { "square", 4, "cmp:-1" } }, nullptr },
        { 0x6F, 32, nullptr, { { "interface", 2, "" }, { "type", 1, "!and:0x1f" }, { "loc", 1, "and:0x1f" }, { "square", 4, "cmp:-1" } }, nullptr },
        { 0x34,  6, nullptr, { { "@x", 1, "via:rdx" }, { "@y", 1, "via:r8" }, { "height", 2, "" }, { "speed", 1, "arg:s20" }, { "accel", 1, "arg:s28" } }, nullptr },
        { 0x5A,  6, nullptr, { { "@x", 1, "via:rdx" }, { "@y", 1, "via:r8" }, { "^", 1, "via:r9 !idx:4" }, { "height", 1, "via:r9 idx:4" }, { "speed", 1, "arg:s20" }, { "accel", 1, "arg:s28" } }, nullptr },
        { 0x6E, 10, nullptr, { { "@x", 1, "via:r8" }, { "@y", 1, "via:r9" }, { "type", 1, "arg:s20" }, { "target", 4, "arg:s28" }, { "@targetX", 1, "via:s30" }, { "@targetY", 1, "via:s38" }, { "plane", 1, "arg:s40" } }, nullptr },
        { 0x5E, 19, nullptr, { { "npc", 2, "" }, { "speed", 1, "" } }, "tint" },
        { 0xAB, 17, nullptr, {}, "tint" },
    };
    return k;
}

struct Read { const Shape* shape = nullptr; int textAt = -1; std::vector<std::pair<const char*, rtx::preads::Field>> named; std::vector<rtx::preads::Field> list; };
inline std::map<int, Read>& Current() { static std::map<int, Read> m; return m; }

inline bool Takes(const rtx::preads::Field& f, const Want& w) {
    if (f.width != w.width) return false;
    for (const char* s = w.sink; *s;) {
        const char* e = s; while (*e && *e != ' ') ++e;
        const bool no = *s == '!'; if (no) ++s;
        if ((f.sinks.count(std::string(s, e)) != 0) == no) return false;
        s = *e ? e + 1 : e;
    }
    return true;
}

// Every shape from the running exe's handlers. One whose values are not all found, or found twice,
// is left out and its packet stays raw.
inline void Derive(const std::uint8_t* file, std::size_t size, const std::uint32_t* invokeOf, std::size_t invokeN) {
    std::map<int, Read> out;
    rtx::pktid::detail::Pe pe;
    if (rtx::pktid::detail::Open(file, size, pe)) for (const Shape& s : All()) {
        const int live = rtx::pktid::LiveOf(s.op);
        if (live < 0 || (std::size_t)live >= invokeN || !invokeOf[live]) continue;
        rtx::preads::Program p;
        const int len = s.fixed + (s.text ? 1 : 0);
        rtx::preads::Extract(pe, invokeOf[live], len, p);
        // ways that split on a value's range read the same bytes: the last one leaves the value as sent
        const rtx::preads::Program& q = p.forms.empty() ? p : p.forms.back();
        Read r; r.shape = &s;
        if (s.text) {
            int gaps = 0;
            for (int i = 0; i < len; ++i) if (!((q.read >> i) & 1)) { r.textAt = i; ++gaps; }
            if (gaps != 1) continue;
        }
        std::vector<char> used(q.fields.size(), 0);
        bool ok = true;
        for (const Want& w : s.want) {
            int at = -1, n = 0;
            for (std::size_t i = 0; i < q.fields.size(); ++i) if (Takes(q.fields[i], w)) { at = (int)i; ++n; }
            if (n != 1 || used[(std::size_t)at]) { ok = false; break; }
            used[(std::size_t)at] = 1;
            r.named.emplace_back(w.name, q.fields[(std::size_t)at]);
        }
        if (!ok) continue;
        if (s.list) {
            for (std::size_t i = 0; i < q.fields.size(); ++i) if (!used[i] && q.fields[i].width == 4) r.list.push_back(q.fields[i]);
            if (r.list.size() != 4) continue;
        }
        out[s.op] = std::move(r);
    }
    Current() = std::move(out);
}

// A packed world square: level, x, y; -1 is none.
inline void SquareJson(std::string& o, std::uint32_t v) {
    char t[80];
    if (v == 0xFFFFFFFFu) { o += ",\"square\":null"; return; }
    std::snprintf(t, sizeof(t), ",\"square\":{\"x\":%u,\"y\":%u,\"plane\":%u}", (v >> 14) & 0x3FFF, v & 0x3FFF, (v >> 28) & 3);
    o += t;
}

inline bool ShapeJson(std::string& o, int op, const char* kind, const std::uint8_t* b, std::uint32_t n, int len, Escape esc) {
    const auto it = Current().find(op);
    if (it == Current().end() || (int)n != len) return false;
    const Read& r = it->second;
    std::vector<std::uint8_t> flat;
    std::string text;
    if (r.shape->text) {
        // the packet with its text taken out: the numbers sit where the handler was followed
        const std::uint32_t tail = (std::uint32_t)(r.shape->fixed - r.textAt);
        if (n < (std::uint32_t)r.shape->fixed + 1) return false;
        const std::uint32_t end = n - 1 - tail;                       // the terminator's place
        for (std::uint32_t i = (std::uint32_t)r.textAt; i < end; ++i) if (!b[i]) return false;
        if (b[end]) return false;
        text = esc(b + r.textAt, end - (std::uint32_t)r.textAt);
        flat.assign(b, b + r.textAt);
        flat.insert(flat.end(), b + end, b + n);
        b = flat.data(); n = (std::uint32_t)flat.size();
    } else if ((int)n != r.shape->fixed) return false;
    std::string v = "\"kind\":\""; v += kind; v += "\"";
    std::int64_t high = 0;
    bool axisY = false;
    for (const auto& f : r.named) {
        std::int64_t x = 0;
        if (!rtx::preads::Value(f.second, b, n, x)) return false;
        const std::string nm = f.first;
        if (nm[0] == '^') { high = (x & 0xFF) << 8; continue; }
        if (nm[0] == '@') {
            x &= 0xFF;
            v += ",\"" + nm.substr(1) + "\":" + (x == 255 ? std::string("null") : std::to_string(x + (axisY ? rtx::evzone::g_mapBaseY : rtx::evzone::g_mapBaseX)));
            axisY = !axisY;
            continue;
        }
        if (nm == "plane" && (x & 0xFF) == 255) { v += ",\"plane\":null"; continue; }
        x += high; high = 0;
        if (nm == "square") { SquareJson(v, (std::uint32_t)x); continue; }
        if (nm == "cursor" && x == 0xFFFF) x = -1;
        if (nm == "target") x = (std::int32_t)x;
        if (nm == "parent" || nm == "component") {
            char t[80]; std::snprintf(t, sizeof(t), ",\"%s\":{\"interface\":%u,\"component\":%u}", nm.c_str(), (unsigned)((x >> 16) & 0xFFFF), (unsigned)(x & 0xFFFF));
            v += t; continue;
        }
        if (nm == "loc") { v += ",\"shape\":" + std::to_string((x >> 2) & 0x1F) + ",\"rotation\":" + std::to_string(x & 3); continue; }
        v += ",\"" + nm + "\":" + std::to_string(x);
    }
    if (r.shape->list) {
        v += ",\""; v += r.shape->list; v += "\":[";
        for (std::size_t i = 0; i < r.list.size(); ++i) {
            std::int64_t x = 0;
            if (!rtx::preads::Value(r.list[i], b, n, x)) return false;
            v += (i ? "," : "") + std::to_string((std::int32_t)x);
        }
        v += "]";
    }
    if (r.shape->text) { v += ",\""; v += r.shape->text; v += "\":\"" + text + "\""; }
    o += v;
    return true;
}

// ---- records ----

struct Cur {
    const std::uint8_t* b; std::uint32_t n, p = 0; bool ok = true; Escape esc;
    std::uint32_t U(int bytes) {
        if (!ok || p + (std::uint32_t)bytes > n) { ok = false; return 0; }
        std::uint32_t v = 0; for (int i = 0; i < bytes; ++i) v = (v << 8) | b[p++];
        return v;
    }
    int S8() { return (std::int8_t)U(1); }
    std::int32_t I32() { return (std::int32_t)U(4); }
    std::string Str() {
        const std::uint32_t s = p;
        while (ok && p < n && b[p]) ++p;
        if (!ok || p >= n) { ok = false; return {}; }
        return esc(b + s, p++ - s);
    }
    std::uint32_t Left() const { return p < n ? n - p : 0; }
    bool End() const { return ok && p == n; }
};

struct Out {
    std::string s;
    void Num(const char* k, std::int64_t v) { s += ",\""; s += k; s += "\":" + std::to_string(v); }
    void Str(const char* k, const std::string& escaped) { s += ",\""; s += k; s += "\":\"" + escaped + "\""; }
    void Bool(const char* k, bool v) { s += ",\""; s += k; s += v ? "\":true" : "\":false"; }
    void Id(Cur& c) { const std::uint64_t hi = c.U(2), lo = c.U(3); Num("messageId", (std::int64_t)((hi << 24) + lo)); }
};

// Chat heads end in the phrase or the packed text: its length is reported, the line itself is in
// the chat store.
inline bool ChatRest(Cur& c, Out& o, bool phrase) {
    if (phrase) { o.Num("phrase", c.U(2)); }
    o.Num(phrase ? "phraseBytes" : "textBytes", c.Left());
    c.p = c.n;
    return c.ok;
}
inline void Sender(Cur& c, Out& o) {
    const bool display = c.U(1) == 1;
    const std::string name = c.Str();
    o.Str("name", name);
    if (display) o.Str("displayName", c.Str());
}

// `len` is the wire length; past the kept bytes only a list reports what it has, marked partial.
inline bool RecordJson(std::string& out, int op, const char* kind, const std::uint8_t* b, std::uint32_t n, int len, Escape esc) {
    Cur c{ b, n, 0, true, esc }; Out o;
    const bool cut = len > (int)n;
    bool partial = false, done = false;
    switch (op) {
    case 0x03: {   // friends: the whole list at login, then one entry each time a friend changes world or logs out
        o.s += ",\"entries\":["; bool first = true;
        while (c.Left()) {
            Out e; const std::uint32_t flag = c.U(1);
            e.Str("name", c.Str()); e.Str("previousName", c.Str());
            const std::uint32_t world = c.U(2);
            e.Num("world", world); e.Num("rank", c.U(1)); e.Num("flags", c.U(1));
            if (world) { e.Str("worldName", c.Str()); e.Num("platform", c.U(1)); e.Num("worldFlags", c.U(4)); }
            e.Str("note", c.Str()); e.Bool("renamed", flag == 1);   // 1: the entry is found under the previous name
            if (!c.ok) break;
            o.s += (first ? "{" : ",{") + e.s.substr(1) + "}"; first = false;
        }
        o.s += "]"; done = c.End(); if (!done && cut) done = partial = true;
        break;
    }
    case 0x0A: {   // ignore list: entries to the end of the packet
        o.s += ",\"entries\":["; bool first = true;
        while (c.Left()) {
            Out e; const std::uint32_t flags = c.U(1);
            e.Str("name", c.Str()); e.Str("previousName", c.Str()); e.Str("note", c.Str());
            e.Bool("renamed", (flags & 1) != 0); e.Bool("temporary", (flags & 2) != 0);
            if (!c.ok) break;
            o.s += (first ? "{" : ",{") + e.s.substr(1) + "}"; first = false;
        }
        o.s += "]"; done = c.End(); if (!done && cut) done = partial = true;
        break;
    }
    case 0x0C:     // event range: a mask per child follows, which the client passes over
        o.Num("parent", c.U(2)); o.Num("start", c.U(2)); o.Num("end", c.U(2));
        done = c.ok; break;
    case 0x0F: o.Str("name", c.Str()); done = ChatRest(c, o, false); break;
    case 0x12: {   // camera state: which parts follow is in the flags and the mask
        const std::uint32_t flags = c.U(1);
        o.Num("flags", flags);
        if (flags & 8) o.Num("lookAtMode", c.U(1));
        if (flags & 16) o.Num("positionMode", c.U(1));
        if (flags & 128) o.Num("mask", c.U(2));
        done = c.ok; break;
    }
    case 0x16: o.Num("channel", c.S8()); o.Str("name", c.Str()); o.Id(c); o.Num("rank", c.U(1)); done = ChatRest(c, o, false); break;
    case 0x1D: {   // friends chat channel; an empty packet: left it
        if (!n) { o.Bool("cleared", true); done = len == 0; break; }
        o.Str("owner", c.Str()); if (c.U(1) == 1) c.Str();
        o.Str("channel", c.Str()); o.Num("minKickRank", c.S8());
        int count = (int)c.U(1);
        if (count >= 0x80) { count = ((count << 8) | (int)c.U(1)) - 0x8000; }
        --count;
        o.Num("count", count); o.s += ",\"users\":[";
        int i = 0;
        for (; i < count && c.ok; ++i) {
            Out e; e.Str("name", c.Str()); if (c.U(1) == 1) c.Str();
            e.Num("world", c.U(2)); e.Num("rank", c.S8()); e.Str("displayName", c.Str());
            if (c.ok) o.s += (i ? ",{" : "{") + e.s.substr(1) + "}";
        }
        o.s += "]"; done = c.End(); if (!done && cut && i) done = partial = true;
        break;
    }
    case 0x22: {   // friends chat user; rank -128: left
        o.Str("name", c.Str()); if (c.U(1) == 1) c.Str();
        o.Num("world", c.U(2)); const int rank = c.S8(); o.Num("rank", rank); o.Bool("left", rank == -128);
        if (rank != -128) o.Str("displayName", c.Str());
        done = c.End(); break;
    }
    case 0x2B: Sender(c, o); o.Id(c); o.Num("rank", c.U(1)); done = ChatRest(c, o, true); break;
    case 0x37: o.Str("name", c.Str()); done = ChatRest(c, o, true); break;
    case 0x3A: {   // one slot: 7FFF in the short form is none
        o.Num("slot", c.U(1));
        std::int64_t v = -1;
        if (c.Left() && c.b[c.p] < 0x80) { v = c.U(2); if (v == 0x7FFF) v = -1; } else v = c.U(4) & 0x7FFFFFFF;
        o.Num("value", v); done = c.ok; break;
    }
    case 0x3C: case 0x78: Sender(c, o); o.Str("channel", c.Str()); o.Id(c); o.Num("rank", c.U(1)); done = ChatRest(c, o, op == 0x78); break;
    case 0x3D: case 0x40: case 0x42: case 0x7D: {   // clan data: whose, and whether it only clears
        const int slot = c.S8(); o.Num("channel", slot); o.Bool("guest", slot < 0);
        if (op == 0x40 || op == 0x42) o.Bool("cleared", len == 1);
        done = c.ok; break;
    }
    case 0x4D: o.Num("channel", c.S8()); o.Str("name", c.Str()); o.Id(c); o.Num("rank", c.U(1)); done = ChatRest(c, o, true); break;
    case 0x4E: Sender(c, o); o.Id(c); o.Num("rank", c.U(1)); done = ChatRest(c, o, false); break;
    case 0x59: {   // public chat: the player's index, then colour and effect
        o.Num("player", c.U(2)); const std::uint32_t fx = c.U(2);
        const bool quick = (fx & 0x8000) != 0;
        o.Num("colour", (fx >> 8) & 0x7F); o.Num("effect", fx & 0xFF); o.Num("rank", c.U(1));
        done = ChatRest(c, o, quick); break;
    }
    case 0x79: { const std::uint32_t ch = c.U(1); o.Num("channel", ch & 0x7F); o.Bool("guest", (ch & 0x80) != 0); o.Id(c); done = ChatRest(c, o, false); break; }
    case 0x7B: if (n > 2) o.Str("text", c.Str()); if (c.Left()) { const std::uint32_t id = c.U(2); o.Num("id", id == 0xFFFF ? -1 : (std::int64_t)id); } done = c.End(); break;
    case 0x86: o.Str("name", c.Str()); done = c.End(); break;
    case 0x08: o.Num("id", c.U(2)); o.Num("valueBytes", c.Left()); done = c.ok; break;
    case 0x8C: o.Num("member", c.U(2)); o.Bool("reset", c.U(1) == 1); o.Num("valueBytes", c.Left()); done = c.ok; break;
    case 0x93: o.Str("text", c.Str()); done = c.End(); break;
    case 0x94: o.Num("world", c.U(2)); o.Str("host", c.Str()); o.Num("port", c.U(2)); o.Num("port2", c.U(2)); o.Bool("flag", c.U(1) == 1); done = c.End(); break;
    case 0xA3: o.Num("flags", c.U(1)); done = c.ok; break;
    case 0xA6: o.Num("index", c.U(1)); o.Num("flags", c.U(1)); done = c.ok; break;
    case 0xAF: case 0xC7: o.Str("name", c.Str()); o.Id(c); o.Num("rank", c.U(1)); o.Num("type", c.U(1)); done = ChatRest(c, o, op == 0xC7); break;
    case 0xB1: {
        const std::int32_t count = c.I32(); o.Num("count", count); o.s += ",\"values\":[";
        int i = 0; for (; i < count && c.Left() >= 4; ++i) o.s += (i ? "," : "") + std::to_string(c.I32());
        o.s += "]";
        if (i == count && c.Left() == 4) { o.Num("last", c.I32()); done = c.End(); }
        else if (cut) done = partial = true;
        break;
    }
    case 0xB9: {   // the whole tracker grid: each group's rows and columns, then its cells column by column
        const int groups = (int)c.U(1); o.s += ",\"groups\":[";
        int g = 0;
        for (; g < groups && c.ok; ++g) {
            Out e; e.Num("id", c.I32());
            const int cols = (int)c.U(1); e.s += ",\"columns\":["; for (int i = 0; i < cols && c.ok; ++i) e.s += (i ? "," : "") + std::to_string(c.I32());
            const int rows = (int)c.U(1); e.s += "],\"rows\":["; for (int i = 0; i < rows && c.ok; ++i) e.s += (i ? "," : "") + std::to_string(c.I32());
            e.s += "],\"values\":[";
            for (int i = 0; i < cols && c.ok; ++i) {
                c.U(1); e.s += i ? ",[" : "[";
                for (int r = 0; r < rows && c.ok; ++r) e.s += (r ? "," : "") + (c.U(1) ? std::to_string(c.I32()) : std::string("null"));
                e.s += "]";
            }
            e.s += "]";
            if (!c.ok) break;
            o.s += (g ? ",{" : "{") + e.s.substr(1) + "}";
        }
        o.s += "]"; done = c.End(); if (!done && cut) done = partial = true;
        break;
    }
    case 0xCC: o.Str("name", c.Str()); o.Num("world", c.U(2)); o.Num("a", c.U(2)); o.Num("b", c.U(2)); done = c.End(); break;
    case 0xD2: o.Bool("cleared", len == 0); done = true; break;
    default: return false;
    }
    if (!done || (cut && !partial && !c.ok)) return false;
    out += "\"kind\":\""; out += kind; out += "\""; out += o.s;
    if (partial) out += ",\"partial\":true";
    return true;
}

// The value names each decoder here gives, for the list of kinds.
inline std::string NamesOf(int op) {
    for (const Shape& s : All()) if (s.op == op) {
        std::string t;
        for (const Want& w : s.want) { const std::string n = w.name[0] == '@' ? w.name + 1 : w.name; if (n[0] == '^') continue; t += (t.empty() ? "" : ",") + (n == "loc" ? std::string("shape,rotation") : n); }
        if (s.list) { t += t.empty() ? "" : ","; t += s.list; }
        if (s.text) { t += t.empty() ? "" : ","; t += s.text; }
        return t;
    }
    switch (op) {
    case 0x08: return "id,valueBytes";
    case 0x0A: return "entries";
    case 0x0C: return "parent,start,end";
    case 0x0F: return "name,textBytes";
    case 0x12: return "flags,lookAtMode,positionMode,mask";
    case 0x16: return "channel,name,messageId,rank,textBytes";
    case 0x1D: return "cleared,owner,channel,minKickRank,count,users";
    case 0x22: return "name,world,rank,left,displayName";
    case 0x2B: return "name,displayName,messageId,rank,phrase";
    case 0x37: return "name,phrase";
    case 0x3A: return "slot,value";
    case 0x3C: return "name,displayName,channel,messageId,rank,textBytes";
    case 0x3D: case 0x7D: return "channel,guest";
    case 0x40: case 0x42: return "channel,guest,cleared";
    case 0x4D: return "channel,name,messageId,rank,phrase";
    case 0x4E: return "name,displayName,messageId,rank,textBytes";
    case 0x59: return "player,colour,effect,rank,textBytes,phrase";
    case 0x78: return "name,displayName,channel,messageId,rank,phrase";
    case 0x79: return "channel,guest,messageId,textBytes";
    case 0x7B: return "text,id";
    case 0x86: return "name";
    case 0x8C: return "member,reset,valueBytes";
    case 0x93: return "text";
    case 0x94: return "world,host,port,port2,flag";
    case 0xA3: return "flags";
    case 0xA6: return "index,flags";
    case 0xAF: return "name,messageId,rank,type,textBytes";
    case 0xB1: return "count,values,last";
    case 0xB9: return "groups";
    case 0xC7: return "name,messageId,rank,type,phrase";
    case 0xCC: return "name,world,a,b";
    case 0xD2: return "cleared";
    default: return {};
    }
}

}  // namespace rtx::shapes

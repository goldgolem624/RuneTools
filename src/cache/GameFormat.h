#pragma once
// What the game's own decoders read after each opcode of a cache record, as the client learned it
// from the game's code (reader/Configs.h). A decoder here that meets an opcode it does not know asks
// for the game's shape of it and steps over the payload the way the game reads it, so a new opcode
// costs the one field it carries and not the rest of the record.
//
// A shape is a string of reads: b w t i q are 1, 2, 3, 4 and 8 bytes; m is 2 bytes, or 4 when the
// first has its top bit set; n is 1 byte, or 2 when its top bit is set; s is a text ending in a zero
// byte; ( ) holds what is read once per count, the count being the number read just before. A shape
// holding ? is one the game reads in a way not followed: it is never used.
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "InputStream.h"

namespace rtx::cache::gamefmt {

struct Type {
    std::uint32_t decoder = 0;              // where the game's routine sits, for reports
    std::map<int, std::string> shape;       // opcode -> shape; every opcode the game's decoder handles
    std::string kind;                       // the scripting interface's class for these records, when known
    std::map<int, std::string> field;       // opcode -> that interface's name for the field it fills
};

inline std::mutex& Mu() { static std::mutex m; return m; }
inline std::vector<Type>& All() { static std::vector<Type> v; return v; }
inline int& Gen() { static int g = 0; return g; }

// The shapes are read from the game's exe the first time a decoder meets an opcode it does not
// know, so a client whose decoders know every opcode never pays for it. `Learner` does the reading
// (it calls Set); it is given by the layer that can open the exe.
inline std::function<void()>& Learner() { static std::function<void()> f; return f; }
inline std::atomic<bool>& Asked() { static std::atomic<bool> a{ false }; return a; }

inline void Set(std::vector<Type> types) {
    std::lock_guard<std::mutex> lk(Mu());
    All() = std::move(types);
    ++Gen();
}

// Steps over one payload. False when the shape cannot be followed or runs past the record.
inline bool Skip(InputStream& s, const std::string& shape) {
    if (shape.find('?') != std::string::npos) return false;
    long long last = 0;
    for (std::size_t i = 0; i < shape.size(); ++i) {
        switch (shape[i]) {
            case 'b': last = s.ReadUnsignedByte(); break;
            case 'w': last = s.ReadUnsignedShort(); break;
            case 't': last = s.Read24BitInt(); break;
            case 'i': last = (unsigned)s.ReadInt(); break;
            case 'q': s.ReadLong(); last = 0; break;
            case 'm': last = s.peek(s.offset()) > 0x7f ? (s.ReadInt() & 0x7fffffff) : s.ReadUnsignedShort(); break;
            case 'n': last = s.peek(s.offset()) > 0x7f ? (s.ReadUnsignedShort() & 0x7fff) : s.ReadUnsignedByte(); break;
            case 's': (void)s.ReadString(); last = 0; break;
            case '(': {
                const std::size_t close = shape.find(')', i);
                if (close == std::string::npos) return false;
                const std::string body = shape.substr(i + 1, close - i - 1);
                if (last < 0 || last > 0x10000) return false;
                for (long long k = 0; k < last; ++k) { if (!Skip(s, body) || s.overran()) return false; }
                i = close; last = 0;
                break;
            }
            default: return false;
        }
        if (s.overran()) return false;
    }
    return true;
}

// Reads one payload as the shape says and keeps its numbers (texts are skipped). False as Skip.
inline bool Read(InputStream& s, const std::string& shape, std::vector<long long>& out) {
    if (shape.find('?') != std::string::npos) return false;
    long long last = 0;
    for (std::size_t i = 0; i < shape.size(); ++i) {
        switch (shape[i]) {
            case 'b': last = s.ReadUnsignedByte(); out.push_back(last); break;
            case 'w': last = s.ReadUnsignedShort(); out.push_back(last); break;
            case 't': last = s.Read24BitInt(); out.push_back(last); break;
            case 'i': last = s.ReadInt(); out.push_back(last); break;
            case 'q': last = s.ReadLong(); out.push_back(last); break;
            case 'm': last = s.peek(s.offset()) > 0x7f ? (s.ReadInt() & 0x7fffffff) : s.ReadUnsignedShort(); out.push_back(last); break;
            case 'n': last = s.peek(s.offset()) > 0x7f ? (s.ReadUnsignedShort() & 0x7fff) : s.ReadUnsignedByte(); out.push_back(last); break;
            case 's': (void)s.ReadString(); last = 0; break;
            case '(': {
                const std::size_t close = shape.find(')', i);
                if (close == std::string::npos) return false;
                const std::string body = shape.substr(i + 1, close - i - 1);
                if (last < 0 || last > 0x10000) return false;
                for (long long k = 0; k < last; ++k) { if (!Read(s, body, out) || s.overran()) return false; }
                i = close; last = 0;
                break;
            }
            default: return false;
        }
        if (s.overran()) return false;
    }
    return true;
}

// The game's decoder for the records a decoder here reads: the one whose opcodes agree best with
// the opcodes that decoder knows. None when no type stands clear of the others.
inline const Type* Match(const std::set<int>& known) {
    const Type* best = nullptr; double bestScore = 0, second = 0;
    for (const Type& t : All()) {
        int both = 0;
        for (int op : known) if (t.shape.count(op)) ++both;
        const double all = (double)known.size() + (double)t.shape.size() - both;
        const double score = all > 0 ? both / all : 0;
        if (score > bestScore) { second = bestScore; bestScore = score; best = &t; }
        else if (score > second) second = score;
    }
    return bestScore >= 0.5 && bestScore - second >= 0.15 ? best : nullptr;
}

struct Site;
inline std::vector<Site*>& Sites() { static std::vector<Site*> v; return v; }

// One decoder's view: which opcodes it knows (asked once), and the game's type matched to them.
struct Site {
    const char* what;
    std::set<int> known; bool asked = false;
    int gen = -1; std::map<int, std::string> shape, field; std::string kind;
    std::map<int, long long> stepped;   // unknown opcodes stepped over by the game's shape, and how often
    explicit Site(const char* name) : what(name) { std::lock_guard<std::mutex> lk(Mu()); Sites().push_back(this); }
    template <class Knows>
    bool StepOver(InputStream& s, int op, Knows&& knows) {
        if (!Asked().exchange(true) && Learner()) Learner()();
        std::lock_guard<std::mutex> lk(Mu());
        if (!asked) { asked = true; for (int o = 1; o < 256; ++o) if (knows(o)) known.insert(o); }
        if (gen != Gen()) { gen = Gen(); shape.clear(); field.clear(); kind.clear(); if (const Type* t = Match(known)) { shape = t->shape; field = t->field; kind = t->kind; } }
        if (shape.empty()) return false;
        auto it = shape.find(op);
        if (it == shape.end()) { ++stepped[op]; return true; }   // the game's decoder has no case for it: it reads nothing
        InputStream trial = s;   // a shape that does not fit leaves the record where it was
        if (!Skip(trial, it->second)) return false;
        s.seek(trial.offset());
        ++stepped[op];
        return true;
    }
};

// What the decoders stepped over since the client started: "items: opcode 46 x12 (ObjType.foo)".
inline std::string SteppedText() {
    std::lock_guard<std::mutex> lk(Mu());
    std::string out;
    for (const Site* s : Sites()) {
        for (const auto& kv : s->stepped) {
            out += (out.empty() ? "" : "; ") + std::string(s->what) + ": opcode " + std::to_string(kv.first) + " x" + std::to_string(kv.second);
            auto f = s->field.find(kv.first);
            if (f != s->field.end()) out += " (" + s->kind.substr(s->kind.rfind(':') == std::string::npos ? 0 : s->kind.rfind(':') + 1) + "." + f->second + ")";
        }
    }
    return out;
}

}  // namespace rtx::cache::gamefmt

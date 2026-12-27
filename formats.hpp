// Reads other bots' macros. Plain C++ so it can be tested without the game.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace formats {
struct Event { int tick; int button; bool down; bool p1; float x = -1e9f, y = -1e9f; double vy = 1e9; };
struct Macro { std::vector<Event> events; double fps = 240; std::string type; };

// A tiny value tree shared by the JSON and MessagePack readers
struct Node {
    double number = 0;
    std::map<std::string, Node> object;
    std::vector<Node> array;
    bool has(char const* k) const { return object.count(k) > 0; }
    Node const& operator[](char const* k) const {
        static Node const none;
        auto it = object.find(k);
        return it == object.end() ? none : it->second;
    }
    std::string text;
};

struct Reader {
    std::string const& data;
    size_t pos = 0;
    bool ok = true;
    int depth = 0;
    uint8_t byte() {
        if (pos >= data.size()) { ok = false; return 0; }
        return static_cast<uint8_t>(data[pos++]);
    }
    uint64_t big(int n) {
        uint64_t v = 0;
        for (int i = 0; i < n; i++) v = (v << 8) | byte();
        return v;
    }
    float bigFloat() { uint32_t b = static_cast<uint32_t>(big(4)); float f; std::memcpy(&f, &b, 4); return f; }
    double bigDouble() { uint64_t b = big(8); double f; std::memcpy(&f, &b, 8); return f; }
    std::string bytes(size_t n) {
        if (n > data.size() - pos) { ok = false; return {}; }
        auto out = data.substr(pos, n);
        pos += n;
        return out;
    }

    Node msgpack() {
        Node node;
        if (!ok || ++depth > 32) { ok = false; return node; }
        uint8_t t = byte();
        auto map = [&](size_t n) {
            for (size_t i = 0; i < n && ok; i++) {
                auto key = msgpack().text;
                node.object[key] = msgpack();
            }
        };
        auto list = [&](size_t n) { for (size_t i = 0; i < n && ok; i++) node.array.push_back(msgpack()); };
        if (t < 0x80) node.number = t;
        else if (t < 0x90) map(t & 15);
        else if (t < 0xa0) list(t & 15);
        else if (t < 0xc0) node.text = bytes(t & 31);
        else if (t >= 0xe0) node.number = static_cast<int8_t>(t);
        else switch (t) {
            case 0xc0: break;
            case 0xc2: break;
            case 0xc3: node.number = 1; break;
            case 0xc4: node.text = bytes(big(1)); break;
            case 0xc5: node.text = bytes(big(2)); break;
            case 0xc6: node.text = bytes(big(4)); break;
            case 0xca: node.number = bigFloat(); break;
            case 0xcb: node.number = bigDouble(); break;
            case 0xcc: node.number = big(1); break;
            case 0xcd: node.number = big(2); break;
            case 0xce: node.number = big(4); break;
            case 0xcf: node.number = static_cast<double>(big(8)); break;
            case 0xd0: node.number = static_cast<int8_t>(big(1)); break;
            case 0xd1: node.number = static_cast<int16_t>(big(2)); break;
            case 0xd2: node.number = static_cast<int32_t>(big(4)); break;
            case 0xd3: node.number = static_cast<double>(static_cast<int64_t>(big(8))); break;
            case 0xd9: node.text = bytes(big(1)); break;
            case 0xda: node.text = bytes(big(2)); break;
            case 0xdb: node.text = bytes(big(4)); break;
            case 0xdc: list(big(2)); break;
            case 0xdd: list(big(4)); break;
            case 0xde: map(big(2)); break;
            case 0xdf: map(big(4)); break;
            default: ok = false;
        }
        --depth;
        return node;
    }

    void space() {
        while (pos < data.size() && std::strchr(" \t\r\n,:", data[pos]) && data[pos]) ++pos;
    }
    std::string quoted() {
        std::string out;
        ++pos; // opening quote
        while (pos < data.size() && data[pos] != '"') {
            if (data[pos] == '\\') ++pos;
            if (pos < data.size()) out += data[pos++];
        }
        if (pos >= data.size()) ok = false;
        ++pos;
        return out;
    }
    Node json() {
        Node node;
        space();
        if (!ok || pos >= data.size() || ++depth > 32) { ok = false; return node; }
        char c = data[pos];
        if (c == '{' || c == '[') {
            ++pos;
            char close = c == '{' ? '}' : ']';
            for (space(); ok && pos < data.size() && data[pos] != close; space()) {
                if (c == '[') node.array.push_back(json());
                else if (data[pos] == '"') { auto key = quoted(); node.object[key] = json(); }
                else ok = false;
            }
            if (pos >= data.size()) ok = false;
            ++pos;
        }
        else if (c == '"') node.text = quoted();
        else {
            auto start = pos;
            while (pos < data.size() && !std::strchr(" \t\r\n,:]}", data[pos])) ++pos;
            auto word = data.substr(start, pos - start);
            node.number = word == "true" ? 1 : std::strtod(word.c_str(), nullptr);
        }
        --depth;
        return node;
    }

    // gdr2 stores whole numbers in 7-bit groups
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            uint8_t b = byte();
            v |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) break;
        }
        return v;
    }
};

// .gdr (xdBot, Mega Hack export and others), Mega Hack JSON and TASBot JSON
inline bool fromTree(Node const& root, Macro& m) {
    if (root.has("inputs")) {
        m.type = "gdr";
        if (root.has("framerate")) m.fps = root["framerate"].number;
        std::map<int, std::pair<float, float>> fixes;
        for (auto const& f : root["frameFixes"].array) {
            auto const& p = f["p1"];
            if (p.has("x") && p.has("y")) {
                fixes[static_cast<int>(f["frame"].number)] = { static_cast<float>(p["x"].number), static_cast<float>(p["y"].number) };
            }
        }
        // xdBot and the gdr spec disagree on what "2p" means, so take the first input as player 1
        bool firstFlag = false;
        double earliest = 1e18;
        for (auto const& i : root["inputs"].array) {
            if (i["frame"].number < earliest) { earliest = i["frame"].number; firstFlag = i["2p"].number != 0; }
        }
        for (auto const& i : root["inputs"].array) {
            Event e { static_cast<int>(i["frame"].number), i.has("btn") ? static_cast<int>(i["btn"].number) : 1,
                i["down"].number != 0, (i["2p"].number != 0) == firstFlag };
            auto fix = fixes.find(e.tick);
            if (fix != fixes.end() && e.p1) { e.x = fix->second.first; e.y = fix->second.second; }
            m.events.push_back(e);
        }
    }
    else if (root.has("events")) {
        m.type = "Mega Hack";
        if (root["meta"].has("fps")) m.fps = root["meta"]["fps"].number;
        for (auto const& i : root["events"].array) {
            if (!i.has("down")) continue;
            m.events.push_back({ static_cast<int>(i["frame"].number), 1, i["down"].number != 0, i["p2"].number == 0 });
        }
    }
    else if (root.has("macro")) {
        m.type = "TASBot";
        if (root.has("fps")) m.fps = root["fps"].number;
        for (auto const& i : root["macro"].array) {
            int tick = static_cast<int>(i["frame"].number);
            for (int player = 1; player <= 2; player++) {
                int click = static_cast<int>(i[player == 1 ? "player_1" : "player_2"]["click"].number);
                if (click == 1 || click == 2) m.events.push_back({ tick, 1, click == 1, player == 1 });
            }
        }
    }
    else return false;
    return true;
}

inline bool gdr2(std::string const& data, Macro& m) {
    Reader r { data };
    r.pos = 3;
    auto text = [&r] { return r.bytes(r.varint()); };
    r.varint();                         // format version
    bool extended = !text().empty();    // inputs carry extra data
    text(); text();                     // author, description
    r.bigFloat(); r.varint();           // duration, game version
    m.fps = r.bigDouble();
    r.varint(); r.varint(); r.varint(); // seed, coins, low detail
    bool platformer = r.varint() != 0;
    text(); r.varint();                 // bot
    r.varint(); text();                 // level
    r.bytes(r.varint());                // replay extension
    for (auto n = r.varint(); n > 0 && r.ok; n--) r.varint(); // deaths
    auto total = r.varint();
    auto firstPlayer = r.varint();
    uint64_t tick = 0;
    for (uint64_t n = 0; n < total && r.ok && r.pos < data.size(); n++) {
        auto packed = r.varint();
        tick += platformer ? packed >> 3 : packed >> 1;
        int button = platformer ? static_cast<int>((packed >> 1) & 3) : 1;
        m.events.push_back({ static_cast<int>(tick), button, (packed & 1) != 0, firstPlayer != 0 });
        if (extended) r.bytes(r.varint());
        if (firstPlayer > 0 && --firstPlayer == 0) tick = 0;
    }
    m.type = "gdr2";
    return r.ok;
}

// zBot: tick length, speed, then 6 bytes per input
inline bool zbot(std::string const& data, Macro& m) {
    if (data.size() < 14 || (data.size() - 8) % 6 != 0) return false;
    float delta, speed;
    std::memcpy(&delta, data.data(), 4);
    std::memcpy(&speed, data.data() + 4, 4);
    if (!(delta > 0 && speed > 0)) return false;
    m.fps = 1.0 / (static_cast<double>(delta) * speed);
    for (size_t at = 8; at < data.size(); at += 6) {
        int32_t tick;
        std::memcpy(&tick, data.data() + at, 4);
        m.events.push_back({ tick, 1, data[at + 4] == '1', data[at + 5] == '1' });
    }
    m.type = "zBot";
    return true;
}

// LolBot's own lines, or "fps" followed by "tick down player2" lines
inline bool textFile(std::string const& data, Macro& m) {
    std::istringstream all(data);
    std::string line;
    bool plain = false, first = true;
    while (std::getline(all, line)) {
        std::istringstream in(line);
        std::vector<double> v;
        for (double n; in >> n;) v.push_back(n);
        if (v.empty()) continue;
        if (first && v.size() == 1) { plain = true; m.fps = v[0]; }
        else if (plain && v.size() == 3) m.events.push_back({ static_cast<int>(v[0]), 1, v[1] != 0, v[2] == 0 });
        else if (!plain && v.size() == 7) {
            m.events.push_back({ static_cast<int>(v[0]), static_cast<int>(v[1]), v[2] != 0, v[3] != 0,
                static_cast<float>(v[4]), static_cast<float>(v[5]), v[6] });
        }
        else return false;
        first = false;
    }
    m.type = plain ? "plain text" : "LolBot";
    return true;
}

// Works out the format from the contents. An empty result means unsupported.
inline Macro read(std::string const& data, std::string const& extension) {
    Macro m;
    bool good = false;
    auto lead = data.empty() ? 0 : static_cast<uint8_t>(data[0]);
    if (data.rfind("GDR", 0) == 0) good = gdr2(data, m);
    else if (extension == ".zbf") good = zbot(data, m);
    else if ((lead >= 0x80 && lead < 0x90) || lead == 0xde || lead == 0xdf) {
        Reader r { data };
        auto root = r.msgpack();
        good = r.ok && fromTree(root, m);
    }
    else if (data.find_first_not_of(" \t\r\n") != std::string::npos && data[data.find_first_not_of(" \t\r\n")] == '{') {
        Reader r { data };
        auto root = r.json();
        good = r.ok && fromTree(root, m);
    }
    else good = textFile(data, m);

    if (!good || !(m.fps >= 1 && m.fps <= 100000)) return {};
    std::stable_sort(m.events.begin(), m.events.end(), [](Event const& a, Event const& b) { return a.tick < b.tick; });
    // Some bots flag every input as player 2 on one-player levels
    if (std::none_of(m.events.begin(), m.events.end(), [](Event const& e) { return e.p1; })) {
        for (auto& e : m.events) e.p1 = true;
    }
    return m;
}
}

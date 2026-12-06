#pragma once
#include <map>
#include <string>

namespace VoiceMuteModel {
inline std::string Key(std::string name) {
    for (char& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return name;
}
inline bool Valid(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    for (unsigned char c : name) if (c < 32 || c == 127) return false;
    return name.find_first_not_of(' ') != std::string::npos;
}
inline std::string Hex(const std::string& value) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : value) { out += digits[c >> 4]; out += digits[c & 15]; }
    return out;
}
inline std::string Unhex(const std::string& value) {
    if (value.empty() || value.size() > 256 || value.size() % 2) return {};
    auto digit = [](char c) { return c >= '0' && c <= '9' ? c-'0' : c >= 'a' && c <= 'f' ? c-'a'+10 : -1; };
    std::string out;
    for (size_t i = 0; i < value.size(); i += 2) {
        int a = digit(value[i]), b = digit(value[i+1]);
        if (a < 0 || b < 0) return {};
        out += static_cast<char>(a*16+b);
    }
    return Valid(out) ? out : std::string{};
}
struct Choice { std::string name; bool muted; };
// Explicit false is retained: a legacy launcher mute replay must not undo an unmute.
struct State {
    std::map<std::string, Choice> choices;
    bool showChat = true;
    bool Set(const std::string& name, bool muted) {
        if (!Valid(name)) return false;
        const auto key = Key(name);
        if (!choices.count(key) && choices.size() >= 512) return false;
        choices[key] = {name, muted};
        return true;
    }
    bool IsMuted(const std::string& name, bool legacy) const {
        const auto it = choices.find(Key(name));
        return it == choices.end() ? legacy : it->second.muted;
    }
};
}

#include "input_command.h"

#include <cmath>
#include <vector>

namespace {

struct KeyEntry {
    const char* name;
    KeyCode key;
};

// The command key is left out: with it, C and V reach the clipboard of the person at the Mac.
constexpr KeyEntry keys[] = {
    {"a", KeyCode::A},
    {"b", KeyCode::B},
    {"c", KeyCode::C},
    {"d", KeyCode::D},
    {"e", KeyCode::E},
    {"f", KeyCode::F},
    {"g", KeyCode::G},
    {"h", KeyCode::H},
    {"i", KeyCode::I},
    {"j", KeyCode::J},
    {"k", KeyCode::K},
    {"l", KeyCode::L},
    {"m", KeyCode::M},
    {"n", KeyCode::N},
    {"o", KeyCode::O},
    {"p", KeyCode::P},
    {"q", KeyCode::Q},
    {"r", KeyCode::R},
    {"s", KeyCode::S},
    {"t", KeyCode::T},
    {"u", KeyCode::U},
    {"v", KeyCode::V},
    {"w", KeyCode::W},
    {"x", KeyCode::X},
    {"y", KeyCode::Y},
    {"z", KeyCode::Z},
    {"0", KeyCode::NUM_0},
    {"1", KeyCode::NUM_1},
    {"2", KeyCode::NUM_2},
    {"3", KeyCode::NUM_3},
    {"4", KeyCode::NUM_4},
    {"5", KeyCode::NUM_5},
    {"6", KeyCode::NUM_6},
    {"7", KeyCode::NUM_7},
    {"8", KeyCode::NUM_8},
    {"9", KeyCode::NUM_9},
    {"f1", KeyCode::FN1},
    {"f2", KeyCode::FN2},
    {"f3", KeyCode::FN3},
    {"f4", KeyCode::FN4},
    {"f5", KeyCode::FN5},
    {"f6", KeyCode::FN6},
    {"f7", KeyCode::FN7},
    {"f8", KeyCode::FN8},
    {"f9", KeyCode::FN9},
    {"f10", KeyCode::FN10},
    {"f11", KeyCode::FN11},
    {"f12", KeyCode::FN12},
    {"left", KeyCode::LEFT},
    {"right", KeyCode::RIGHT},
    {"up", KeyCode::UP},
    {"down", KeyCode::DOWN},
    {"space", KeyCode::SPACE},
    {"enter", KeyCode::ENTER},
    {"escape", KeyCode::ESCAPE},
    {"tab", KeyCode::TAB},
    {"backspace", KeyCode::BACKSPACE},
    {"delete", KeyCode::DELETE},
    {"shift", KeyCode::LEFT_SHIFT},
    {"ctrl", KeyCode::LEFT_CTRL},
    {"alt", KeyCode::LEFT_ALT},
    {"comma", KeyCode::COMMA},
    {"period", KeyCode::PERIOD},
    {"slash", KeyCode::SLASH},
    {"backslash", KeyCode::BACKSLASH},
    {"semicolon", KeyCode::SEMICOLON},
    {"apostrophe", KeyCode::APOSTROPHE},
    {"minus", KeyCode::MINUS},
    {"equal", KeyCode::EQUAL},
    {"grave", KeyCode::GRAVE},
    {"left-bracket", KeyCode::LEFT_BRACKET},
    {"right-bracket", KeyCode::RIGHT_BRACKET},
};

constexpr const char* buttons[] = {"left", "right", "middle"};

bool isUtf8(std::string_view s) {
    size_t i = 0;
    while(i < s.size()) {
        auto lead = (unsigned char)s[i++];
        if(lead < 0x80)
            continue;
        int more = lead >= 0xC2 && lead <= 0xDF ? 1 : lead >= 0xE0 && lead <= 0xEF ? 2 : lead >= 0xF0 && lead <= 0xF4 ? 3 : 0;
        if(more == 0 || s.size() - i < (size_t)more)
            return false;
        auto second = (unsigned char)s[i];
        // Overlong forms, surrogates and code points past U+10FFFF differ from valid ones in the second byte.
        if((lead == 0xE0 && second < 0xA0) || (lead == 0xED && second > 0x9F) || (lead == 0xF0 && second < 0x90) || (lead == 0xF4 && second > 0x8F))
            return false;
        for(; more > 0; more--) {
            if(((unsigned char)s[i++] & 0xC0) != 0x80)
                return false;
        }
    }
    return true;
}

bool hasControl(std::string_view s) {
    for(unsigned char c : s) {
        if(c < 0x20 || c == 0x7F)
            return true;
    }
    return false;
}

// Plain decimals only: strtod would also take "nan", "inf", hexadecimal and exponents.
bool parseNumber(std::string_view s, double& out) {
    bool negative = !s.empty() && s[0] == '-';
    if(negative)
        s.remove_prefix(1);
    if(s.empty() || s.size() > 12 || s.front() == '.' || s.back() == '.')
        return false;
    double value = 0, scale = 0;
    for(char c : s) {
        if(c == '.' && scale == 0) {
            scale = 1;
        } else if(c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            scale *= 10;
        } else {
            return false;
        }
    }
    out = (negative ? -value : value) / (scale == 0 ? 1 : scale);
    return true;
}

}  // namespace

const char* InputCommand::keyName(KeyCode key) {
    for(auto&& entry : keys) {
        if(entry.key == key)
            return entry.name;
    }
    return nullptr;
}

const char* InputCommand::buttonName(int button) {
    return button >= 1 && button <= 3 ? buttons[button - 1] : nullptr;
}

const char* InputCommand::parse(std::string_view line, InputCommand& out) {
    out = InputCommand();
    if(line.empty())
        return "the line is empty";
    if(line.size() > maxLine)
        return "the line is longer than 1024 bytes";
    if(!isUtf8(line))
        return "the line is not UTF-8";
    if(hasControl(line))
        return "the line holds a control character";

    if(line.substr(0, 5) == "text ") {
        out.kind = Kind::Text;
        out.text = std::string(line.substr(5));
        return out.text.empty() ? "text needs characters" : nullptr;
    }

    std::vector<std::string_view> words;
    for(size_t start = 0;;) {
        auto end = line.find(' ', start);
        words.push_back(line.substr(start, end - start));
        if(end == std::string_view::npos)
            break;
        start = end + 1;
    }
    auto numbers = [&](size_t first) {
        return words.size() == first + 2 && parseNumber(words[first], out.x) && parseNumber(words[first + 1], out.y);
    };

    if(words[0] == "state") {
        out.kind = Kind::State;
        return words.size() == 1 ? nullptr : "state takes nothing after it";
    }
    if(words[0] == "text")
        return "text needs characters";
    if(words[0] == "move") {
        out.kind = Kind::Move;
        out.hasPoint = true;
        return numbers(1) ? nullptr : "move needs two numbers";
    }
    if(words[0] == "turn") {
        out.kind = Kind::Turn;
        if(!numbers(1))
            return "turn needs two numbers";
        return std::abs(out.x) <= maxTurn && std::abs(out.y) <= maxTurn ? nullptr : "turn values run from -200 to 200";
    }
    if(words[0] == "scroll") {
        out.kind = Kind::Scroll;
        if(!numbers(1))
            return "scroll needs two numbers";
        return std::abs(out.x) <= maxScroll && std::abs(out.y) <= maxScroll ? nullptr : "scroll values run from -1 to 1";
    }
    if(words[0] != "key" && words[0] != "button")
        return "unknown command";

    bool isKey = words[0] == "key";
    if(words.size() < 3 || (words[1] != "down" && words[1] != "up"))
        return isKey ? "key needs down or up and a name" : "button needs down or up and a name";
    out.down = words[1] == "down";
    if(isKey) {
        out.kind = Kind::Key;
        if(words.size() != 3)
            return "key takes one name";
        for(auto&& entry : keys) {
            if(words[2] == entry.name) {
                out.key = entry.key;
                return nullptr;
            }
        }
        return "unknown key name";
    }
    out.kind = Kind::Button;
    for(int i = 1; i <= 3; i++) {
        if(words[2] == buttonName(i))
            out.button = i;
    }
    if(out.button == 0)
        return "unknown button name";
    if(words.size() == 3)
        return nullptr;
    out.hasPoint = true;
    return numbers(3) ? nullptr : "button takes two numbers after the name, or none";
}

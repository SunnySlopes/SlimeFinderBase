/*
 * SlimeFinderBase — threshold.json 读取与档位解析实现
 *
 * 自带一个极小的 JSON 解析器：只需要对象、字符串、整数，其余类型的值
 * 会被跳过。不引入第三方依赖，保证 exe 可以静态链接直接分发。
 */

#include "threshold.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace sfb {
namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isHex(char c) {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

class Parser {
public:
    Parser(std::string text, std::string path)
        : m_text(std::move(text)), m_path(std::move(path)) {}

    bool parse(std::vector<AreaThresholdEntry>& out, std::string& error) {
        if (!parseRoot(out)) {
            error = formatError(m_error.empty() ? "invalid JSON" : m_error);
            return false;
        }
        return true;
    }

private:
    std::string m_text;
    std::string m_path;
    std::size_t m_pos = 0;
    std::string m_error;

    std::string formatError(const std::string& message) const {
        std::size_t line = 1;
        for (std::size_t i = 0; i < m_pos && i < m_text.size(); ++i) {
            if (m_text[i] == '\n') ++line;
        }
        return m_path + ":" + std::to_string(line) + ": " + message;
    }

    char peek() const { return m_pos < m_text.size() ? m_text[m_pos] : '\0'; }

    void skipWs() {
        while (m_pos < m_text.size()) {
            const char c = m_text[m_pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++m_pos;
            } else {
                break;
            }
        }
    }

    bool consume(char expected) {
        if (peek() != expected) return false;
        ++m_pos;
        return true;
    }

    bool consumeLiteral(const char* literal) {
        const std::size_t len = std::strlen(literal);
        if (m_text.compare(m_pos, len, literal) != 0) return false;
        m_pos += len;
        return true;
    }

    bool fail(const std::string& message) {
        if (m_error.empty()) m_error = message;
        return false;
    }

    bool parseRoot(std::vector<AreaThresholdEntry>& out) {
        skipWs();
        if (!consume('{')) return fail("expected a JSON object");
        skipWs();
        if (consume('}')) return fail("no area thresholds found");

        for (;;) {
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (!consume(':')) return fail("expected ':' after threshold key");
            skipWs();

            bool hasDefault = false;
            int64_t value = 0;
            const char c = peek();
            if (c == '{') {
                if (!parseAreaObject(value, hasDefault)) return false;
            } else if (c == '-' || isDigit(c)) {
                if (!parseInteger(value)) return false;
                hasDefault = true;
            } else {
                if (!skipValue(0)) return false;
            }

            if (hasDefault) {
                int64_t area = 0;
                if (!parseKey(key, area)) {
                    return fail("threshold key \"" + key +
                                "\" is not a non-negative integer area");
                }
                if (value < 1 || value > 192) {
                    return fail("threshold \"" + key +
                                "\" must be between 1 and 192 chunks");
                }
                AreaThresholdEntry entry;
                entry.area = area;
                entry.chunks = static_cast<int32_t>(value);
                out.push_back(entry);
            }

            skipWs();
            if (consume('}')) break;
            if (!consume(',')) return fail("expected ',' or '}' in threshold object");
            skipWs();
        }

        skipWs();
        if (m_pos != m_text.size()) {
            return fail("unexpected trailing characters after the JSON object");
        }
        return true;
    }

    /* { "default": 35, "note": "..." } */
    bool parseAreaObject(int64_t& value, bool& hasDefault) {
        if (!consume('{')) return fail("expected '{'");
        skipWs();
        if (consume('}')) return true;

        for (;;) {
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (!consume(':')) return fail("expected ':' after field name");
            skipWs();
            if (key == "default") {
                if (!parseInteger(value)) return false;
                hasDefault = true;
            } else {
                if (!skipValue(1)) return false;
            }
            skipWs();
            if (consume('}')) return true;
            if (!consume(',')) return fail("expected ',' or '}' in threshold entry");
            skipWs();
        }
    }

    bool parseKey(const std::string& text, int64_t& value) {
        if (text.empty()) return false;
        errno = 0;
        char* end = nullptr;
        const long long parsed = std::strtoll(text.c_str(), &end, 10);
        if (errno != 0 || end == text.c_str() || *end != '\0' || parsed < 0) {
            return false;
        }
        value = static_cast<int64_t>(parsed);
        return true;
    }

    bool parseInteger(int64_t& value) {
        const std::size_t start = m_pos;
        if (peek() == '-') ++m_pos;
        if (!isDigit(peek())) {
            m_pos = start;
            return fail("expected an integer");
        }
        while (isDigit(peek())) ++m_pos;
        const std::string token = m_text.substr(start, m_pos - start);

        errno = 0;
        char* end = nullptr;
        const long long parsed = std::strtoll(token.c_str(), &end, 10);
        if (errno != 0 || end == token.c_str() || *end != '\0') {
            m_pos = start;
            return fail("integer out of range: " + token);
        }
        value = static_cast<int64_t>(parsed);
        return true;
    }

    bool parseString(std::string& out) {
        if (!consume('"')) return fail("expected a string");
        out.clear();
        for (;;) {
            if (m_pos >= m_text.size()) return fail("unterminated string");
            const char c = m_text[m_pos++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) {
                return fail("control character in string");
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (m_pos >= m_text.size()) return fail("unterminated escape");
            const char esc = m_text[m_pos++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u':
                    for (int i = 0; i < 4; ++i) {
                        if (m_pos >= m_text.size() || !isHex(m_text[m_pos])) {
                            return fail("invalid \\u escape");
                        }
                        ++m_pos;
                    }
                    /* 档位键都是数字，\\u 只会出现在被忽略的字段里。 */
                    out.push_back('?');
                    break;
                default:
                    return fail("invalid escape in string");
            }
        }
    }

    bool skipValue(int depth) {
        if (depth > 64) return fail("JSON nesting is too deep");
        skipWs();
        const char c = peek();
        if (c == '{' || c == '[') {
            const bool object = (c == '{');
            ++m_pos;
            skipWs();
            if (object ? consume('}') : consume(']')) return true;
            for (;;) {
                if (object) {
                    std::string key;
                    if (!parseString(key)) return false;
                    skipWs();
                    if (!consume(':')) return fail("expected ':' in object");
                    skipWs();
                }
                if (!skipValue(depth + 1)) return false;
                skipWs();
                if (object ? consume('}') : consume(']')) return true;
                if (!consume(',')) return fail("expected ',' or closing bracket");
                skipWs();
            }
        }
        if (c == '"') {
            std::string ignored;
            return parseString(ignored);
        }
        if (c == '-' || isDigit(c)) {
            ++m_pos;
            while (m_pos < m_text.size()) {
                const char n = m_text[m_pos];
                if (isDigit(n) || n == '.' || n == 'e' || n == 'E' || n == '+' ||
                    n == '-') {
                    ++m_pos;
                } else {
                    break;
                }
            }
            return true;
        }
        if (consumeLiteral("true") || consumeLiteral("false") ||
            consumeLiteral("null")) {
            return true;
        }
        return fail("unexpected character in JSON");
    }
};

} /* namespace */

bool ThresholdTable::loadFromFile(const std::string& path, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open " + path;
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (!in.good() && !in.eof()) {
        error = "cannot read " + path;
        return false;
    }
    std::string text = buffer.str();
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3); /* UTF-8 BOM */
    }
    if (text.size() > (8u << 20)) {
        error = path + ": file is too large";
        return false;
    }

    std::vector<AreaThresholdEntry> entries;
    Parser parser(std::move(text), path);
    std::string parseError;
    if (!parser.parse(entries, parseError)) {
        error = parseError;
        return false;
    }

    std::sort(entries.begin(), entries.end(),
              [](const AreaThresholdEntry& a, const AreaThresholdEntry& b) {
                  return a.area < b.area;
              });
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i].area == entries[i - 1].area) {
            error = path + ": duplicate threshold area " +
                    std::to_string(entries[i].area);
            return false;
        }
    }

    m_entries.swap(entries);
    return true;
}

int64_t ThresholdTable::minArea() const {
    return m_entries.empty() ? 0 : m_entries.front().area;
}

int64_t ThresholdTable::maxArea() const {
    return m_entries.empty() ? 0 : m_entries.back().area;
}

bool ThresholdTable::resolve(int64_t minArea, int32_t& chunks) const {
    if (m_entries.empty()) return false;
    if (minArea < m_entries.front().area || minArea > m_entries.back().area) {
        return false;
    }

    const auto it = std::lower_bound(
        m_entries.begin(), m_entries.end(), minArea,
        [](const AreaThresholdEntry& entry, int64_t value) {
            return entry.area < value;
        });

    if (it == m_entries.begin()) {
        chunks = it->chunks;
        return true;
    }
    if (it == m_entries.end()) {
        chunks = m_entries.back().chunks;
        return true;
    }

    const auto lower = it - 1;
    const int64_t distLower = minArea - lower->area;
    const int64_t distUpper = it->area - minArea;
    /* 正好在中点时取较低档，与参考实现 9000..9125 → 9000 一致。 */
    chunks = (distUpper < distLower) ? it->chunks : lower->chunks;
    return true;
}

std::string findThresholdConfig(const std::string& explicitPath,
                                const std::string& exePath,
                                std::string& error) {
    namespace fs = std::filesystem;
    error.clear();

    if (!explicitPath.empty()) {
        std::error_code ec;
        const fs::path path = fs::absolute(fs::u8path(explicitPath), ec);
        if (ec || !fs::is_regular_file(path, ec)) {
            error = "--config file not found: " + explicitPath;
            return {};
        }
        return path.string();
    }

    std::vector<fs::path> candidates;
    if (!exePath.empty()) {
        std::error_code ec;
        const fs::path exe = fs::absolute(fs::u8path(exePath), ec);
        if (!ec) candidates.push_back(exe.parent_path() / "threshold.json");
    }
    std::error_code ec;
    candidates.push_back(fs::current_path(ec) / "threshold.json");

    for (const fs::path& candidate : candidates) {
        std::error_code check;
        if (fs::is_regular_file(candidate, check)) return candidate.string();
    }

    error = "threshold.json not found next to the executable or in the current directory";
    return {};
}

} /* namespace sfb */

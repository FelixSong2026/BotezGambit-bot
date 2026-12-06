#pragma once

#include <charconv>
#include <cctype>
#include <optional>
#include <string>
#include <utility>

namespace json {

struct Value {
    char kind;
    std::string raw;
    std::string text;
};

inline void append_utf8(std::string& output, unsigned int codepoint) {
    if (codepoint <= 0x7f) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else if (codepoint <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    } else {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
    }
}

inline std::optional<std::pair<std::string, std::size_t>> parse_string(
    const std::string& source, std::size_t start) {
    if (start >= source.size() || source[start] != '"') {
        return std::nullopt;
    }
    std::string value;
    for (std::size_t i = start + 1; i < source.size(); ++i) {
        const char current = source[i];
        if (current == '"') {
            return std::make_pair(std::move(value), i + 1);
        }
        if (current != '\\') {
            value.push_back(current);
            continue;
        }
        if (++i >= source.size()) {
            return std::nullopt;
        }
        switch (source[i]) {
            case '"':
            case '\\':
            case '/':
                value.push_back(source[i]);
                break;
            case 'b':
                value.push_back('\b');
                break;
            case 'f':
                value.push_back('\f');
                break;
            case 'n':
                value.push_back('\n');
                break;
            case 'r':
                value.push_back('\r');
                break;
            case 't':
                value.push_back('\t');
                break;
            case 'u': {
                if (i + 4 >= source.size()) {
                    return std::nullopt;
                }
                unsigned int codepoint = 0;
                for (int digit = 0; digit < 4; ++digit) {
                    const char hex = source[++i];
                    codepoint <<= 4;
                    if (hex >= '0' && hex <= '9') {
                        codepoint += static_cast<unsigned int>(hex - '0');
                    } else if (hex >= 'a' && hex <= 'f') {
                        codepoint += static_cast<unsigned int>(hex - 'a' + 10);
                    } else if (hex >= 'A' && hex <= 'F') {
                        codepoint += static_cast<unsigned int>(hex - 'A' + 10);
                    } else {
                        return std::nullopt;
                    }
                }
                if (codepoint >= 0xd800 && codepoint <= 0xdbff) {
                    if (i + 6 >= source.size() || source[i + 1] != '\\' ||
                        source[i + 2] != 'u') {
                        return std::nullopt;
                    }
                    i += 2;
                    unsigned int low = 0;
                    for (int digit = 0; digit < 4; ++digit) {
                        const char hex = source[++i];
                        low <<= 4;
                        if (hex >= '0' && hex <= '9') {
                            low += static_cast<unsigned int>(hex - '0');
                        } else if (hex >= 'a' && hex <= 'f') {
                            low += static_cast<unsigned int>(hex - 'a' + 10);
                        } else if (hex >= 'A' && hex <= 'F') {
                            low += static_cast<unsigned int>(hex - 'A' + 10);
                        } else {
                            return std::nullopt;
                        }
                    }
                    if (low < 0xdc00 || low > 0xdfff) {
                        return std::nullopt;
                    }
                    codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (low - 0xdc00);
                } else if (codepoint >= 0xdc00 && codepoint <= 0xdfff) {
                    return std::nullopt;
                }
                append_utf8(value, codepoint);
                break;
            }
            default:
                return std::nullopt;
        }
    }
    return std::nullopt;
}

inline std::size_t skip_whitespace(const std::string& source, std::size_t position) {
    while (position < source.size() &&
           std::isspace(static_cast<unsigned char>(source[position]))) {
        ++position;
    }
    return position;
}

inline std::optional<std::pair<Value, std::size_t>> parse_value(
    const std::string& source, std::size_t start) {
    start = skip_whitespace(source, start);
    if (start >= source.size()) {
        return std::nullopt;
    }
    const char first = source[start];
    if (first == '"') {
        const auto string = parse_string(source, start);
        if (!string) {
            return std::nullopt;
        }
        return std::make_pair(Value{'s', source.substr(start, string->second - start),
                                    string->first},
                              string->second);
    }
    if (first == '{' || first == '[') {
        std::string closers;
        for (std::size_t i = start; i < source.size();) {
            if (source[i] == '"') {
                const auto string = parse_string(source, i);
                if (!string) {
                    return std::nullopt;
                }
                i = string->second;
                continue;
            }
            if (source[i] == '{' || source[i] == '[') {
                closers.push_back(source[i] == '{' ? '}' : ']');
            } else if (source[i] == '}' || source[i] == ']') {
                if (closers.empty() || closers.back() != source[i]) {
                    return std::nullopt;
                }
                closers.pop_back();
                if (closers.empty()) {
                    const auto end = i + 1;
                    return std::make_pair(Value{first, source.substr(start, end - start), {}},
                                          end);
                }
            }
            ++i;
        }
        return std::nullopt;
    }

    std::size_t end = start;
    while (end < source.size() && source[end] != ',' && source[end] != '}' &&
           source[end] != ']' &&
           !std::isspace(static_cast<unsigned char>(source[end]))) {
        ++end;
    }
    if (end == start) {
        return std::nullopt;
    }
    return std::make_pair(Value{'p', source.substr(start, end - start), {}}, end);
}

inline std::optional<Value> field(const std::string& object, const std::string& name) {
    std::size_t position = skip_whitespace(object, 0);
    if (position >= object.size() || object[position] != '{') {
        return std::nullopt;
    }
    ++position;
    while ((position = skip_whitespace(object, position)) < object.size() &&
           object[position] != '}') {
        const auto key = parse_string(object, position);
        if (!key) {
            return std::nullopt;
        }
        position = skip_whitespace(object, key->second);
        if (position >= object.size() || object[position] != ':') {
            return std::nullopt;
        }
        const auto value = parse_value(object, position + 1);
        if (!value) {
            return std::nullopt;
        }
        if (key->first == name) {
            return value->first;
        }
        position = skip_whitespace(object, value->second);
        if (position < object.size() && object[position] == ',') {
            ++position;
        } else if (position < object.size() && object[position] != '}') {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

inline std::optional<std::string> string_field(const std::string& object,
                                               const std::string& name) {
    const auto value = field(object, name);
    if (!value || value->kind != 's') {
        return std::nullopt;
    }
    return value->text;
}

inline std::optional<std::string> object_field(const std::string& object,
                                               const std::string& name) {
    const auto value = field(object, name);
    if (!value || value->kind != '{') {
        return std::nullopt;
    }
    return value->raw;
}

inline std::optional<long long> integer_field(const std::string& object,
                                              const std::string& name) {
    const auto value = field(object, name);
    if (!value || value->kind != 'p') {
        return std::nullopt;
    }
    long long number = 0;
    const auto result =
        std::from_chars(value->raw.data(), value->raw.data() + value->raw.size(), number);
    if (result.ec != std::errc{} || result.ptr != value->raw.data() + value->raw.size()) {
        return std::nullopt;
    }
    return number;
}

}  // namespace json

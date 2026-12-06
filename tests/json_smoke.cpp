#include "../src/json.hpp"

int main() {
    const std::string event =
        R"json({"type":"challenge","challenge":{"id":"abc","status":"created","variant":{"key":"standard"}},"clock":{"wtime":1234,"btime":5678}})json";
    if (json::string_field(event, "type") != "challenge") {
        return 1;
    }
    const auto challenge = json::object_field(event, "challenge");
    if (!challenge || json::string_field(*challenge, "id") != "abc") {
        return 1;
    }
    const auto variant = json::object_field(*challenge, "variant");
    if (!variant || json::string_field(*variant, "key") != "standard") {
        return 1;
    }
    const auto clock = json::object_field(event, "clock");
    if (!clock || json::integer_field(*clock, "wtime") != 1234) {
        return 1;
    }

    const std::string escaped = R"({"id":"bot\u002duser","name":"a\"b"})";
    if (json::string_field(escaped, "id") != "bot-user" ||
        json::string_field(escaped, "name") != "a\"b") {
        return 1;
    }
    return 0;
}

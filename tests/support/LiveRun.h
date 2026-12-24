#pragma once
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

// Очищений еталон живого прогону (tests/data/<протокол>/live-<дата>/run.jsonl): те, що термінал справді відповів.
// Формат - tests/data/ecr_privat/README.md. Повідомлення беруть за іменем - крок сценарію, метод і роль, - а не за
// порядковим номером: новий прогін не сміє зсунути тест.
class LiveRun {
public:
    using Json = nlohmann::ordered_json;
    struct Step {
        std::string name;            // "C3", друге виконання - "Cancel#2"
        std::vector<Json> events;    // connect / close / tx / rx у порядку запису
    };

    /// Котра з однакових відповідей: перша; перша після грошової команди цього кроку; перша з таким errorCode.
    static constexpr const char* kFirst = "*";
    static constexpr const char* kAfter = "після команди";

    bool Load(const std::string& dir) {
        std::ifstream in(std::filesystem::u8path(dir) / "run.jsonl", std::ios::binary);
        for (std::string line; std::getline(in, line);) {
            Json e = Json::parse(line, nullptr, false);
            if (e.is_discarded() || !e.contains("ev")) return false;
            if (e["ev"] == "meta") continue;
            const std::string name = e["step"];
            if (steps_.empty() || steps_.back().name != name) steps_.push_back({ name, {} });
            steps_.back().events.push_back(std::move(e));
        }
        return !steps_.empty();
    }
    const std::vector<Step>& Steps() const { return steps_; }
    const Step* Find(const std::string& name) const {
        for (const Step& s : steps_)
            if (s.name == name) return &s;
        return nullptr;
    }

    /// Перший запит каси з цим методом; null - немає.
    Json Sent(const std::string& step, const std::string& method) const { return Pick(step, "tx", method, kFirst); }
    /// Відповідь термінала; null - немає.
    Json Got(const std::string& step, const std::string& method, const std::string& which) const { return Pick(step, "rx", method, which); }

    static bool IsMark(const Json& v) { return v.is_object() && v.contains("~"); }

    /// Повідомлення, яким його міг надіслати термінал: сховане значення замінено заглушкою того самого типу й довжини.
    static Json Plain(const Json& v) {
        if (IsMark(v)) {
            const std::string type = v["~"];
            const size_t length = v.value("len", 1);
            if (type == "receipt") return v.contains("text") ? v["text"] : Json(std::string(length, 'x'));
            if (type == "json") return Plain(v["json"]).dump();
            if (type == "int") return 1;
            if (type == "bool") return true;
            return std::string(length, v.value("blank", false) ? ' ' : 'x');
        }
        if (!v.is_structured()) return v;
        Json out = v.is_array() ? Json::array() : Json::object();
        for (const auto& item : v.items())
            if (v.is_array()) out.push_back(Plain(item.value())); else out[item.key()] = Plain(item.value());
        return out;
    }

private:
    Json Pick(const std::string& name, const char* ev, const std::string& method, const std::string& which) const {
        const Step* step = Find(name);
        if (!step) return {};
        bool sent = false, answered = false;
        for (const Json& e : step->events) {
            if (!e.contains("json")) continue;
            const Json& j = e["json"];
            const std::string own = j.value("method", "");
            const bool money = own == "Purchase" || own == "Void" || own == "Refund" || own == "Echo";
            if (e["ev"] == ev && own == method
                && (which == kFirst || (which == kAfter ? answered : j.value("errorCode", "") == which))) return Plain(j);
            if (money && e["ev"] == "tx") sent = true;
            if (money && e["ev"] == "rx" && sent) answered = true;
        }
        return {};
    }

    std::vector<Step> steps_;
};

// What an ONNX file says its model's classes are. Reads the file's own protobuf
// fields, without ONNX Runtime and without loading the weights.
//
// Ultralytics writes the names as metadata "names", RF-DETR as "rfdetr_inference".
// D-FINE and YOLOX exports have none, but the width of a YOLOX output tells how
// many classes there are.

#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <istream>
#include <map>
#include <string>
#include <vector>

namespace zm::redact {

struct ModelClasses {
    std::vector<std::string> names;              // in the order detect_onnx numbers them, lower case; empty when the file has none
    std::vector<std::vector<int64_t>> outputs;   // the shape of each output, -1 where it isn't fixed
};

namespace detail {

class Wire {
public:
    explicit Wire(std::istream& in) : in_(in) {}
    uint64_t varint() {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const int c = in_.get();
            if (c < 0) return in_.setstate(std::ios::failbit), 0;
            v |= static_cast<uint64_t>(c & 127) << shift;
            if (c < 128) return v;
        }
        in_.setstate(std::ios::failbit);
        return 0;
    }
    // Calls `field(number, length)` for each field with a length, up to `end`. It
    // may read the field. A number is passed on as (number, -1) and `value`.
    template <class F> void message(int64_t end, const F& field) {
        while (in_ && at() < end) {
            const uint64_t key = varint();
            const int number = static_cast<int>(key >> 3);
            switch (key & 7) {
                case 0: value = varint(); if (in_) field(number, int64_t{-1}); break;
                case 1: in_.seekg(8, std::ios::cur); break;
                case 5: in_.seekg(4, std::ios::cur); break;
                case 2: {
                    const auto length = static_cast<int64_t>(varint());
                    if (!in_ || length < 0 || length > end - at()) return in_.setstate(std::ios::failbit);
                    const int64_t next = at() + length;
                    field(number, length);
                    if (in_) in_.seekg(next);
                    break;
                }
                default: in_.setstate(std::ios::failbit);
            }
        }
    }
    std::string text(int64_t length) {
        std::string s(static_cast<size_t>(std::min<int64_t>(length, 1 << 20)), '\0');
        in_.read(s.data(), static_cast<std::streamsize>(s.size()));
        return s;
    }
    int64_t at() { return static_cast<int64_t>(in_.tellg()); }
    uint64_t value = 0;

private:
    std::istream& in_;
};

// {0: 'person', 1: "driver's seat"}, as Python prints it.
inline std::map<int, std::string> python_names(const std::string& s) {
    std::map<int, std::string> names;
    for (size_t i = 0; i < s.size();) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) { ++i; continue; }
        int id = 0;
        for (; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && id < 1000000; ++i) id = id * 10 + (s[i] - '0');
        while (i < s.size() && (s[i] == ' ' || s[i] == ':')) ++i;
        if (i >= s.size() || (s[i] != '\'' && s[i] != '"')) return {};
        const char quote = s[i++];
        std::string name;
        for (; i < s.size() && s[i] != quote; ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            name += s[i];
        }
        ++i;
        names[id] = name;
    }
    return names;
}

}  // namespace detail

inline ModelClasses model_classes(std::istream& in) {
    ModelClasses found;
    in.seekg(0, std::ios::end);
    const auto size = static_cast<int64_t>(in.tellg());
    in.seekg(0);
    detail::Wire wire(in);
    std::map<int, std::string> names;
    const auto shape_of = [&](int64_t length) {
        std::vector<int64_t> shape;
        // ValueInfoProto.type -> TypeProto.tensor_type -> .shape -> .dim -> .dim_value
        wire.message(wire.at() + length, [&](int a, int64_t la) {
            if (a == 2 && la >= 0) wire.message(wire.at() + la, [&](int b, int64_t lb) {
                if (b == 1 && lb >= 0) wire.message(wire.at() + lb, [&](int c, int64_t lc) {
                    if (c == 2 && lc >= 0) wire.message(wire.at() + lc, [&](int d, int64_t ld) {
                        if (d != 1 || ld < 0) return;
                        shape.push_back(-1);
                        wire.message(wire.at() + ld, [&](int e, int64_t le) {
                            if (e == 1 && le < 0) shape.back() = static_cast<int64_t>(wire.value);
                        });
                    });
                });
            });
        });
        return shape;
    };
    wire.message(size, [&](int field, int64_t length) {
        if (length < 0) return;
        if (field == 7) {   // graph
            wire.message(wire.at() + length, [&](int f, int64_t l) {
                if (f == 12 && l >= 0) found.outputs.push_back(shape_of(l));
            });
        } else if (field == 14) {   // metadata_props
            std::string key, value;
            wire.message(wire.at() + length, [&](int f, int64_t l) {
                if (l < 0) return;
                if (f == 1) key = wire.text(l);
                if (f == 2) value = wire.text(l);
            });
            if (key == "names") names = detail::python_names(value);
            if (key == "rfdetr_inference") {
                const auto j = nlohmann::json::parse(value, nullptr, false);
                if (j.is_object() && j.contains("class_id_to_name") && j["class_id_to_name"].is_object())
                    for (const auto& [id, name] : j["class_id_to_name"].items())
                        if (name.is_string()) names[std::atoi(id.c_str())] = name.get<std::string>();
            }
        }
    });
    in.clear();
    for (auto& [id, name] : names) {
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        found.names.push_back(name);
    }
    return found;
}

}  // namespace zm::redact

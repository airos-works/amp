// Binary property lists ("bplist00"), as AirPlay 2 sends its SETUP requests and answers in
// them: dictionaries, arrays, strings, integers, reals, booleans and data. Portable C++.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace amp {
namespace plist {

struct Value {
    enum Type { kNone, kBool, kInt, kReal, kString, kData, kArray, kDict };
    Type type = kNone;
    bool boolean = false;
    int64_t integer = 0;
    double real = 0;
    std::string bytes;                                    // a string (UTF-8) or data
    std::vector<Value> items;                             // an array
    std::vector<std::pair<std::string, Value>> entries;   // a dictionary, in order

    static Value Bool(bool value);
    static Value Int(int64_t value);
    static Value Real(double value);
    static Value String(const std::string& value);
    static Value Data(const std::string& value);
    static Value Data(const uint8_t* data, size_t size);
    static Value Array();
    static Value Dict();

    // Building
    Value& Add(const Value& item) { items.push_back(item); return *this; }
    Value& Set(const std::string& key, const Value& value);
    // Reading: null when absent
    const Value* Get(const std::string& key) const;
    int64_t IntAt(const std::string& key, int64_t fallback = 0) const;
};

std::string Write(const Value& root);
// False when `data` is not a binary property list Amp can read.
bool Read(const std::string& data, Value& root);

} // namespace plist
} // namespace amp

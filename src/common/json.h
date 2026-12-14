#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdint>

namespace Json {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value {
    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0;
    std::string strVal;
    std::vector<Value> arrVal;
    std::map<std::string, Value> objVal;

    const Value& operator[](const char* key) const;
    const Value& operator[](const std::string& key) const;
    const Value& operator[](size_t idx) const;
    bool has(const std::string& key) const;

    const std::string& str() const { return strVal; }
    int64_t integer() const {
        // JSON can encode 1e999 (inf); out-of-range float-to-int is UB.
        if (!(numVal >= -9223372036854775808.0 && numVal < 9223372036854775808.0)) return 0;
        return (int64_t)numVal;
    }
    double number() const { return numVal; }
    bool boolean() const { return boolVal; }
    size_t size() const;
    bool isNull() const { return type == Type::Null; }
};

Value Parse(const std::string& json);
std::string Stringify(const Value& val);

// Structural equality, independent of object key order.
bool DeepEqual(const Value& a, const Value& b);

// builders
Value String(const std::string& s);
Value Number(double n);
Value Array();
Value Object();

} // namespace Json

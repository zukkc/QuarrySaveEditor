// ============================================================================
//  minijson.h - tiny recursive-descent JSON reader.
//
//  Only what The Quarry's save header needs: objects, arrays, strings, numbers,
//  bools, null. No writer, no allocator tricks, no exceptions in the hot path.
//  Values are stored by value in a variant-ish node; saves are ~1-2 KB of JSON
//  so the copying is irrelevant.
// ============================================================================
#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <cstdlib>

namespace mj {

enum class Type { Null, Bool, Num, Str, Arr, Obj };

struct Value {
    Type                          type = Type::Null;
    bool                          b    = false;
    double                        num  = 0.0;
    std::string                   str;
    std::vector<Value>            arr;
    std::map<std::string, Value>  obj;

    bool isNull() const { return type == Type::Null; }

    // --- typed accessors with defaults; never throw ---------------------
    const Value* find(const char* k) const {
        if (type != Type::Obj) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string getStr(const char* k, const char* dflt = "") const {
        const Value* v = find(k);
        return (v && v->type == Type::Str) ? v->str : std::string(dflt);
    }
    long long getInt(const char* k, long long dflt = 0) const {
        const Value* v = find(k);
        return (v && v->type == Type::Num) ? (long long)v->num : dflt;
    }
    bool getBool(const char* k, bool dflt = false) const {
        const Value* v = find(k);
        return (v && v->type == Type::Bool) ? v->b : dflt;
    }
    // array of strings -> flat vector; non-string elements skipped
    std::vector<std::string> getStrArray(const char* k) const {
        std::vector<std::string> out;
        const Value* v = find(k);
        if (v && v->type == Type::Arr)
            for (const Value& e : v->arr)
                if (e.type == Type::Str) out.push_back(e.str);
        return out;
    }
};

class Parser {
public:
    // Returns false on malformed input; 'out' is then undefined.
    static bool Parse(const char* data, size_t len, Value& out) {
        Parser p(data, len);
        p.ws();
        if (!p.value(out)) return false;
        p.ws();
        return true;   // trailing garbage tolerated (saves have a NUL)
    }

private:
    const char* d; size_t n, i;
    Parser(const char* data, size_t len) : d(data), n(len), i(0) {}

    bool eof() const { return i >= n; }
    char cur() const { return i < n ? d[i] : '\0'; }
    void ws() { while (i < n && (d[i]==' '||d[i]=='\t'||d[i]=='\r'||d[i]=='\n')) ++i; }

    bool lit(const char* s, size_t l) {
        if (i + l > n) return false;
        for (size_t k = 0; k < l; ++k) if (d[i+k] != s[k]) return false;
        i += l; return true;
    }

    bool value(Value& v) {
        ws();
        if (eof()) return false;
        switch (cur()) {
        case '{': return object(v);
        case '[': return array(v);
        case '"': v.type = Type::Str;  return string(v.str);
        case 't': if (!lit("true",4))  return false; v.type=Type::Bool; v.b=true;  return true;
        case 'f': if (!lit("false",5)) return false; v.type=Type::Bool; v.b=false; return true;
        case 'n': if (!lit("null",4))  return false; v.type=Type::Null;            return true;
        default:  return number(v);
        }
    }

    bool object(Value& v) {
        v.type = Type::Obj;
        ++i;                       // '{'
        ws();
        if (cur() == '}') { ++i; return true; }
        for (;;) {
            ws();
            if (cur() != '"') return false;
            std::string key;
            if (!string(key)) return false;
            ws();
            if (cur() != ':') return false;
            ++i;
            Value child;
            if (!value(child)) return false;
            v.obj[key] = std::move(child);
            ws();
            if (cur() == ',') { ++i; continue; }
            if (cur() == '}') { ++i; return true; }
            return false;
        }
    }

    bool array(Value& v) {
        v.type = Type::Arr;
        ++i;                       // '['
        ws();
        if (cur() == ']') { ++i; return true; }
        for (;;) {
            Value child;
            if (!value(child)) return false;
            v.arr.push_back(std::move(child));
            ws();
            if (cur() == ',') { ++i; continue; }
            if (cur() == ']') { ++i; return true; }
            return false;
        }
    }

    // UTF-8 output; \uXXXX decoded, surrogate pairs joined.
    bool string(std::string& out) {
        out.clear();
        if (cur() != '"') return false;
        ++i;
        while (!eof()) {
            char c = d[i++];
            if (c == '"') return true;
            if (c != '\\') { out.push_back(c); continue; }
            if (eof()) return false;
            char e = d[i++];
            switch (e) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                unsigned cp;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n && d[i]=='\\' && d[i+1]=='u') {
                    i += 2;
                    unsigned lo;
                    if (!hex4(lo)) return false;
                    if (lo >= 0xDC00 && lo <= 0xDFFF)
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    else { utf8(out, cp); cp = lo; }
                }
                utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }

    bool hex4(unsigned& cp) {
        if (i + 4 > n) return false;
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            char c = d[i++]; cp <<= 4;
            if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    static void utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o.push_back((char)cp);
        else if (cp < 0x800) {
            o.push_back((char)(0xC0 | (cp >> 6)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            o.push_back((char)(0xE0 | (cp >> 12)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            o.push_back((char)(0xF0 | (cp >> 18)));
            o.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            o.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            o.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    bool number(Value& v) {
        size_t st = i;
        if (cur() == '-' || cur() == '+') ++i;
        bool any = false;
        while (!eof() && ((cur() >= '0' && cur() <= '9') || cur()=='.' ||
                          cur()=='e' || cur()=='E' || cur()=='-' || cur()=='+')) { ++i; any = true; }
        if (!any) return false;
        v.type = Type::Num;
        v.num  = strtod(std::string(d + st, i - st).c_str(), nullptr);
        return true;
    }
};

} // namespace mj

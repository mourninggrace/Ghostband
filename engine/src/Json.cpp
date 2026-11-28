#include "ghostband/Json.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace gb {

const Json& Json::nullValue()
{
    static const Json n;
    return n;
}

bool Json::asBool (bool def) const
{
    if (type_ == Type::Bool)   return bool_;
    if (type_ == Type::Number) return num_ != 0.0;
    return def;
}

double Json::asNumber (double def) const
{
    if (type_ == Type::Number) return num_;
    if (type_ == Type::Bool)   return bool_ ? 1.0 : 0.0;
    return def;
}

int Json::asInt (int def) const
{
    // Saturating. Converting a double outside int's range is undefined
    // behaviour in C++, and a file can say "bars": 1e300.
    if (type_ == Type::Number)
    {
        const double r = num_ < 0 ? num_ - 0.5 : num_ + 0.5;
        if (r >=  2147483647.0) return  2147483647;
        if (r <= -2147483648.0) return -2147483647 - 1;
        return static_cast<int> (r);
    }
    if (type_ == Type::Bool)   return bool_ ? 1 : 0;
    return def;
}

std::string Json::asString (const std::string& def) const
{
    return type_ == Type::String ? str_ : def;
}

bool Json::has (const std::string& key) const
{
    if (type_ != Type::Object) return false;
    for (const auto& kv : obj_)
        if (kv.first == key) return true;
    return false;
}

size_t Json::size() const
{
    if (type_ == Type::Array)  return arr_.size();
    if (type_ == Type::Object) return obj_.size();
    return 0;
}

const Json& Json::operator[] (const std::string& key) const
{
    if (type_ == Type::Object)
        for (const auto& kv : obj_)
            if (kv.first == key) return kv.second;
    return nullValue();
}

const Json& Json::operator[] (size_t index) const
{
    if (type_ == Type::Array && index < arr_.size()) return arr_[index];
    return nullValue();
}

std::vector<std::string> Json::keys() const
{
    std::vector<std::string> k;
    if (type_ == Type::Object)
    {
        k.reserve (obj_.size());
        for (const auto& kv : obj_) k.push_back (kv.first);
    }
    return k;
}

bool        Json::boolOr   (const std::string& key, bool def) const               { return has (key) ? (*this)[key].asBool (def)   : def; }
int         Json::intOr    (const std::string& key, int def) const                { return has (key) ? (*this)[key].asInt (def)    : def; }
double      Json::numberOr (const std::string& key, double def) const             { return has (key) ? (*this)[key].asNumber (def) : def; }
std::string Json::stringOr (const std::string& key, const std::string& def) const { return has (key) ? (*this)[key].asString (def) : def; }

std::vector<std::string> Json::stringArray (const std::string& key) const
{
    std::vector<std::string> out;
    const Json& a = (*this)[key];
    if (a.isArray())
    {
        out.reserve (a.size());
        for (size_t i = 0; i < a.size(); ++i)
            out.push_back (a[i].asString());
    }
    return out;
}

//==============================================================================

class JsonParser
{
public:
    JsonParser (const std::string& text) : s (text) {}

    bool run (Json& out, std::string& error)
    {
        skipTrivia();
        if (! parseValue (out)) { error = err; return false; }
        skipTrivia();
        if (pos != s.size()) { error = message ("trailing characters after top-level value"); return false; }
        return true;
    }

private:
    const std::string& s;
    size_t pos = 0;

    // How deep arrays and objects may nest. parseValue calls itself once per
    // level, so a file of a few thousand "[" in a row ran the stack out and
    // took the whole process down - Gig Performer, when the file was a song
    // opened with Load plan (audit S-1, 2026-11-28, reproduced: 5,000 levels).
    // Nothing shipped nests past about 6; 128 is far beyond any real song.
    static constexpr int kMaxDepth = 128;
    int depth = 0;
    std::string err;

    std::string message (const std::string& what) const
    {
        size_t line = 1, col = 1;
        for (size_t i = 0; i < pos && i < s.size(); ++i)
        {
            if (s[i] == '\n') { ++line; col = 1; }
            else ++col;
        }
        std::ostringstream o;
        o << "line " << line << ", column " << col << ": " << what;
        return o.str();
    }

    bool fail (const std::string& what) { if (err.empty()) err = message (what); return false; }

    bool atEnd() const { return pos >= s.size(); }
    char peek() const  { return pos < s.size() ? s[pos] : '\0'; }

    void skipTrivia()
    {
        for (;;)
        {
            while (! atEnd() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n'))
                ++pos;

            if (pos + 1 < s.size() && s[pos] == '/' && s[pos + 1] == '/')
            {
                pos += 2;
                while (! atEnd() && s[pos] != '\n') ++pos;
                continue;
            }

            if (pos + 1 < s.size() && s[pos] == '/' && s[pos + 1] == '*')
            {
                pos += 2;
                while (pos + 1 < s.size() && ! (s[pos] == '*' && s[pos + 1] == '/')) ++pos;
                pos = (pos + 1 < s.size()) ? pos + 2 : s.size();
                continue;
            }

            return;
        }
    }

    bool literal (const char* word)
    {
        size_t n = 0;
        while (word[n] != '\0') ++n;
        if (s.compare (pos, n, word) != 0) return false;
        pos += n;
        return true;
    }

    static void appendUtf8 (std::string& out, unsigned cp)
    {
        if (cp < 0x80) out += static_cast<char> (cp);
        else if (cp < 0x800)
        {
            out += static_cast<char> (0xC0 | (cp >> 6));
            out += static_cast<char> (0x80 | (cp & 0x3F));
        }
        else
        {
            out += static_cast<char> (0xE0 | (cp >> 12));
            out += static_cast<char> (0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char> (0x80 | (cp & 0x3F));
        }
    }

    bool parseString (std::string& out)
    {
        if (peek() != '"') return fail ("expected a string");
        ++pos;
        out.clear();

        while (! atEnd())
        {
            char c = s[pos++];

            if (c == '"') return true;

            if (c != '\\') { out += c; continue; }

            if (atEnd()) return fail ("unterminated escape sequence");

            char e = s[pos++];
            switch (e)
            {
                case '"':  out += '"';  break;
                case '\\': out += '\\'; break;
                case '/':  out += '/';  break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'u':
                {
                    if (pos + 4 > s.size()) return fail ("truncated \\u escape");
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i)
                    {
                        char h = s[pos + static_cast<size_t> (i)];
                        cp <<= 4;
                        if      (h >= '0' && h <= '9') cp |= static_cast<unsigned> (h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned> (h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned> (h - 'A' + 10);
                        else return fail ("bad hex digit in \\u escape");
                    }
                    pos += 4;
                    appendUtf8 (out, cp);
                    break;
                }
                default: return fail ("unrecognised escape sequence");
            }
        }

        return fail ("unterminated string");
    }

    bool parseValue (Json& out)
    {
        skipTrivia();

        if (atEnd()) return fail ("unexpected end of input");

        char c = peek();

        if ((c == '{' || c == '[') && depth >= kMaxDepth)
            return fail ("nested too deeply (more than 128 levels)");

        // Counts the levels open around whatever is being parsed; the guard
        // gives the level back on every way out of this function.
        struct DepthGuard
        {
            int& d;
            explicit DepthGuard (int& dd, bool counts) : d (dd) { if (counts) ++d; counted = counts; }
            ~DepthGuard() { if (counted) --d; }
            bool counted = false;
        } guard (depth, c == '{' || c == '[');

        if (c == '{')
        {
            ++pos;
            out.type_ = Json::Type::Object;
            skipTrivia();
            if (peek() == '}') { ++pos; return true; }

            for (;;)
            {
                skipTrivia();
                std::string key;
                if (! parseString (key)) return false;
                skipTrivia();
                if (peek() != ':') return fail ("expected ':' after object key");
                ++pos;

                Json value;
                if (! parseValue (value)) return false;
                out.obj_.emplace_back (key, value);

                skipTrivia();
                if (peek() == ',') { ++pos; continue; }
                if (peek() == '}') { ++pos; return true; }
                return fail ("expected ',' or '}' in object");
            }
        }

        if (c == '[')
        {
            ++pos;
            out.type_ = Json::Type::Array;
            skipTrivia();
            if (peek() == ']') { ++pos; return true; }

            for (;;)
            {
                Json value;
                if (! parseValue (value)) return false;
                out.arr_.push_back (value);

                skipTrivia();
                if (peek() == ',') { ++pos; continue; }
                if (peek() == ']') { ++pos; return true; }
                return fail ("expected ',' or ']' in array");
            }
        }

        if (c == '"')
        {
            out.type_ = Json::Type::String;
            return parseString (out.str_);
        }

        if (literal ("true"))  { out.type_ = Json::Type::Bool; out.bool_ = true;  return true; }
        if (literal ("false")) { out.type_ = Json::Type::Bool; out.bool_ = false; return true; }
        if (literal ("null"))  { out.type_ = Json::Type::Null; return true; }

        if (c == '-' || (c >= '0' && c <= '9'))
        {
            double v = 0.0;
            size_t used = 0;
            if (! parseNumber (s.data() + pos, s.data() + s.size(), v, used))
                return fail ("malformed number");
            pos += used;
            out.type_ = Json::Type::Number;
            out.num_ = v;
            return true;
        }

        return fail ("unexpected character");
    }
};

std::string formatNumber (double v)
{
    if (! std::isfinite (v))
        v = 0.0;                      // JSON has no infinity; never write one

    char buf[64];
    const auto r = std::to_chars (buf, buf + sizeof (buf), v);   // shortest exact form
    return std::string (buf, r.ptr);
}

bool parseNumber (const char* text, const char* end, double& v, size_t& used)
{
    // from_chars takes no leading '+', and JSON allows none either; a leading
    // '-' it handles itself.
    const auto r = std::from_chars (text, end, v, std::chars_format::general);
    if (r.ec != std::errc() || r.ptr == text || ! std::isfinite (v))
        return false;

    used = static_cast<size_t> (r.ptr - text);
    return true;
}

Json Json::parse (const std::string& text, std::string& error)
{
    Json root;
    JsonParser p (text);
    if (! p.run (root, error))
        return Json();
    error.clear();
    return root;
}

bool Json::parseFile (const std::string& path, Json& out, std::string& error)
{
    std::ifstream in (utf8Path (path), std::ios::binary);
    if (! in)
    {
        error = "could not open " + path;
        return false;
    }

    std::ostringstream buf;
    buf << in.rdbuf();

    std::string text = buf.str();

    // Tolerate a UTF-8 BOM; text editors on Windows add them freely.
    if (text.size() >= 3 && static_cast<unsigned char> (text[0]) == 0xEF
                         && static_cast<unsigned char> (text[1]) == 0xBB
                         && static_cast<unsigned char> (text[2]) == 0xBF)
        text.erase (0, 3);

    out = parse (text, error);
    if (! error.empty())
    {
        error = path + ": " + error;
        return false;
    }
    return true;
}

} // namespace gb

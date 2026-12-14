#include "cache/resp.hpp"

#include <cstdio>
#include <cstring>

namespace pf::resp {

void Parser::feed(const char* data, std::size_t n) {
    // Drop consumed bytes now and then so the buffer does not grow forever.
    if (pos_ > 0 && (pos_ == buf_.size() || pos_ > 64 * 1024)) {
        buf_.erase(0, pos_);
        pos_ = 0;
    }
    buf_.append(data, n);
}

namespace {

// Reads "<prefix><number>\r\n" at p. Returns false if the line is incomplete;
// sets bad if it is malformed.
bool read_number_line(const std::string& b, std::size_t& p, char prefix, long long& v, bool& bad) {
    if (p >= b.size()) return false;
    if (b[p] != prefix) { bad = true; return false; }
    const std::size_t eol = b.find("\r\n", p);
    if (eol == std::string::npos) {
        if (b.size() - p > 32) bad = true;  // a number line is never this long
        return false;
    }
    const std::string num = b.substr(p + 1, eol - p - 1);
    if (num.empty() || num.size() > 18) { bad = true; return false; }
    char* end = nullptr;
    v = std::strtoll(num.c_str(), &end, 10);
    if (*end != '\0') { bad = true; return false; }
    p = eol + 2;
    return true;
}

}  // namespace

Parser::Result Parser::next(std::vector<std::string>& argv, std::string& err) {
    argv.clear();
    if (pos_ >= buf_.size()) return Result::NeedMore;
    if (buf_[pos_] != '*') return parse_inline(argv, err);

    std::size_t p = pos_;
    long long n = 0;
    bool bad = false;
    if (!read_number_line(buf_, p, '*', n, bad)) {
        if (bad) { err = "Protocol error: invalid multibulk length"; return Result::Error; }
        return Result::NeedMore;
    }
    if (n < 0 || static_cast<unsigned long long>(n) > kMaxArgs) {
        err = "Protocol error: invalid multibulk length";
        return Result::Error;
    }
    argv.reserve(static_cast<std::size_t>(n));
    for (long long i = 0; i < n; ++i) {
        long long len = 0;
        if (!read_number_line(buf_, p, '$', len, bad)) {
            argv.clear();
            if (bad) { err = "Protocol error: expected '$'"; return Result::Error; }
            return Result::NeedMore;
        }
        if (len < 0 || static_cast<unsigned long long>(len) > kMaxBulk) {
            err = "Protocol error: invalid bulk length";
            return Result::Error;
        }
        const std::size_t L = static_cast<std::size_t>(len);
        if (buf_.size() - p < L + 2) { argv.clear(); return Result::NeedMore; }
        if (buf_[p + L] != '\r' || buf_[p + L + 1] != '\n') {
            err = "Protocol error: bad bulk string terminator";
            return Result::Error;
        }
        argv.emplace_back(buf_, p, L);
        p += L + 2;
    }
    pos_ = p;
    if (argv.empty()) return next(argv, err);  // "*0\r\n": nothing to do
    return Result::Ok;
}

Parser::Result Parser::parse_inline(std::vector<std::string>& argv, std::string& err) {
    const std::size_t eol = buf_.find('\n', pos_);
    if (eol == std::string::npos) {
        if (buf_.size() - pos_ > 64 * 1024) { err = "Protocol error: too big inline request"; return Result::Error; }
        return Result::NeedMore;
    }
    std::string line = buf_.substr(pos_, eol - pos_);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    pos_ = eol + 1;
    if (!split_inline(line, argv)) { err = "Protocol error: unbalanced quotes in request"; return Result::Error; }
    if (argv.empty()) return next(argv, err);  // empty line
    return Result::Ok;
}

bool split_inline(const std::string& line, std::vector<std::string>& out) {
    out.clear();
    std::size_t i = 0;
    const std::size_t n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= n) break;
        std::string arg;
        if (line[i] == '"' || line[i] == '\'') {
            const char q = line[i++];
            bool closed = false;
            while (i < n) {
                char c = line[i++];
                if (c == q) { closed = true; break; }
                if (c == '\\' && q == '"' && i < n) {
                    char e = line[i++];
                    switch (e) {
                        case 'n': c = '\n'; break;
                        case 'r': c = '\r'; break;
                        case 't': c = '\t'; break;
                        default: c = e;
                    }
                }
                arg.push_back(c);
            }
            if (!closed) return false;
        } else {
            while (i < n && line[i] != ' ' && line[i] != '\t') arg.push_back(line[i++]);
        }
        out.push_back(std::move(arg));
    }
    return true;
}

int& proto() {
    thread_local int p = 2;
    return p;
}

void simple(std::string& out, const char* s) {
    out += '+';
    out += s;
    out += "\r\n";
}

void error(std::string& out, const std::string& msg) {
    out += '-';
    for (char c : msg) out += (c == '\r' || c == '\n') ? ' ' : c;
    out += "\r\n";
}

void integer(std::string& out, long long v) {
    char b[32];
    std::snprintf(b, sizeof b, ":%lld\r\n", v);
    out += b;
}

void bulk(std::string& out, const void* data, std::size_t n) {
    char b[32];
    std::snprintf(b, sizeof b, "$%zu\r\n", n);
    out += b;
    out.append(static_cast<const char*>(data), n);
    out += "\r\n";
}

void bulk(std::string& out, const std::string& s) { bulk(out, s.data(), s.size()); }
void null_bulk(std::string& out) { out += proto() == 3 ? "_\r\n" : "$-1\r\n"; }
void null_array(std::string& out) { out += proto() == 3 ? "_\r\n" : "*-1\r\n"; }

void map(std::string& out, std::size_t pairs) {
    char b[32];
    if (proto() == 3) std::snprintf(b, sizeof b, "%%%zu\r\n", pairs);
    else std::snprintf(b, sizeof b, "*%zu\r\n", pairs * 2);
    out += b;
}

void array(std::string& out, std::size_t n) {
    char b[32];
    std::snprintf(b, sizeof b, "*%zu\r\n", n);
    out += b;
}

}  // namespace pf::resp

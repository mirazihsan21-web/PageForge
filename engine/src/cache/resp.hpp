// RESP2, the Redis wire protocol: requests are arrays of bulk strings
// ("*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n"); "inline" commands ("GET key\r\n",
// as typed into telnet) are accepted too. Replies are written with the
// helpers below.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pf::resp {

constexpr std::size_t kMaxBulk = 512u * 1024 * 1024;  // Redis' proto-max-bulk-len
constexpr std::size_t kMaxArgs = 1024 * 1024;

// Incremental parser: feed() bytes as they arrive, then call next() until it
// returns NeedMore.
class Parser {
public:
    enum class Result { Ok, NeedMore, Error };
    void feed(const char* data, std::size_t n);
    Result next(std::vector<std::string>& argv, std::string& err);
    std::size_t buffered() const { return buf_.size() - pos_; }

private:
    Result parse_inline(std::vector<std::string>& argv, std::string& err);
    std::string buf_;
    std::size_t pos_ = 0;
};

// Splits an inline command line, honouring "double" and 'single' quotes.
bool split_inline(const std::string& line, std::vector<std::string>& out);

// Protocol version of the replies being written on THIS thread: 2 (RESP2,
// the default) or 3 (RESP3, chosen by a client with HELLO 3). The data thread
// sets it before running each client's batch.
int& proto();

// Reply writers (append to out). They follow proto() where RESP2 and RESP3 differ.
void simple(std::string& out, const char* s);              // +OK
void error(std::string& out, const std::string& msg);      // -ERR ...
void integer(std::string& out, long long v);               // :42
void bulk(std::string& out, const void* data, std::size_t n);
void bulk(std::string& out, const std::string& s);
void null_bulk(std::string& out);                          // $-1  (RESP3: _)
void array(std::string& out, std::size_t n);               // *n (elements follow)
void null_array(std::string& out);                         // *-1  (RESP3: _)
void map(std::string& out, std::size_t pairs);             // %n   (RESP2: *2n)

}  // namespace pf::resp

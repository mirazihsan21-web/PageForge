#include "cache/server.hpp"

// common.hpp brings in <windows.h> with WIN32_LEAN_AND_MEAN, so Winsock 2 can
// follow it safely.
#include "common.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cache/resp.hpp"

namespace pf {

namespace {

constexpr std::size_t kMaxBatch = 1024;  // commands per hand-off to the data thread
const SOCKET kBad = INVALID_SOCKET;

bool send_all(SOCKET s, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - off, 1 << 30));
        const int n = ::send(s, data.data() + off, chunk, 0);
        if (n <= 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

std::string upper(const std::string& s) {
    std::string r = s;
    for (char& c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

}  // namespace

// A client that never reads its replies cannot make pfcache keep them
// forever: past this, it is disconnected (Redis has the same kind of limit).
constexpr std::size_t kMaxPendingOutput = std::size_t(1) << 30;

// An IOCP connection. Up to three things can be in flight at once, each with
// its own OVERLAPPED: a receive, a send, and a batch at the data thread.
// Reading never waits for sending: a client that writes a long pipeline
// before it reads any reply (redis-py does) would otherwise fill both socket
// buffers and both sides would wait for each other forever. Their completions
// can arrive on different worker threads, so a small lock guards the rest.
//
// Receives are "zero-byte": the posted WSARecv has no buffer and only says
// "data has arrived"; the worker then reads it with non-blocking recv() into
// its own thread's buffer. So an idle connection pins no buffer at all, and
// thousands of them cost a few hundred bytes each.
struct Server::Conn {
    OVERLAPPED rov{}, sov{}, jov{};  // receive, send, batch done
    SRWLOCK lock = SRWLOCK_INIT;
    SOCKET s = kBad;
    int pending = 0;  // operations in flight; the last to finish deletes a dead connection
    bool recv_posted = false, send_posted = false, busy = false;
    bool eof = false;   // the client closed its side; finish what it sent, then close
    bool dead = false;  // socket closed; waiting for pending operations to come back
    bool closing = false;  // copy of session.closing, readable while busy
    resp::Parser parser;
    Session session;    // the data thread's while busy
    Job job;            // likewise
    std::string out;      // replies not yet handed to the kernel
    std::string sending;  // the bytes of the posted WSASend (must not move)
    std::size_t sent = 0;
};

Server::Server(const ServerOptions& opt) : opt_(opt), ks_(opt.cache) {}

Server::~Server() {
    stop();
    if (data_.joinable()) data_.join();
    if (iocp_) CloseHandle(static_cast<HANDLE>(iocp_));
}

void Server::stop() {
    stop_ = true;
    cv_.notify_all();
    const std::uintptr_t ls = listen_.exchange(~std::uintptr_t(0));
    if (ls != ~std::uintptr_t(0)) closesocket(static_cast<SOCKET>(ls));  // unblocks accept()
}

void Server::enqueue(Job& job) {
    {
        std::lock_guard<std::mutex> g(mu_);
        queue_.push_back(&job);
    }
    cv_.notify_one();
}

// Tells the job's network side that its reply is ready.
void Server::finish(Job& job) {
    if (job.done_event) SetEvent(static_cast<HANDLE>(job.done_event));
    else PostQueuedCompletionStatus(static_cast<HANDLE>(iocp_), 0, reinterpret_cast<ULONG_PTR>(job.post_key),
                                    static_cast<OVERLAPPED*>(job.post_overlapped));
}

// One command of one connection, on the data thread. Connection-level
// commands are answered here too, so every reply comes back in order.
// Returns false after SHUTDOWN.
bool Server::command(Session& s, std::vector<std::string>& argv, std::string& out) {
    const std::string cmd = upper(argv[0]);
    if (cmd == "QUIT") {
        resp::simple(out, "OK");
        s.closing = true;
        return true;
    }
    if (cmd == "HELLO") {
        // HELLO [protover [AUTH user pass] [SETNAME name]]
        long long ver = s.proto;
        bool bad = false;
        std::size_t i = 1;
        if (argv.size() > 1) {
            char* end = nullptr;
            ver = std::strtoll(argv[1].c_str(), &end, 10);
            bad = *end != '\0';
            i = 2;
        }
        if (bad || (ver != 2 && ver != 3)) {
            resp::error(out, "NOPROTO unsupported protocol version");
            return true;
        }
        bool ok = true;
        for (; i < argv.size(); ++i) {
            const std::string o = upper(argv[i]);
            if (o == "AUTH" && i + 2 < argv.size()) {
                if (opt_.password.empty() || argv[i + 2] != opt_.password) ok = false;
                else s.authed = true;
                i += 2;
            } else if (o == "SETNAME" && i + 1 < argv.size()) {
                ++i;
            } else {
                ok = false;
            }
        }
        if (!ok) {
            resp::error(out, "WRONGPASS invalid username-password pair or user is disabled.");
            return true;
        }
        if (!s.authed) {
            resp::error(out, "NOAUTH HELLO must be called with the client already authenticated, "
                             "otherwise the HELLO <proto> AUTH <user> <pass> option can be used to "
                             "authenticate the client and select the RESP protocol version at the same time");
            return true;
        }
        s.proto = static_cast<int>(ver);
        resp::proto() = s.proto;  // this reply and the ones after it
        resp::map(out, 7);
        resp::bulk(out, "server");  resp::bulk(out, "redis");
        resp::bulk(out, "version"); resp::bulk(out, "7.0.0");
        resp::bulk(out, "proto");   resp::integer(out, ver);
        resp::bulk(out, "id");      resp::integer(out, static_cast<long long>(connections_.load()));
        resp::bulk(out, "mode");    resp::bulk(out, "standalone");
        resp::bulk(out, "role");    resp::bulk(out, "master");
        resp::bulk(out, "modules"); resp::array(out, 0);
        return true;
    }
    if (cmd == "AUTH") {
        const std::string& pw = argv.size() == 2 ? argv[1] : argv.size() == 3 ? argv[2] : std::string();
        if (opt_.password.empty()) {
            resp::error(out, "ERR AUTH <password> called without any password configured for the default user.");
        } else if (argv.size() < 2 || argv.size() > 3 || pw != opt_.password) {
            resp::error(out, "WRONGPASS invalid username-password pair or user is disabled.");
        } else {
            s.authed = true;
            resp::simple(out, "OK");
        }
        return true;
    }
    if (!s.authed) {
        resp::error(out, "NOAUTH Authentication required.");
        return true;
    }
    // Transactions: the data thread runs EXEC's queue from start to end with
    // no other client's command in between, so it is atomic for free.
    if (cmd == "MULTI") {
        if (s.in_multi) resp::error(out, "ERR MULTI calls can not be nested");
        else { s.in_multi = true; s.queued.clear(); resp::simple(out, "OK"); }
        return true;
    }
    if (cmd == "EXEC" || cmd == "DISCARD") {
        if (!s.in_multi) { resp::error(out, "ERR " + cmd + " without MULTI"); return true; }
        s.in_multi = false;
        if (cmd == "DISCARD") { s.queued.clear(); resp::simple(out, "OK"); return true; }
        resp::array(out, s.queued.size());
        bool alive = true;
        for (auto& c : s.queued)
            if (!ks_.exec(c, out)) alive = false;
        s.queued.clear();
        return alive;
    }
    if (cmd == "WATCH" || cmd == "UNWATCH") {
        if (cmd == "UNWATCH") resp::simple(out, "OK");
        else resp::error(out, "ERR WATCH is not supported by pfcache (MULTI/EXEC are)");
        return true;
    }
    if (s.in_multi) {
        s.queued.push_back(std::move(argv));
        resp::simple(out, "QUEUED");
        return true;
    }
    return ks_.exec(argv, out);
}

void Server::run_job(Job& j, bool& shutdown) {
    Session& s = *j.session;
    resp::proto() = s.proto;  // write replies in this client's protocol
    for (auto& c : j.cmds) {
        if (s.closing) break;
        if (!command(s, c, j.reply)) shutdown = true;
    }
    if (!j.tail_error.empty() && !s.closing) {
        resp::error(j.reply, j.tail_error);
        s.closing = true;
    }
}

// The only thread that touches the keyspace (and so PageForge's region).
void Server::data_loop() {
    ks_.attach_thread();
    {
        // Load the snapshot before the first command. Clients that connect
        // meanwhile simply wait in the queue.
        std::string msg;
        ks_.load_snapshot(msg);
        if (!msg.empty()) {
            std::fprintf(stderr, "pfcache: %s\n", msg.c_str());
            std::fflush(stderr);
        }
    }
    std::deque<Job*> work;
    auto last_hk = std::chrono::steady_clock::now();
    auto last_stats = last_hk;
    std::uint64_t last_cmds = 0;
    bool shutdown = false;
    while (!shutdown) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::milliseconds(50), [&] { return !queue_.empty() || stop_.load(); });
            work.swap(queue_);
        }
        for (Job* j : work) {
            run_job(*j, shutdown);
            finish(*j);
        }
        work.clear();
        if (stop_.load() && !shutdown) shutdown = true;

        const auto now = std::chrono::steady_clock::now();
        if (now - last_hk >= std::chrono::milliseconds(50)) {
            last_hk = now;
            char b[320];
            std::snprintf(b, sizeof b,
                          "tcp_port:%d\r\nio_model:%s\r\nio_threads:%d\r\nconnected_clients:%d\r\n"
                          "total_connections_received:%llu\r\nrejected_connections:%llu\r\n",
                          bound_port_.load(), opt_.iocp ? "iocp" : "threads", opt_.iocp ? workers_ : clients_.load(),
                          clients_.load(), static_cast<unsigned long long>(connections_.load()),
                          static_cast<unsigned long long>(rejected_.load()));
            ks_.server_info = b;
            ks_.housekeeping();
        }
        if (opt_.stats_ms > 0 && now - last_stats >= std::chrono::milliseconds(opt_.stats_ms)) {
            const double dt = std::chrono::duration<double>(now - last_stats).count();
            last_stats = now;
            const std::uint64_t c = ks_.stats().commands;
            std::string line = ks_.stats_json();
            line.pop_back();  // '}'
            char b[96];
            std::snprintf(b, sizeof b, ",\"ops\":%.0f,\"clients\":%d}", (c - last_cmds) / dt, clients_.load());
            last_cmds = c;
            line += b;
            std::fputs(line.c_str(), stdout);
            std::fputc('\n', stdout);
            std::fflush(stdout);
        }
    }
    // Answer anything still queued so no client waits forever.
    std::lock_guard<std::mutex> g(mu_);
    for (Job* j : queue_) {
        resp::error(j->reply, "ERR server is shutting down");
        j->session->closing = true;
        finish(*j);
    }
    queue_.clear();
    stop();
    // Save on the way out (Ctrl+C, service stop, SHUTDOWN), unless NOSAVE.
    const std::string msg = ks_.final_save();
    if (!msg.empty()) {
        std::fprintf(stderr, "pfcache: %s\n", msg.c_str());
        std::fflush(stderr);
    }
}

// Parses complete commands into job.cmds, up to kMaxBatch. A protocol error
// becomes job.tail_error (the connection closes after its reply).
static void parse_batch(resp::Parser& parser, Server::Job& job) {
    std::vector<std::string> argv;
    std::string err;
    while (job.cmds.size() < kMaxBatch) {
        const auto r = parser.next(argv, err);
        if (r == resp::Parser::Result::NeedMore) return;
        if (r == resp::Parser::Result::Error) {
            job.tail_error = err;
            return;
        }
        job.cmds.push_back(std::move(argv));
        argv = {};
    }
}

// Reads everything the socket has now (non-blocking) into the parser.
// Returns false if the connection failed.
static bool drain(SOCKET s, resp::Parser& parser, bool& eof) {
    thread_local std::vector<char> buf(64 * 1024);
    for (;;) {
        const int n = ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);
        if (n > 0) {
            parser.feed(buf.data(), static_cast<std::size_t>(n));
            if (n < static_cast<int>(buf.size())) return true;  // probably all for now
            continue;
        }
        if (n == 0) { eof = true; return true; }
        return WSAGetLastError() == WSAEWOULDBLOCK;
    }
}

// ---------------------------------------------------------- threads mode

void Server::client_loop(std::uintptr_t sock_) {
    const SOCKET s = static_cast<SOCKET>(sock_);
    BOOL one = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Replies go out with an overlapped WSASend: it returns at once when the
    // reply fits in the socket buffer (the usual case). When it cannot, the
    // thread keeps reading while the send finishes, so a client that writes a
    // long pipeline before reading any reply cannot leave both sides waiting
    // for each other (see Conn in IOCP mode).
    HANDLE send_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE recv_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    WSAOVERLAPPED sov{}, rov{};
    bool send_pending = false, recv_pending = false;
    resp::Parser parser;
    Session session;
    session.authed = opt_.password.empty();
    Job job;
    job.session = &session;
    job.done_event = ev;
    std::vector<char> buf(64 * 1024);
    std::string out, sending;
    bool eof = false, failed = false;

    while (!failed && !stop_.load()) {
        // 1. Run every complete command received so far.
        while (!session.closing) {
            parse_batch(parser, job);
            if (job.cmds.empty() && job.tail_error.empty()) break;
            job.reply.clear();
            enqueue(job);
            WaitForSingleObject(ev, INFINITE);
            out += job.reply;
            job.cmds.clear();
            job.tail_error.clear();
        }
        // 2. Start sending, unless a send is still under way.
        if (!send_pending && !out.empty()) {
            sending.swap(out);
            out.clear();
            std::memset(&sov, 0, sizeof sov);
            sov.hEvent = send_ev;
            ResetEvent(send_ev);
            WSABUF wb{static_cast<ULONG>(sending.size()), sending.data()};
            DWORD n = 0;
            if (WSASend(s, &wb, 1, &n, 0, &sov, nullptr) == 0) {
                sending.clear();  // all of it went out at once
            } else if (WSAGetLastError() == WSA_IO_PENDING) {
                send_pending = true;
            } else {
                break;
            }
        }
        if (out.size() + sending.size() > kMaxPendingOutput) break;
        const bool reading = !eof && !session.closing;
        if (!reading && !send_pending && out.empty()) break;  // all answered
        // 3. Wait for the next thing to do.
        if (!send_pending) {
            if (!reading) break;
            if (recv_pending) {  // a zero-byte receive is still posted: let it finish first
                DWORD z = 0, f = 0;
                WaitForSingleObject(recv_ev, INFINITE);
                recv_pending = false;
                if (!WSAGetOverlappedResult(s, &rov, &z, FALSE, &f)) break;
            }
            const int n = ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);  // the fast path
            if (n < 0) break;
            if (n == 0) eof = true;
            else parser.feed(buf.data(), static_cast<std::size_t>(n));
            continue;
        }
        if (reading && !recv_pending) {  // zero-byte receive: "tell me when data arrives"
            std::memset(&rov, 0, sizeof rov);
            rov.hEvent = recv_ev;
            ResetEvent(recv_ev);
            WSABUF wb{0, nullptr};
            DWORD flags = 0, n = 0;
            if (WSARecv(s, &wb, 1, &n, &flags, &rov, nullptr) == 0 || WSAGetLastError() == WSA_IO_PENDING)
                recv_pending = true;
            else
                break;
        }
        HANDLE hs[2] = {send_ev, recv_ev};
        const DWORD w = WaitForMultipleObjects(recv_pending ? 2 : 1, hs, FALSE, INFINITE);
        DWORD n = 0, flags = 0;
        if (w == WAIT_OBJECT_0) {
            if (!WSAGetOverlappedResult(s, &sov, &n, FALSE, &flags) || n != sending.size()) break;
            send_pending = false;
            sending.clear();
        } else if (w == WAIT_OBJECT_0 + 1) {
            recv_pending = false;
            if (!WSAGetOverlappedResult(s, &rov, &n, FALSE, &flags)) break;
            const int got = ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);  // data is there
            if (got < 0) break;
            if (got == 0) eof = true;
            else parser.feed(buf.data(), static_cast<std::size_t>(got));
        } else {
            break;
        }
    }
    shutdown(s, SD_BOTH);
    closesocket(s);  // cancels anything still pending
    if (send_pending) WaitForSingleObject(send_ev, 5000);
    if (recv_pending) WaitForSingleObject(recv_ev, 5000);
    CloseHandle(ev);
    CloseHandle(send_ev);
    CloseHandle(recv_ev);
    clients_.fetch_sub(1);
}

// ------------------------------------------------------------- IOCP mode

// With c's lock held. Closing the socket makes posted operations come back
// with an error; the last one to return deletes the connection.
void Server::close_conn(Conn* c) {
    if (c->dead) return;
    c->dead = true;
    shutdown(c->s, SD_BOTH);
    closesocket(c->s);
}

// Starts whatever the connection can do now: run parsed commands, send
// replies, wait for more bytes. With c's lock held.
void Server::step(Conn* c) {
    if (c->dead) return;
    // A stopping server runs nothing new but still sends what it owes (such
    // as the reply to SHUTDOWN), then closes.
    const bool stopping = stop_.load();
    // 1. Parsed commands go to the data thread (one batch at a time, so
    //    replies stay in order). The session is the data thread's while busy.
    bool started = false;
    if (!c->busy && !c->closing && !stopping) {
        parse_batch(c->parser, c->job);
        if (!c->job.cmds.empty() || !c->job.tail_error.empty()) {
            c->busy = true;
            ++c->pending;
            c->job.reply.clear();
            enqueue(c->job);
            started = true;
        }
    }
    // 2. Replies go out, unless a batch just started and these are few: then
    //    they leave together with its replies, in one bigger write.
    if (!c->send_posted && !c->out.empty() && !(started && c->out.size() < (256u << 10))) {
        std::size_t off = 0;  // first try straight away: usually it all fits
        while (off < c->out.size()) {
            const int chunk = static_cast<int>(std::min<std::size_t>(c->out.size() - off, 1u << 30));
            const int n = ::send(c->s, c->out.data() + off, chunk, 0);
            if (n > 0) { off += static_cast<std::size_t>(n); continue; }
            if (WSAGetLastError() != WSAEWOULDBLOCK) { close_conn(c); return; }
            break;
        }
        if (off == c->out.size()) {
            c->out.clear();
        } else {
            // The socket buffer is full (a slow reader or a huge reply): the
            // kernel sends the rest and tells us through the port.
            c->sending.assign(c->out, off, std::string::npos);
            c->out.clear();
            c->sent = 0;
            std::memset(&c->sov, 0, sizeof c->sov);
            WSABUF wb{static_cast<ULONG>(std::min<std::size_t>(c->sending.size(), 1u << 30)), c->sending.data()};
            if (WSASend(c->s, &wb, 1, nullptr, 0, &c->sov, nullptr) == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
                close_conn(c);
                return;
            }
            c->send_posted = true;
            ++c->pending;
        }
    }
    if (c->out.size() + c->sending.size() > kMaxPendingOutput) { close_conn(c); return; }
    const bool flushed = !c->busy && !c->send_posted && c->out.empty();
    // 3. Done? After QUIT or a protocol error, or when the client has gone
    //    and everything it sent is answered.
    if (flushed && (c->closing || c->eof || stopping)) { close_conn(c); return; }
    // 4. Otherwise keep listening, even while a batch runs or a send waits.
    if (!c->recv_posted && !c->eof && !c->closing && !stopping) {
        std::memset(&c->rov, 0, sizeof c->rov);
        WSABUF wb{0, nullptr};  // zero-byte receive: wake me when data arrives
        DWORD flags = 0;
        if (WSARecv(c->s, &wb, 1, nullptr, &flags, &c->rov, nullptr) == SOCKET_ERROR &&
            WSAGetLastError() != WSA_IO_PENDING) {
            close_conn(c);
            return;
        }
        c->recv_posted = true;
        ++c->pending;
    }
}

void Server::worker_loop() {
    const HANDLE port = static_cast<HANDLE>(iocp_);
    for (;;) {
        DWORD n = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* ov = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(port, &n, &key, &ov, INFINITE);
        if (!ov) {
            if (key == 0) return;  // exit packet from run()
            continue;
        }
        Conn* c = reinterpret_cast<Conn*>(key);
        AcquireSRWLockExclusive(&c->lock);
        --c->pending;
        if (ov == &c->rov) {  // data (or the end) has arrived
            c->recv_posted = false;
            if (!c->dead && (!ok || !drain(c->s, c->parser, c->eof))) close_conn(c);
        } else if (ov == &c->sov) {  // the kernel sent (part of) a reply
            c->send_posted = false;
            if (!c->dead && (!ok || n == 0)) {
                close_conn(c);
            } else if (!c->dead) {
                c->sent += n;
                if (c->sent < c->sending.size()) {  // the rest of it
                    std::memset(&c->sov, 0, sizeof c->sov);
                    const std::size_t left = c->sending.size() - c->sent;
                    WSABUF wb{static_cast<ULONG>(std::min<std::size_t>(left, 1u << 30)), c->sending.data() + c->sent};
                    if (WSASend(c->s, &wb, 1, nullptr, 0, &c->sov, nullptr) == SOCKET_ERROR &&
                        WSAGetLastError() != WSA_IO_PENDING) {
                        close_conn(c);
                    } else {
                        c->send_posted = true;
                        ++c->pending;
                    }
                } else {
                    c->sending.clear();
                    c->sending.shrink_to_fit();
                    c->sent = 0;
                }
            }
        } else {  // ov == &c->jov: the data thread finished the batch
            c->busy = false;
            c->closing = c->session.closing;
            c->out += c->job.reply;
            c->job.reply.clear();
            c->job.cmds.clear();
            c->job.tail_error.clear();
        }
        step(c);
        const bool gone = c->dead && c->pending == 0;
        ReleaseSRWLockExclusive(&c->lock);
        if (gone) {
            delete c;
            clients_.fetch_sub(1);
        }
    }
}

// ------------------------------------------------------------------- run

bool Server::run(std::string& err) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { err = "WSAStartup failed"; return false; }
    SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == kBad) { err = "socket() failed"; return false; }
    // Exclusive: a second server on the same port fails instead of sharing it.
    BOOL excl = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(opt_.port));
    if (inet_pton(AF_INET, opt_.bind.c_str(), &addr.sin_addr) != 1) {
        closesocket(ls);
        err = "bad --bind address: " + opt_.bind;
        return false;
    }
    if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        const int e = WSAGetLastError();
        closesocket(ls);
        err = e == WSAEADDRINUSE ? "port " + std::to_string(opt_.port) + " is already in use (another pfcache or Redis?)"
                                 : "bind() failed, error " + std::to_string(e);
        return false;
    }
    if (::listen(ls, SOMAXCONN) != 0) { closesocket(ls); err = "listen() failed"; return false; }
    sockaddr_in got{};
    int glen = sizeof got;
    getsockname(ls, reinterpret_cast<sockaddr*>(&got), &glen);
    bound_port_ = ntohs(got.sin_port);

    std::vector<std::thread> workers;
    if (opt_.iocp) {
        workers_ = opt_.io_threads > 0 ? opt_.io_threads
                                       : std::max(2, std::min(16, static_cast<int>(std::thread::hardware_concurrency())));
        iocp_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, static_cast<DWORD>(workers_));
        if (!iocp_) { closesocket(ls); err = "CreateIoCompletionPort failed"; return false; }
        for (int i = 0; i < workers_; ++i) workers.emplace_back([this] { worker_loop(); });
    }

    listen_ = static_cast<std::uintptr_t>(ls);
    if (stop_.load()) stop();

    data_ = std::thread([this] { data_loop(); });

    while (!stop_.load()) {
        SOCKET c = ::accept(ls, nullptr, nullptr);
        if (c == kBad) {
            if (stop_.load()) break;
            continue;
        }
        if (clients_.load() >= opt_.max_clients) {
            send_all(c, "-ERR max number of clients reached\r\n");
            closesocket(c);
            rejected_.fetch_add(1);
            continue;
        }
        clients_.fetch_add(1);
        connections_.fetch_add(1);
        if (!opt_.iocp) {
            std::thread([this, c] { client_loop(static_cast<std::uintptr_t>(c)); }).detach();
            continue;
        }
        BOOL one = TRUE;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        u_long nonblocking = 1;
        ioctlsocket(c, FIONBIO, &nonblocking);
        Conn* conn = new Conn;
        conn->s = c;
        conn->session.authed = opt_.password.empty();
        conn->job.session = &conn->session;
        conn->job.post_key = conn;
        conn->job.post_overlapped = &conn->jov;
        if (!CreateIoCompletionPort(reinterpret_cast<HANDLE>(c), static_cast<HANDLE>(iocp_),
                                    reinterpret_cast<ULONG_PTR>(conn), 0)) {
            closesocket(c);
            delete conn;
            clients_.fetch_sub(1);
            continue;
        }
        AcquireSRWLockExclusive(&conn->lock);
        step(conn);  // posts the first receive
        const bool gone = conn->dead && conn->pending == 0;
        ReleaseSRWLockExclusive(&conn->lock);
        if (gone) {
            delete conn;
            clients_.fetch_sub(1);
        }
    }
    stop();
    if (data_.joinable()) data_.join();
    for (std::size_t i = 0; i < workers.size(); ++i)
        PostQueuedCompletionStatus(static_cast<HANDLE>(iocp_), 0, 0, nullptr);
    for (auto& t : workers) t.join();
    return true;
}

}  // namespace pf

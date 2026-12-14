// The cache server: speaks the Redis protocol over TCP.
//
// Threads (classic OS structure):
//   * acceptor (the caller of run()): an accept() loop;
//   * network threads, in one of two I/O models (--io):
//       iocp (default): a small pool of worker threads (one per CPU core) waits
//         on an I/O completion port. Each socket has at most one operation in
//         flight (a receive, a batch at the data thread, or a send), so a
//         connection is a little state machine and needs no locks. Thousands
//         of idle clients cost no threads at all;
//       threads: one blocking thread per client (simple; fine for hundreds);
//     either way a network thread parses RESP and hands a BATCH of commands to
//     the data thread, so one hand-off serves a whole pipeline;
//   * the data thread: the only thread that touches the keyspace and its
//     paged memory (like Redis' single-threaded core). It also runs the
//     per-connection commands (AUTH, HELLO, MULTI/EXEC, QUIT), so a batch's
//     replies always come back in order. No locks on the data, and
//     PageForge's page faults always happen on this one thread;
//   * PageForge's own monitor thread watches free RAM and compresses pages.
//
// Producer-consumer: network threads produce jobs into a queue guarded by a
// mutex + condition variable; the data thread consumes them in arrival order
// and signals each job's completion (an event, or a completion packet posted
// to the port).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cache/keyspace.hpp"

namespace pf {

struct ServerOptions {
    std::string bind = "127.0.0.1";
    int port = 6379;
    std::string password;   // empty = no AUTH needed
    int max_clients = 10000;
    int stats_ms = 0;       // > 0: print a JSON stats line to stdout this often
    bool iocp = true;       // false: one thread per client
    int io_threads = 0;     // IOCP worker threads; 0 = one per CPU core (2..16)
    CacheOptions cache;
};

class Server {
public:
    explicit Server(const ServerOptions& opt);
    ~Server();
    // Blocks until SHUTDOWN or stop(). Returns false if it could not listen.
    bool run(std::string& err);
    void stop();  // safe from any thread (e.g. a Ctrl+C handler)
    int port() const { return bound_port_.load(); }

    // Per-connection protocol state; only the data thread reads or writes it.
    struct Session {
        bool authed = false;
        bool in_multi = false;
        bool closing = false;  // QUIT or a protocol error: close after the reply
        int proto = 2;         // RESP version negotiated with HELLO
        std::vector<std::vector<std::string>> queued;  // MULTI ... EXEC
    };
    // A batch of commands from one connection, run by the data thread.
    struct Job {
        std::vector<std::vector<std::string>> cmds;
        std::string tail_error;  // a protocol error after cmds: reply with it, then close
        std::string reply;
        Session* session = nullptr;
        void* done_event = nullptr;    // threads mode: auto-reset event to set
        void* post_key = nullptr;      // IOCP mode: completion packet to post
        void* post_overlapped = nullptr;
    };
    struct Conn;  // an IOCP connection (server.cpp)

private:
    void data_loop();
    void run_job(Job& job, bool& shutdown);
    bool command(Session& s, std::vector<std::string>& argv, std::string& out);
    void finish(Job& job);
    void enqueue(Job& job);
    void client_loop(std::uintptr_t sock);  // threads mode
    // IOCP mode
    void worker_loop();
    void step(Conn* c);  // with c's lock held: start whatever can start now
    void close_conn(Conn* c);

    ServerOptions opt_;
    Keyspace ks_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job*> queue_;
    std::thread data_;
    void* iocp_ = nullptr;
    int workers_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<std::uintptr_t> listen_{~std::uintptr_t(0)};
    std::atomic<int> clients_{0}, bound_port_{0};
    std::atomic<std::uint64_t> connections_{0}, rejected_{0};
};

}  // namespace pf

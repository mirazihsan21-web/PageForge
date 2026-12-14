// productdb: an in-memory product database that keeps its table in
// pf::Memory. PageForge is automatic: it compresses only when RAM is short.
//
//   productdb                            (real free RAM: usually plenty, so no compression)
//   productdb --free-mb 24               (pretend only 24 MB of RAM is free)
//   productdb --free-mb 24 --squeeze     (plenty of RAM, then another program takes it
//                                         during orders + reports, then gives it back)
//   productdb --compare ...              (plain memory first, as the measuring stick)
//   productdb --ladder --ram 16          (the optimizations one at a time, fixed 16 MB limit)
//   pageforge db ...            (same program, built into the main exe)
//
// Work done (identical in every mode, so the final checksum must match):
//   load      fill the table, product by product
//   orders    customer orders: 90% hit the newest 3% of products
//             (new arrivals are popular), 10% hit any product
//   report    sales and stock totals per category: scans the whole table, x3
//   restock   add stock to every 7th category: scan + write
//   verify    checksum of the whole table
//
// Output: JSON lines on stdout (for the dashboard) and a summary on stderr.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "lib/memory.hpp"
#include "telemetry/telemetry.hpp"

using namespace pf;

namespace {

struct Product {
    std::uint64_t id;
    std::uint32_t category;
    std::uint32_t stock;
    double price;
    std::uint64_t sales;
    double revenue;
    char name[24];
};
static_assert(sizeof(Product) == 64, "one product = 64 bytes, 64 per page");

constexpr int kCategories = 64;

std::uint64_t splitmix(std::uint64_t& s) {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

const char* kAdj[] = {"Blue", "Red", "Smart", "Classic", "Mini", "Pro", "Eco", "Steel", "Soft", "Ultra",
                      "Green", "Wooden", "Travel", "Home", "Kids", "Sport"};
const char* kNoun[] = {"Kettle", "Lamp", "Chair", "Mug", "Phone", "Bag", "Shoe", "Clock", "Fan", "Desk",
                       "Shirt", "Bottle", "Pen", "Book", "Watch", "Towel"};

struct Args {
    std::map<std::string, std::string> kv;
    std::string get(const std::string& k, const std::string& d) const {
        auto it = kv.find(k);
        return it == kv.end() ? d : it->second;
    }
    long long num(const std::string& k, long long d) const {
        auto it = kv.find(k);
        return it == kv.end() ? d : std::atoll(it->second.c_str());
    }
    bool has(const std::string& k) const { return kv.count(k) != 0; }
};

struct DbParams {
    std::size_t records = 1000000;
    std::uint64_t orders = 1000000;
    int cold_pct = 10;     // % of orders that hit a random (cold) product
    int interval = 50;     // telemetry interval, ms
    bool telemetry = true; // ram ticks + page map
    bool map = true;
    std::string label;     // ladder step name
    bool squeeze = false;  // simulated RAM squeeze during orders + reports
    std::size_t free_bytes = 0;  // simulated free RAM (0 = real)
};

struct DbResult {
    double ms[5] = {0, 0, 0, 0, 0};
    double total = 0;
    std::uint64_t checksum = 0;
    double report_total = 0;
    double settle_ms = -1;  // time from the RAM squeeze until RAM held <= free RAM (-1 = never)
    MemoryReport rep;
};

const char* kPhase[] = {"load", "orders", "report", "restock", "verify", "done"};

DbResult run_db(const MemoryOptions& mo_in, const DbParams& prm) {
    MemoryOptions mo = mo_in;
    const std::size_t plenty = prm.records * sizeof(Product) * 2 + (64u << 20);
    if (mo.mode == MemMode::Auto && prm.free_bytes) mo.simulated_free_bytes = prm.squeeze ? plenty : prm.free_bytes;
    Memory mem(mo);
    mem.register_this_thread();
    Product* table = mem.alloc<Product>(prm.records);
    const std::size_t records = prm.records;

    std::atomic<bool> done{false};
    std::atomic<int> phase{0};
    // Simulated free RAM (what other programs leave us). With --squeeze it is
    // plentiful at first, drops to free_bytes for orders + reports, then recovers.
    std::atomic<std::size_t> cur_free{mo.simulated_free_bytes ? mo.simulated_free_bytes : prm.free_bytes};
    const std::int64_t t0 = qpc_now();
    std::thread ram_thread;
    // When RAM got tight (squeeze start, or the start of the run for a constant
    // limit) and how long it took to get back under the free RAM.
    std::atomic<double> tight_since{prm.free_bytes && !prm.squeeze ? 0.0 : -1.0};
    std::atomic<double> settle{-1.0};
    std::unique_ptr<Emitter> em;
    if (prm.telemetry) {
        ram_thread = std::thread([&] {
            double next_emit = 0;
            while (!done.load()) {
                const double now_ms = qpc_to_ms(qpc_now() - t0);
                // Fine-grained check (~every 10-15 ms): how fast did RAM get under the free RAM?
                const double ts = tight_since.load();
                if (ts >= 0 && settle.load() < 0 && cur_free.load() &&
                    static_cast<double>(mem.ram_in_use()) <= static_cast<double>(cur_free.load()) * 1.03)
                    settle = now_ms - ts;
                if (now_ms >= next_emit) {
                    next_emit = now_ms + prm.interval;
                    Out::get().line(Json().str("type", "ram").num("t", now_ms)
                                        .integer("ram", mem.ram_in_use()).integer("limit", mem.ram_limit())
                                        .integer("free", cur_free.load()).boolean("compressing", mem.compressing())
                                        .str("phase", kPhase[phase.load()]).done());
                }
                Sleep(10);
            }
        });
        if (mem.pager() && prm.map) em = std::make_unique<Emitter>(*mem.pager(), nullptr, prm.interval);
    }

    DbResult r;
    auto timed = [&](int ph, auto fn) {
        phase = ph;
        if (prm.squeeze && prm.free_bytes) {
            cur_free = (ph == 1 || ph == 2) ? prm.free_bytes : plenty;
            if (ph == 1) tight_since = qpc_to_ms(qpc_now() - t0);
            if (mo.mode == MemMode::Auto) mem.set_simulated_free(cur_free.load());
        }
        const std::int64_t s = qpc_now();
        fn();
        r.ms[ph] = qpc_to_ms(qpc_now() - s);
        if (prm.telemetry)
            Out::get().line(Json().str("type", "phase").str("name", kPhase[ph]).num("ms", r.ms[ph]).done());
    };

    // 1. load
    timed(0, [&] {
        std::uint64_t s = 12345;
        for (std::size_t i = 0; i < records; ++i) {
            Product& p = table[i];
            const std::uint64_t x = splitmix(s);
            p.id = i;
            p.category = static_cast<std::uint32_t>(x % kCategories);
            p.stock = static_cast<std::uint32_t>(10 + (x >> 8) % 90);
            p.price = 1.0 + static_cast<double>((x >> 16) % 50000) / 100.0;
            p.sales = 0;
            p.revenue = 0;
            std::memset(p.name, 0, sizeof p.name);
            std::snprintf(p.name, sizeof p.name, "%s %s %u", kAdj[(x >> 32) % 16], kNoun[(x >> 36) % 16],
                          static_cast<unsigned>(i % 10000));
        }
    });

    // 2. orders
    timed(1, [&] {
        std::uint64_t s = 777;
        const std::size_t hot = std::max<std::size_t>(1, records * 3 / 100);
        for (std::uint64_t k = 0; k < prm.orders; ++k) {
            const std::uint64_t x = splitmix(s);
            const bool cold = static_cast<int>(x % 100) < prm.cold_pct;
            const std::size_t id = cold ? (x >> 8) % records : records - 1 - (x >> 8) % hot;
            Product& p = table[id];
            if (p.stock > 0) {
                --p.stock;
                ++p.sales;
                p.revenue += p.price;
            }
        }
    });

    // 3. report (x3)
    timed(2, [&] {
        double cat_revenue[kCategories];
        std::uint64_t cat_stock[kCategories];
        for (int pass = 0; pass < 3; ++pass) {
            for (int c = 0; c < kCategories; ++c) cat_revenue[c] = 0, cat_stock[c] = 0;
            for (std::size_t i = 0; i < records; ++i) {
                const Product& p = table[i];
                cat_revenue[p.category] += p.revenue;
                cat_stock[p.category] += p.stock;
            }
        }
        for (int c = 0; c < kCategories; ++c) r.report_total += cat_revenue[c] + static_cast<double>(cat_stock[c]);
    });

    // 4. restock
    timed(3, [&] {
        for (std::size_t i = 0; i < records; ++i)
            if (table[i].category % 7 == 0) table[i].stock += 10;
    });

    // 5. verify
    std::uint64_t checksum = 1469598103934665603ull;
    timed(4, [&] {
        const auto* bytes = reinterpret_cast<const std::uint64_t*>(table);
        const std::size_t words = records * sizeof(Product) / 8;
        for (std::size_t i = 0; i < words; ++i) checksum = (checksum ^ bytes[i]) * 1099511628211ull;
    });
    phase = 5;
    r.checksum = checksum;
    r.total = r.ms[0] + r.ms[1] + r.ms[2] + r.ms[3] + r.ms[4];

    done = true;
    if (ram_thread.joinable()) ram_thread.join();
    if (em) em->stop();
    r.rep = mem.report();
    r.settle_ms = settle.load();
    return r;
}

void emit_result(const char* type, const MemoryOptions& mo, const DbParams& prm, const DbResult& r) {
    char hex[32];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(r.checksum));
    const auto& rep = r.rep;
    Json j;
    j.str("type", type).str("mode", mem_mode_name(mo.mode));
    if (!prm.label.empty()) j.str("label", prm.label);
    j.num("total_ms", r.total).num("load_ms", r.ms[0]).num("orders_ms", r.ms[1]).num("report_ms", r.ms[2]);
    j.num("restock_ms", r.ms[3]).num("verify_ms", r.ms[4]);
    j.num("avg_ram", rep.avg_ram_bytes).num("peak_ram", rep.peak_ram_bytes)
        .integer("data_bytes", prm.records * sizeof(Product));
    j.integer("cap_bytes", mo.ram_cap_bytes).integer("limit_bytes", rep.limit_bytes);
    j.integer("faults", rep.major_faults).integer("minor", rep.minor_faults).integer("prefetched", rep.prefetched);
    j.integer("evictions", rep.evictions).integer("grows", rep.tune_grows).integer("shrinks", rep.tune_shrinks);
    j.num("settle_ms", r.settle_ms);
    j.boolean("engaged", rep.engaged).integer("cap_changes", rep.cap_changes).integer("free_bytes", prm.free_bytes)
        .boolean("squeeze", prm.squeeze).integer("rejects", rep.tune_rejects);
    j.integer("syscalls", rep.syscalls).num("fault_ms", rep.fault_ms).str("checksum", hex);
    j.num("report_total", r.report_total);
    Out::get().line(j.done());
    std::fprintf(stderr, "productdb [%-14s]: %6.0f ms, avg RAM %5.1f MB, %7llu faults, %7llu syscalls, checksum %s\n",
                 prm.label.empty() ? mem_mode_name(mo.mode) : prm.label.c_str(), r.total,
                 rep.avg_ram_bytes / 1048576.0, static_cast<unsigned long long>(rep.major_faults),
                 static_cast<unsigned long long>(rep.syscalls), hex);
}

}  // namespace

int productdb_main(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) continue;
        std::string v = (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) ? argv[++i] : "1";
        a.kv[k.substr(2)] = v;
    }
    MemoryOptions mo;
    DbParams prm;
    if (!parse_mem_mode(a.get("pageforge", "auto"), mo.mode)) {
        std::fprintf(stderr,
                     "usage: productdb [--pageforge auto|off] [--free-mb MB] [--squeeze] [--records N] "
                     "[--orders N] [--cold PCT] [--compare] [--ladder --ram MB]\n");
        return 2;
    }
    prm.records = static_cast<std::size_t>(std::max(1000LL, a.num("records", 1000000)));
    prm.orders = static_cast<std::uint64_t>(std::max(0LL, a.num("orders", 1000000)));
    prm.cold_pct = static_cast<int>(std::min(100LL, std::max(0LL, a.num("cold", 10))));
    prm.interval = static_cast<int>(std::max(10LL, a.num("interval", 50)));
    prm.map = a.num("map", 1) != 0;
    mo.bytes = prm.records * sizeof(Product);
    mo.ram_cap_bytes = static_cast<std::size_t>(std::max(1LL, a.num("ram", 16))) * 1024 * 1024;
    if (!parse_policy(a.get("policy", "clock"), mo.policy)) return 2;
    if (a.has("compress")) mo.compress = a.num("compress", 1) != 0;
    prm.free_bytes = static_cast<std::size_t>(std::max(0LL, a.num("free-mb", 0))) * 1024 * 1024;
    prm.squeeze = a.has("squeeze") && prm.free_bytes > 0;

    Out::get().line(Json().str("type", "db_start").str("mode", mem_mode_name(mo.mode)).integer("records", prm.records)
                        .integer("orders", prm.orders).integer("cold_pct", prm.cold_pct)
                        .integer("data_bytes", mo.bytes).integer("cap_bytes", mo.ram_cap_bytes)
                        .integer("page_size", page_size()).integer("free_bytes", prm.free_bytes)
                        .boolean("squeeze", prm.squeeze).str("run", a.has("ladder") ? "ladder"
                                                                    : a.has("compare") ? "compare" : "single").done());

    if (a.has("ladder")) {
        // The optimization ladder: same program, same RAM cap, one change per step.
        struct Step { const char* label; int batch, skip, pre, tune; MemMode mode; };
        const Step steps[] = {
            {"off (baseline)", 0, 0, 0, 0, MemMode::Off},
            {"v1 pager", 1, 0, 0, 0, MemMode::Fixed},
            {"+ batch evict", 16, 0, 0, 0, MemMode::Fixed},
            {"+ skip raw", 16, 1, 0, 0, MemMode::Fixed},
            {"+ prefetch", 16, 1, 1, 0, MemMode::Fixed},
            {"+ auto-tune", 16, 1, 1, 1, MemMode::Fixed},
        };
        prm.telemetry = false;
        for (const auto& s : steps) {
            MemoryOptions m = mo;
            m.mode = s.mode;
            m.evict_batch = static_cast<std::size_t>(s.batch);
            m.skip_incompressible = s.skip;
            m.prefetch = s.pre;
            m.auto_tune = s.tune;
            prm.label = s.label;
            DbResult r = run_db(m, prm);
            emit_result("ladder_row", m, prm, r);
        }
        Out::get().line(Json().str("type", "db_done").done());
        return 0;
    }
    if (a.has("compare")) {
        for (MemMode m : {MemMode::Off, MemMode::Auto}) {
            MemoryOptions o = mo;
            o.mode = m;
            Out::get().line(Json().str("type", "db_mode").str("mode", mem_mode_name(m)).done());
            DbResult r = run_db(o, prm);
            emit_result("db_result", o, prm, r);
        }
        Out::get().line(Json().str("type", "db_done").done());
        return 0;
    }
    DbResult r = run_db(mo, prm);
    emit_result("db_result", mo, prm, r);
    Out::get().line(Json().str("type", "db_done").done());
    return 0;
}

#ifdef PF_PRODUCTDB_MAIN
int main(int argc, char** argv) { return productdb_main(argc, argv); }
#endif

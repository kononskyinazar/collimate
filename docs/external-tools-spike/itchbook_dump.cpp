// W1 capability spike: drives groovg/itch-book through its public C++ API only and
// prints M (decoded fields) and L/R/Z (book snapshot) lines at frame cuts.
// usage: itchbook_dump FILE CUTS SYMBOLS [MLIMIT]
//   CUTS     comma-separated frame counts N (state after frames [0,N)) and/or tNS (state before the
//            first frame whose timestamp is >= NS nanoseconds since midnight); numeric cuts ascending
//   SYMBOLS  comma-separated symbols, or '*' for every symbol in the stock directory
//   MLIMIT   print M lines for frames < MLIMIT (default 0)
#include <itch/book_manager.hpp>
#include <itch/mapped_file.hpp>
#include <itch/parser.hpp>

#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using U64 = unsigned long long;

std::uint32_t pack(const itch::wire::Alpha<4>& a) {
    return std::uint32_t(std::uint8_t(a.raw[0])) << 24 | std::uint32_t(std::uint8_t(a.raw[1])) << 16 |
           std::uint32_t(std::uint8_t(a.raw[2])) << 8 | std::uint8_t(a.raw[3]);
}

struct Dumper {
    itch::BookManager<> mgr;
    std::unordered_map<std::uint64_t, std::uint32_t> mpid;  // adapter-side: the book does not keep MPIDs
    std::uint64_t frame = 0, mlimit = 0;

    void m(char tag, const itch::Header& h) const {
        std::printf("M\t%llu\t%c\t%u\t%u\t%llu", (U64)frame, tag, h.locate, h.tracking, (U64)h.timestamp);
    }
    bool want() const { return frame < mlimit; }

    void on_stock_directory(const itch::StockDirectory& s) { mgr.on_stock_directory(s); }
    void on_trading_action(const itch::TradingAction& s) { mgr.on_trading_action(s); }
    void on_add(const itch::AddOrder& a) {
        if (want()) {
            m(a.attributed ? 'F' : 'A', a.hdr);
            std::printf("\t%llu\t%c\t%u\t%lld\t%.*s\n", (U64)a.ref, (char)a.side, a.shares,
                        (long long)a.price.raw(), 8, a.stock.raw.data());
        }
        if (a.attributed) mpid[a.ref] = pack(a.mpid); else mpid.erase(a.ref);
        mgr.on_add(a);
    }
    void on_execute(const itch::OrderExecuted& e) {
        if (want()) { m('E', e.hdr); std::printf("\t%llu\t%u\t%llu\n", (U64)e.ref, e.shares, (U64)e.match); }
        mgr.on_execute(e);
    }
    void on_execute_price(const itch::OrderExecutedPrice& e) {
        if (want()) {
            m('C', e.hdr);
            std::printf("\t%llu\t%u\t%llu\t%c\t%lld\n", (U64)e.ref, e.shares, (U64)e.match,
                        e.printable ? 'Y' : 'N', (long long)e.price.raw());
        }
        mgr.on_execute_price(e);
    }
    void on_cancel(const itch::OrderCancel& c) {
        if (want()) { m('X', c.hdr); std::printf("\t%llu\t%u\n", (U64)c.ref, c.shares); }
        mgr.on_cancel(c);
    }
    void on_delete(const itch::OrderDelete& d) {
        if (want()) { m('D', d.hdr); std::printf("\t%llu\n", (U64)d.ref); }
        mgr.on_delete(d);
    }
    void on_replace(const itch::OrderReplace& u) {
        if (want()) {
            m('U', u.hdr);
            std::printf("\t%llu\t%llu\t%u\t%lld\n", (U64)u.old_ref, (U64)u.new_ref, u.shares,
                        (long long)u.price.raw());
        }
        if (auto it = mpid.find(u.old_ref); it != mpid.end()) mpid[u.new_ref] = it->second;
        else mpid.erase(u.new_ref);
        mgr.on_replace(u);
    }

    void snapshot(const std::set<std::string>& syms, bool all) const {
        for (std::size_t loc = 0; loc < mgr.book_count(); ++loc) {
            const std::string sym{mgr.symbol(std::uint16_t(loc)).view()};
            if (sym.empty() || (!all && !syms.count(sym))) continue;
            const itch::Book<>* b = mgr.book(std::uint16_t(loc));
            std::uint64_t levels = 0, live = 0;
            for (const bool buy : {true, false}) {
                const auto& side = b->side(buy);
                levels += side.size();
                for (std::size_t i = side.size(); i-- > 0;) {  // best level first
                    const itch::Level& lv = b->level(side[i].level);
                    const long long px = buy ? lv.key : -lv.key;
                    live += lv.orders;
                    std::printf("L\t%llu\t%zu\t%c\t%lld\t%llu\t%u\n", (U64)frame, loc, buy ? 'B' : 'S', px,
                                (U64)lv.shares, lv.orders);
                    std::uint64_t rank = 0;
                    for (std::uint64_t r = lv.head; r != itch::kNilRef; ++rank) {
                        const itch::Order* o = mgr.orders().find(r);
                        auto it = mpid.find(r);
                        char hex[9] = "-";
                        if (it != mpid.end()) std::snprintf(hex, sizeof hex, "%08x", it->second);
                        std::printf("R\t%llu\t%zu\t%c\t%lld\t%llu\t%llu\t%u\t%s\n", (U64)frame, loc,
                                    buy ? 'B' : 'S', px, (U64)rank, (U64)r, o->qty, hex);
                        r = o->next;
                    }
                }
            }
            std::printf("Z\t%llu\t%zu\t%llu\t%llu\n", (U64)frame, loc, (U64)levels, (U64)live);
        }
    }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: itchbook_dump FILE CUTS SYMBOLS [MLIMIT]\n"); return 2; }
    itch::MappedFile file(argv[1]);
    std::vector<std::uint64_t> cuts, tcuts;
    { std::stringstream ss(argv[2]); std::string t;
      while (std::getline(ss, t, ',')) (t[0] == 't' ? tcuts : cuts).push_back(std::stoull(t[0] == 't' ? t.substr(1) : t)); }
    std::set<std::string> syms; bool all = false;
    { std::stringstream ss(argv[3]); std::string t; while (std::getline(ss, t, ',')) { if (t == "*") all = true; else syms.insert(t); } }
    Dumper d;
    d.mlimit = argc > 4 ? std::stoull(argv[4]) : 0;
    const auto bytes = file.bytes();
    std::size_t pos = 0, ci = 0, ti = 0;
    std::uint64_t unknown = 0;
    for (;; ++d.frame) {
        while (ci < cuts.size() && cuts[ci] == d.frame) { d.snapshot(syms, all); ++ci; }
        if ((ci == cuts.size() && ti == tcuts.size()) || bytes.size() - pos < 2) break;
        const std::size_t len = (std::size_t(std::uint8_t(bytes[pos])) << 8) | std::uint8_t(bytes[pos + 1]);
        if (len == 0 || len > bytes.size() - pos - 2) break;
        if (ti < tcuts.size() && len >= 11 && itch::wire::u48(&bytes[pos + 7]) >= tcuts[ti]) {
            std::fprintf(stderr, "time cut %llu -> frame %llu\n", (U64)tcuts[ti], (U64)d.frame);
            d.snapshot(syms, all);
            ++ti;
        }
        const auto r = itch::parse(bytes.subspan(pos, 2 + len), d);
        unknown += r.unknown + r.malformed;
        pos += 2 + len;
    }
    std::fprintf(stderr, "frames=%llu unknown_or_malformed=%llu live=%llu\n", (U64)d.frame, (U64)unknown,
                 (U64)d.mgr.orders().live_orders());
    return 0;
}

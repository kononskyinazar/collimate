// W1 spike: drive groovg/itch-book via its public C++ API and print M/L/R/Z TSV lines.
// usage: itchbook_dump FILE CUTS SYMBOLS [MLIMIT]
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
    std::unordered_map<std::uint64_t, std::uint32_t> mpid;
    std::uint64_t frame = 0, mlimit = 0;

    bool emit_hdr(char tag, const itch::Header& h) const {
        if (frame >= mlimit) return false;
        std::printf("M\t%llu\t%c\t%u\t%u\t%llu", (U64)frame, tag, h.locate, h.tracking, (U64)h.timestamp);
        return true;
    }

    void on_stock_directory(const itch::StockDirectory& s) { mgr.on_stock_directory(s); }
    void on_trading_action(const itch::TradingAction& s) { mgr.on_trading_action(s); }
    void on_add(const itch::AddOrder& a) {
        if (emit_hdr(a.attributed ? 'F' : 'A', a.hdr))
            std::printf("\t%llu\t%c\t%u\t%lld\t%.*s\n", (U64)a.ref, (char)a.side, a.shares,
                        (long long)a.price.raw(), 8, a.stock.raw.data());
        if (a.attributed) mpid[a.ref] = pack(a.mpid); else mpid.erase(a.ref);
        mgr.on_add(a);
    }
    void on_execute(const itch::OrderExecuted& e) {
        if (emit_hdr('E', e.hdr)) std::printf("\t%llu\t%u\t%llu\n", (U64)e.ref, e.shares, (U64)e.match);
        mgr.on_execute(e);
    }
    void on_execute_price(const itch::OrderExecutedPrice& e) {
        if (emit_hdr('C', e.hdr))
            std::printf("\t%llu\t%u\t%llu\t%c\t%lld\n", (U64)e.ref, e.shares, (U64)e.match,
                        e.printable ? 'Y' : 'N', (long long)e.price.raw());
        mgr.on_execute_price(e);
    }
    void on_cancel(const itch::OrderCancel& c) {
        if (emit_hdr('X', c.hdr)) std::printf("\t%llu\t%u\n", (U64)c.ref, c.shares);
        mgr.on_cancel(c);
    }
    void on_delete(const itch::OrderDelete& d) {
        if (emit_hdr('D', d.hdr)) std::printf("\t%llu\n", (U64)d.ref);
        mgr.on_delete(d);
    }
    void on_replace(const itch::OrderReplace& u) {
        if (emit_hdr('U', u.hdr))
            std::printf("\t%llu\t%llu\t%u\t%lld\n", (U64)u.old_ref, (U64)u.new_ref, u.shares, (long long)u.price.raw());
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
                for (std::size_t i = side.size(); i-- > 0;) {
                    const itch::Level& lv = b->level(side[i].level);
                    const long long px = buy ? lv.key : -lv.key;
                    live += lv.orders;
                    std::printf("L\t%llu\t%zu\t%c\t%lld\t%llu\t%u\n", (U64)frame, loc, buy ? 'B' : 'S', px,
                                (U64)lv.shares, lv.orders);
                    std::uint64_t rank = 0;
                    for (std::uint64_t r = lv.head; r != itch::kNilRef; ++rank) {
                        const itch::Order* o = mgr.orders().find(r);
                        char hex[9] = "-";
                        if (auto it = mpid.find(r); it != mpid.end()) std::snprintf(hex, sizeof hex, "%08x", it->second);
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
    for (std::stringstream ss(argv[2]); ss.good();) {
        std::string t;
        if (std::getline(ss, t, ',')) (t[0] == 't' ? tcuts : cuts).push_back(std::stoull(t[0] == 't' ? t.substr(1) : t));
    }
    std::set<std::string> syms;
    bool all = false;
    for (std::stringstream ss(argv[3]); ss.good();) {
        std::string t;
        if (std::getline(ss, t, ',')) { if (t == "*") all = true; else syms.insert(t); }
    }
    Dumper d;
    d.mlimit = argc > 4 ? std::stoull(argv[4]) : 0;
    const auto bytes = file.bytes();
    std::size_t pos = 0, ci = 0, ti = 0;
    std::uint64_t unknown = 0;
    for (;; ++d.frame) {
        while (ci < cuts.size() && cuts[ci] == d.frame) d.snapshot(syms, all), ++ci;
        if ((ci == cuts.size() && ti == tcuts.size()) || bytes.size() - pos < 2) break;
        const std::size_t len = (std::size_t(std::uint8_t(bytes[pos])) << 8) | std::uint8_t(bytes[pos + 1]);
        if (len == 0 || len > bytes.size() - pos - 2) break;
        while (ti < tcuts.size() && len >= 11 && itch::wire::u48(&bytes[pos + 7]) >= tcuts[ti]) {
            std::fprintf(stderr, "time cut %llu -> frame %llu\n", (U64)tcuts[ti], (U64)d.frame);
            d.snapshot(syms, all);
            ++ti;
        }
        if (ci == cuts.size() && ti == tcuts.size()) break;
        const auto r = itch::parse(bytes.subspan(pos, 2 + len), d);
        unknown += r.unknown + r.malformed;
        pos += 2 + len;
    }
    std::fprintf(stderr, "frames=%llu unknown_or_malformed=%llu live=%llu\n", (U64)d.frame, (U64)unknown,
                 (U64)d.mgr.orders().live_orders());
}

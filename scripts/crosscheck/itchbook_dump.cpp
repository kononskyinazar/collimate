// The rows of `dump`, from the public C++ API of groovg/itch-book.
//   itchbook_dump messages FILE TAGS LIMIT     TAGS from AFECXDU
//   itchbook_dump book FILE CUTS SYMBOLS
#include <itch/book_manager.hpp>
#include <itch/mapped_file.hpp>
#include <itch/parser.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using U64 = unsigned long long;

struct Messages {
    std::string_view tags;
    U64 frame = 0;

    bool header(char tag, const itch::Header& h) const {
        if (!tags.contains(tag)) return false;
        std::printf("%llu\t%c\t%u\t%u\t%llu", frame, tag, h.locate, h.tracking, U64(h.timestamp));
        return true;
    }
    void on_add(const itch::AddOrder& a) {
        if (!header(a.attributed ? 'F' : 'A', a.hdr)) return;
        std::printf("\t%llu\t%c\t%u\t%.8s\t%lld", U64(a.ref), char(a.side), a.shares, a.stock.raw.data(), (long long)a.price.raw());
        a.attributed ? std::printf("\t%.4s\n", a.mpid.raw.data()) : std::printf("\n");
    }
    void on_execute(const itch::OrderExecuted& e) {
        if (header('E', e.hdr)) std::printf("\t%llu\t%u\t%llu\n", U64(e.ref), e.shares, U64(e.match));
    }
    void on_execute_price(const itch::OrderExecutedPrice& e) {
        if (header('C', e.hdr))
            std::printf("\t%llu\t%u\t%llu\t%c\t%lld\n", U64(e.ref), e.shares, U64(e.match), e.printable ? 'Y' : 'N', (long long)e.price.raw());
    }
    void on_cancel(const itch::OrderCancel& c) {
        if (header('X', c.hdr)) std::printf("\t%llu\t%u\n", U64(c.ref), c.shares);
    }
    void on_delete(const itch::OrderDelete& d) {
        if (header('D', d.hdr)) std::printf("\t%llu\n", U64(d.ref));
    }
    void on_replace(const itch::OrderReplace& u) {
        if (header('U', u.hdr))
            std::printf("\t%llu\t%llu\t%u\t%lld\n", U64(u.old_ref), U64(u.new_ref), u.shares, (long long)u.price.raw());
    }
};

void snapshot(const itch::BookManager<>& mgr, const std::set<std::string>& symbols, U64 frame) {
    std::vector<std::pair<U64, U64>> orders;
    for (std::size_t loc = 0; loc < mgr.book_count(); ++loc) {
        const std::string name{mgr.symbol(std::uint16_t(loc)).view()};
        if (name.empty() || (!symbols.contains("*") && !symbols.contains(name))) continue;
        const itch::Book<>* book = mgr.book(std::uint16_t(loc));
        U64 levels = 0, live = 0;
        for (const bool buy : {true, false}) {
            const auto& side = book->side(buy);
            for (std::size_t i = side.size(); i-- > 0;) {
                const itch::Level& level = book->level(side[i].level);
                const long long price = buy ? level.key : -level.key;
                const char letter = buy ? 'B' : 'S';
                std::printf("L\t%llu\t%zu\t%c\t%lld\t%llu\t%u\n", frame, loc, letter, price, U64(level.shares), level.orders);
                // This tool queues by arrival and NASDAQ by reference (SPEC §5.2), so rank is not compared.
                orders.clear();
                for (std::uint64_t ref = level.head; ref != itch::kNilRef;) {
                    const itch::Order* o = mgr.orders().find(ref);
                    orders.emplace_back(ref, o->qty);
                    ref = o->next;
                }
                std::ranges::sort(orders);
                for (const auto& [ref, qty] : orders)
                    std::printf("R\t%llu\t%zu\t%c\t%lld\t%llu\t%llu\n", frame, loc, letter, price, ref, qty);
                ++levels;
                live += level.orders;
            }
        }
        if (levels) std::printf("Z\t%llu\t%zu\t%llu\t%llu\n", frame, loc, levels, live);
    }
}

std::vector<std::string> split(const char* list) {
    std::vector<std::string> out;
    std::stringstream in(list);
    for (std::string part; std::getline(in, part, ',');) out.push_back(part);
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string_view mode = argc == 5 ? argv[1] : "";
    if (mode != "messages" && mode != "book") return std::fputs("usage: see the top of itchbook_dump.cpp\n", stderr), 2;
    itch::MappedFile file(argv[2]);
    const auto bytes = file.bytes();

    Messages rows{argv[3]};
    itch::BookManager<> mgr;
    std::vector<U64> cuts;
    std::set<std::string> symbols;
    U64 limit = ~0ull;
    if (mode == "messages") {
        limit = std::strtoull(argv[4], nullptr, 10);
    } else {
        for (const std::string& c : split(argv[3])) cuts.push_back(std::stoull(c));
        for (const std::string& s : split(argv[4])) symbols.insert(s);
    }

    std::size_t pos = 0, cut = 0;
    for (; rows.frame < limit && bytes.size() - pos >= 13; ++rows.frame) {
        const std::size_t len = std::size_t(std::uint8_t(bytes[pos])) << 8 | std::uint8_t(bytes[pos + 1]);
        if (len < 11 || len > bytes.size() - pos - 2) return 1;
        const auto frame = bytes.subspan(pos, 2 + len);
        if (mode == "book") {
            for (; cut < cuts.size() && itch::wire::u48(&bytes[pos + 7]) >= cuts[cut]; ++cut) snapshot(mgr, symbols, rows.frame);
            if (cut == cuts.size()) return 0;
            itch::parse(frame, mgr);
        } else {
            itch::parse(frame, rows);
        }
        pos += 2 + len;
    }
    if (cut != cuts.size() || (rows.frame < limit && pos != bytes.size())) return 1;
}

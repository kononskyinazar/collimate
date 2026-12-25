// Each fault alone rejects a trial, for its own reason.
#include <string_view>

#include "check.hpp"
#include "collimate/measure.hpp"

using namespace collimate;

namespace {

bool rejects(std::string_view why, auto&& damage) {
  Trial t{.measured = true, .complete = true, .correct = true, .used = {.minor_faults = 9}, .forbidden_allocations = 0};
  CHECK(!t.rejected());
  damage(t);
  return t.rejected() && t.rejected() == why;
}

}  // namespace

int main() {
  CHECK(rejects("no measurement", [](Trial& t) { t.measured = false; }));
  CHECK(rejects("incomplete", [](Trial& t) { t.complete = false; }));
  CHECK(rejects("read from disk", [](Trial& t) { t.used.major_faults = 1; }));
  CHECK(rejects("read from disk", [](Trial& t) { t.used.pageins = 1; }));
  CHECK(rejects("read from disk", [](Trial& t) { t.used.disk_read_bytes = 1; }));
  CHECK(rejects("allocated", [](Trial& t) { t.forbidden_allocations = 1; }));
  CHECK(rejects("wrong result", [](Trial& t) { t.correct = false; }));
  CHECK(milli(5, 4) == "1.250");
  CHECK(milli(1, 0) == "n/a");
}

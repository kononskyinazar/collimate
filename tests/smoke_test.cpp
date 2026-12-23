#include "check.hpp"
#include <collimate/types.hpp>

int main() {
  CHECK_EQ(static_cast<int>(collimate::Side::Ask), 1);
}

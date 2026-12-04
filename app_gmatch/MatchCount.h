#pragma once
#include <limits>

namespace match_count {
// Preserve an overflowing intermediate factor until every independent
// branch has contributed. A later zero factor makes the product zero.
struct Count {
  unsigned long long value;
  bool overflow;
  Count(unsigned long long n = 0, bool over = false) : value(n), overflow(over) {}
  bool zero() const { return value == 0 && !overflow; }
};
inline Count product(Count a, Count b) {
  if (a.zero() || b.zero()) return 0;
  if (a.overflow || b.overflow || (b.value > 1 && a.value > std::numeric_limits<unsigned long long>::max() / b.value))
    return Count(0, true);
  return a.value * b.value;
}
inline void sum(Count &total, Count term) {
  if (total.overflow) return;
  if (term.overflow || term.value > std::numeric_limits<unsigned long long>::max() - total.value)
    total = Count(0, true);
  else total.value += term.value;
}
}

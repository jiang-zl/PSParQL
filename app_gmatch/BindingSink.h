#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace binding_rows {
using Size = unsigned long long;
enum Error { Success, CountOverflow, StorageFailed };
struct Selection {
  std::vector<int> columns;
  bool distinct = false, limited = false, emit = true;
  Size offset = 0, limit = 0;
};

struct CloseFile {
  void operator()(FILE *file) const { std::fclose(file); }
};
using File = std::unique_ptr<FILE, CloseFile>;

// Exact membership for bounded DISTINCT after the in-memory set fills.
// Bucket heads have a fixed size. Collisions follow on-disk links and compare
// the entire projected row. Only observed keys are written, regardless of LIMIT.
class DiskKeys {
  struct Entry { off_t next; size_t hash, length; };
  File file;
  std::vector<off_t> heads;

  void append(size_t bucket, size_t hash, const std::string &key) {
    const off_t at = ftello(file.get());
    const Entry entry{heads[bucket], hash, key.size()};
    if (at < 0 || std::fwrite(&entry, sizeof(entry), 1, file.get()) != 1 ||
        std::fwrite(key.data(), 1, key.size(), file.get()) != key.size()) throw StorageFailed;
    heads[bucket] = at;
  }
  bool equal_bytes(const std::string &key) {
    char buffer[4096];
    for (size_t pos = 0; pos < key.size();) {
      const size_t n = std::min(sizeof(buffer), key.size() - pos);
      if (std::fread(buffer, 1, n, file.get()) != n) throw StorageFailed;
      if (std::memcmp(buffer, key.data() + pos, n)) return false;
      pos += n;
    }
    return true;
  }
public:
  explicit DiskKeys(const std::unordered_set<std::string> &previous)
      : file(std::tmpfile()), heads(65536, -1) {
    if (!file) throw StorageFailed;
    for (const auto &key : previous) {
      const size_t hash = std::hash<std::string>{}(key);
      append(hash % heads.size(), hash, key);
    }
  }
  bool insert(const std::string &key) {
    const size_t hash = std::hash<std::string>{}(key), bucket = hash % heads.size();
    for (off_t at = heads[bucket]; at >= 0;) {
      Entry entry;
      if (fseeko(file.get(), at, SEEK_SET) || std::fread(&entry, sizeof(entry), 1, file.get()) != 1)
        throw StorageFailed;
      if (hash == entry.hash && key.size() == entry.length && equal_bytes(key)) return false;
      at = entry.next;
    }
    if (fseeko(file.get(), 0, SEEK_END)) throw StorageFailed;
    append(bucket, hash, key);
    return true;
  }
};

class Sink;
// A resident process handles one request at a time. The serving thread sets
// this before starting any compers and clears it after joining them.
static Sink *current = nullptr;

class Sink {
  std::mutex mutex;
  std::atomic<bool> stop{false};
  const bool distinct;
  bool capped = false, track_unique = false;
  Size cap = 0, batch_size = 1024;
  size_t projected_depth = 0, key_bytes = 0;
  std::unordered_set<std::string> seen;
  std::unique_ptr<DiskKeys> disk_keys;
  std::vector<int> slots;
  File spool;
  Size count = 0;
  Error error = Success;

  void append(const char *data, size_t length, Size rows) {
    const Size take = capped ? std::min(rows, cap - count) : rows;
    if (spool && take < rows) {
      const char *end = data;
      for (Size i = 0; i < take; ++i)
        end = static_cast<const char *>(std::memchr(end, '\n', data + length - end)) + 1;
      length = end - data;
    }
    if (take > std::numeric_limits<Size>::max() - count) error = CountOverflow;
    else if (length && std::fwrite(data, 1, length, file()) != length) error = StorageFailed;
    else count += take;
    if (error || (capped && count == cap)) stop = true;
  }

  bool remember(const std::string &key) {
    if (disk_keys) return disk_keys->insert(key);
    if (seen.count(key)) return false;
    const size_t cost = sizeof(std::string) + 64 + key.size();
    if (key_bytes + cost > (2u << 20)) {
      disk_keys.reset(new DiskKeys(seen));
      std::unordered_set<std::string>().swap(seen);
      return disk_keys->insert(key);
    }
    seen.insert(key);
    key_bytes += cost;
    return true;
  }

  void append_batch(const std::string &bytes, Size rows) {
    std::lock_guard<std::mutex> lock(mutex);
    if (stopped()) return;
    size_t pos = 0;
    while (track_unique && rows) {
      const size_t end = bytes.find('\n', pos) + 1;
      try {
        if (remember(bytes.substr(pos, end - pos))) append(bytes.data() + pos, end - pos, 1);
      } catch (Error failure) {
        error = failure;
        stop = true;
      }
      if (stopped()) return;
      --rows;
      pos = end;
    }
    if (rows) append(bytes.data() + pos, bytes.size() - pos, rows);
  }

public:
  explicit Sink(const Selection &select) : distinct(select.distinct) {
    const bool constant = std::all_of(select.columns.begin(), select.columns.end(),
                                      [](int role) { return role == 0; });
    if (select.limited && !select.limit) {
      capped = true;
      stop = true;
    } else if (select.distinct && constant) {
      capped = true;
      cap = 1;
    } else if (select.limited && select.limit <= std::numeric_limits<Size>::max() - select.offset) {
      capped = true;
      cap = select.offset + select.limit;
      track_unique = distinct && cap > 1;
    }
    if (capped) batch_size = std::min(batch_size, cap);
    if (select.emit || select.distinct) {
      spool.reset(std::tmpfile());
      if (!spool) {
        error = StorageFailed;
        stop = true;
      }
    }
    slots = select.columns;
    current = this;
  }
  ~Sink() { current = nullptr; }

  template<class Levels> void order_projection(Levels &levels) const {
    if (!distinct) return;
    std::unordered_set<int> projected(slots.begin(), slots.end());
    for (auto &level : levels)
      std::stable_partition(level.begin(), level.end(), [&](const typename Levels::value_type::value_type &v) {
        return v.id < 0 && projected.count(v.id);
      });
  }
  template<class Plan> void set_plan(const Plan &roles) {
    if (!spool) return;
    std::map<int, int> positions;
    for (size_t i = 0; i < roles.size(); ++i) positions[roles[i].id] = i;
    for (int &role : slots) {
      role = role ? positions.at(role) : -1;
      projected_depth = std::max(projected_depth, static_cast<size_t>(role + 1));
    }
  }
  bool stopped() const { return stop.load(std::memory_order_relaxed); }
  Size size() const { return count; }
  FILE *file() const { return spool.get(); }
  Error finish() {
    if (spool && (std::fflush(spool.get()) || fseeko(spool.get(), 0, SEEK_SET)))
      error = StorageFailed;
    return error;
  }

  // One buffer per active task. Taking the mutex once per batch keeps normal
  // enumeration local to each comper. Prefix truncation also enforces the
  // rank-wide cap when multiple compers reach it concurrently.
  class Batch {
    Sink *sink;
    std::string bytes;
    Size rows = 0;
    void flush() {
      if (!rows) return;
      sink->append_batch(bytes, rows);
      bytes.clear();
      rows = 0;
    }
  public:
    explicit Batch(Sink *target) : sink(target) {}
    ~Batch() { flush(); }
    bool stopped() const { return sink->stopped(); }
    bool only_needs_witness(size_t depth) const { return sink->distinct && depth >= sink->projected_depth; }
    void add(const std::vector<int> &binding) {
      if (sink->spool) {
        for (size_t col = 0; col < sink->slots.size(); ++col) {
          if (col) bytes += ' ';
          const int slot = sink->slots[col];
          bytes += slot < 0 ? "-1" : std::to_string(binding[slot]);
        }
        bytes += '\n';
      }
      if (++rows >= sink->batch_size || bytes.size() >= 65536) flush();
    }
  };
};
} // namespace binding_rows

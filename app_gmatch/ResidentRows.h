#pragma once

#include "BindingSink.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <mpi.h>

namespace binding_rows {
inline File temporary_file() {
  File file(std::tmpfile());
  if (!file) throw StorageFailed;
  return file;
}
inline void seek(FILE *file, off_t pos, int whence = SEEK_SET) {
  if (fseeko(file, pos, whence)) throw StorageFailed;
}
inline off_t position(FILE *file) {
  off_t pos = ftello(file);
  if (pos < 0) throw StorageFailed;
  return pos;
}
inline void write_bytes(FILE *file, const char *data, size_t length) {
  if (std::fwrite(data, 1, length, file) != length) throw StorageFailed;
}

class Lines {
  FILE *file;
  char *buffer = nullptr;
  size_t capacity = 0, length = 0;
public:
  explicit Lines(FILE *in) : file(in) {}
  ~Lines() { std::free(buffer); }
  bool next() {
    const ssize_t n = ::getline(&buffer, &capacity, file);
    if (n < 0 && std::feof(file) && !std::ferror(file)) return false;
    if (n <= 0 || buffer[n - 1] != '\n') throw StorageFailed;
    length = n;
    return true;
  }
  const char *data() const { return buffer; }
  size_t size() const { return length; }
};

inline File merge_unique(File a, File b) {
  File output = temporary_file();
  Lines first(a.get()), second(b.get());
  bool left = first.next(), right = second.next();
  while (left || right) {
    const int order = !right ? -1 : !left ? 1 : std::strcmp(first.data(), second.data());
    const auto &row = order <= 0 ? first : second;
    write_bytes(output.get(), row.data(), row.size());
    if (order <= 0) left = first.next();
    if (order >= 0) right = second.next();
  }
  seek(output.get(), 0);
  return output;
}

// Sort at most one chunk of projected rows in memory. Each occupied slot
// represents 2^i chunks. Merging equal-size runs bounds open files and keeps
// the projected-row comparison identical within and across MPI ranks.
inline File distinct_rows(File input) {
  constexpr size_t chunk_bytes = 2u << 20;
  std::vector<File> runs;
  Lines lines(input.get());
  for (;;) {
    std::vector<std::string> chunk;
    size_t bytes = 0;
    while (bytes < chunk_bytes && lines.next()) {
      chunk.emplace_back(lines.data(), lines.size());
      bytes += lines.size() + sizeof(std::string);
    }
    if (chunk.empty()) break;
    std::sort(chunk.begin(), chunk.end());
    File run = temporary_file();
    auto unique_end = std::unique(chunk.begin(), chunk.end());
    for (auto it = chunk.begin(); it != unique_end; ++it)
      write_bytes(run.get(), it->data(), it->size());
    seek(run.get(), 0);
    size_t i = 0;
    while (i < runs.size() && runs[i]) {
      run = merge_unique(std::move(runs[i]), std::move(run));
      ++i;
    }
    if (i == runs.size()) runs.emplace_back();
    runs[i] = std::move(run);
  }
  File result;
  for (auto &run : runs) if (run)
    result = result ? merge_unique(std::move(result), std::move(run)) : std::move(run);
  return result ? std::move(result) : std::move(input); // Empty input is already at byte zero.
}

constexpr int row_channel = 207;
using Block = std::array<char, 65536>;

// A zero-length message closes each source. Even after a spool failure the
// master drains the remaining messages and every rank reaches the reduction.
inline File gather(FILE *local, int &error) {
  File merged;
  Block block;
  if (_my_rank == MASTER_RANK) {
    merged.reset(std::tmpfile());
    if (!merged) error = StorageFailed;
  }
  auto append = [&](size_t n) {
    if (!error && std::fwrite(block.data(), 1, n, merged.get()) != n) error = StorageFailed;
  };
  while (size_t n = std::fread(block.data(), 1, block.size(), local)) {
    if (_my_rank == MASTER_RANK) append(n);
    else MPI_Ssend(block.data(), n, MPI_CHAR, MASTER_RANK, row_channel, MPI_COMM_WORLD);
  }
  if (std::ferror(local)) error = StorageFailed;
  if (_my_rank != MASTER_RANK) {
    MPI_Send(block.data(), 0, MPI_CHAR, MASTER_RANK, row_channel, MPI_COMM_WORLD);
  } else {
    for (int rank = 0; rank < _num_workers; ++rank) {
      if (rank == MASTER_RANK) continue;
      for (;;) {
        MPI_Status status;
        MPI_Recv(block.data(), block.size(), MPI_CHAR, rank, row_channel, MPI_COMM_WORLD, &status);
        int size;
        MPI_Get_count(&status, MPI_CHAR, &size);
        if (!size) break;
        append(size);
      }
    }
    if (!error && (std::fflush(merged.get()) || fseeko(merged.get(), 0, SEEK_SET)))
      error = StorageFailed;
  }
  MPI_Allreduce(MPI_IN_PLACE, &error, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
  return merged;
}

inline Size sliced_count(const std::vector<Size> &counts, const Selection &select) {
  Size offset = select.offset, result = 0;
  for (Size n : counts) {
    const Size skip = std::min(offset, n);
    offset -= skip;
    const Size take = select.limited ? std::min(n - skip, select.limit - result) : n - skip;
    if (take > std::numeric_limits<Size>::max() - result) throw CountOverflow;
    result += take;
  }
  return result;
}

template<class Control>
bool publish(Control &control, Sink &sink, const Selection &select, const std::string &plan) {
  int error = sink.finish();
  MPI_Allreduce(MPI_IN_PLACE, &error, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
  File rows;
  std::vector<Size> counts;
  if (!error && !select.distinct) {
    if (_my_rank == MASTER_RANK) counts.resize(_num_workers);
    Size n = sink.size();
    MPI_Gather(&n, 1, MPI_UNSIGNED_LONG_LONG, counts.data(), 1, MPI_UNSIGNED_LONG_LONG,
               MASTER_RANK, MPI_COMM_WORLD);
  }
  if (!error && sink.file()) rows = gather(sink.file(), error);
  if (_my_rank != MASTER_RANK) return true;

  bool header_sent = false;
  try {
    if (error) throw static_cast<Error>(error);
    Size n = 0;
    off_t bytes = 0;
    if (!select.distinct) n = sliced_count(counts, select);
    if (select.distinct) rows = distinct_rows(std::move(rows));
    if (rows && (select.distinct || select.offset || select.limited)) {
      Lines lines(rows.get());
      for (Size i = 0; i < select.offset && lines.next(); ++i) {}
      const off_t begin = position(rows.get());
      n = 0;
      while ((!select.limited || n < select.limit) && lines.next()) {
        if (n == std::numeric_limits<Size>::max()) throw CountOverflow;
        ++n;
      }
      bytes = position(rows.get()) - begin;
      seek(rows.get(), begin);
    } else if (rows) {
      seek(rows.get(), 0, SEEK_END);
      bytes = position(rows.get());
      seek(rows.get(), 0);
    }
    if (!control.reply(std::string(select.emit ? "ROWS " : "RESULT ") + std::to_string(n) + plan)) return false;
    if (!select.emit) return true;
    header_sent = true;
    Block block;
    while (bytes) {
      const size_t want = std::min<off_t>(bytes, block.size());
      if (std::fread(block.data(), 1, want, rows.get()) != want) throw StorageFailed;
      if (!control.write(block.data(), want)) return false;
      bytes -= want;
    }
    return control.reply("END");
  } catch (Error failure) {
    const bool sent = control.reply(failure == CountOverflow ? "ERROR COUNT_OVERFLOW" : "ERROR ROW_STORAGE_FAILED");
    // A failed frame after ROWS cannot be resumed as another response.
    return sent && !header_sent;
  }
}
} // namespace binding_rows

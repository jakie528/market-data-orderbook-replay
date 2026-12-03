#pragma once

#include <cstdint>
#include <ctime>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "book.hpp"

namespace otx {

class SnapshotWriter {
 public:
  explicit SnapshotWriter(const std::string& path);
  ~SnapshotWriter();

  bool good() const;
  size_t row_count() const;
  void flush();

  void write_snapshot(
      uint64_t ts_ns,
      const SymbolBook& book,
      const std::vector<PriceLevel>& bids,
      const std::vector<PriceLevel>& asks);

  BookBuilder::SnapshotCallback make_callback();

 private:
  void write_header();
  void append_bytes(const char* data, size_t len);
  void format_time_cached(uint64_t ts_ns, char* buf);

  std::ofstream file_;
  std::vector<char> out_buf_;
  size_t row_count_ = 0;
  time_t cached_sec_ = static_cast<time_t>(-1);
  char cached_time_prefix_[20]{};
};

}  // namespace otx

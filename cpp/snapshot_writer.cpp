#include "snapshot_writer.hpp"

#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace otx {

namespace {

constexpr size_t kOutputBufferCapacity = 4 * 1024 * 1024;

}  // namespace

SnapshotWriter::SnapshotWriter(const std::string& path) : file_(path, std::ios::binary) {
  if (file_.good()) {
    out_buf_.reserve(kOutputBufferCapacity);
    write_header();
  }
}

SnapshotWriter::~SnapshotWriter() {
  if (file_.is_open()) {
    flush();
    file_.close();
  }
}

bool SnapshotWriter::good() const { return file_.good(); }

size_t SnapshotWriter::row_count() const { return row_count_; }

void SnapshotWriter::flush() {
  if (!out_buf_.empty() && file_.is_open()) {
    file_.write(out_buf_.data(), static_cast<std::streamsize>(out_buf_.size()));
    out_buf_.clear();
  }
}

void SnapshotWriter::append_bytes(const char* data, size_t len) {
  if (out_buf_.size() + len > kOutputBufferCapacity) {
    flush();
  }
  if (len > kOutputBufferCapacity) {
    file_.write(data, static_cast<std::streamsize>(len));
  } else {
    out_buf_.insert(out_buf_.end(), data, data + len);
  }
}

void SnapshotWriter::write_header() {
  std::string header = "time,ts_ns,symbol";
  for (int i = 1; i <= 10; ++i) {
    header += ",ask" + std::to_string(i) + "_price,ask" + std::to_string(i) +
              "_qty,ask" + std::to_string(i) + "_orders";
  }
  for (int i = 1; i <= 10; ++i) {
    header += ",bid" + std::to_string(i) + "_price,bid" + std::to_string(i) +
              "_qty,bid" + std::to_string(i) + "_orders";
  }
  header += ",cum_volume,cum_turnover,high_price,low_price,last_price\n";
  append_bytes(header.data(), header.size());
  flush();
}

void SnapshotWriter::format_time_cached(uint64_t ts_ns, char* buf) {
  const time_t sec = static_cast<time_t>(ts_ns / 1000000000ULL);
  const uint32_t ms = static_cast<uint32_t>((ts_ns / 1000000ULL) % 1000ULL);
  if (sec != cached_sec_) {
    struct tm tm_info{};
    gmtime_r(&sec, &tm_info);
    strftime(cached_time_prefix_, sizeof(cached_time_prefix_), "%Y%m%d %H:%M:%S", &tm_info);
    cached_sec_ = sec;
  }
  std::memcpy(buf, cached_time_prefix_, 17);
  buf[17] = '.';
  buf[18] = static_cast<char>('0' + (ms / 100));
  buf[19] = static_cast<char>('0' + ((ms / 10) % 10));
  buf[20] = static_cast<char>('0' + (ms % 10));
}

void SnapshotWriter::write_snapshot(
    uint64_t ts_ns,
    const SymbolBook& book,
    const std::vector<PriceLevel>& bids,
    const std::vector<PriceLevel>& asks) {
  char line[1024];
  char* p = line;
  char* const end = line + sizeof(line);

  format_time_cached(ts_ns, p);
  p += 21;
  *p++ = ',';
  p = std::to_chars(p, end, ts_ns).ptr;
  *p++ = ',';
  if (!book.symbol.empty()) {
    std::memcpy(p, book.symbol.data(), book.symbol.size());
    p += book.symbol.size();
  }

  for (size_t i = 0; i < 10; ++i) {
    if (i < asks.size()) {
      *p++ = ',';
      p = std::to_chars(p, end, asks[i].first).ptr;
      *p++ = ',';
      p = std::to_chars(p, end, asks[i].second.first).ptr;
      *p++ = ',';
      p = std::to_chars(p, end, asks[i].second.second).ptr;
    } else {
      *p++ = ',';
      *p++ = ',';
      *p++ = ',';
    }
  }

  for (size_t i = 0; i < 10; ++i) {
    if (i < bids.size()) {
      *p++ = ',';
      p = std::to_chars(p, end, bids[i].first).ptr;
      *p++ = ',';
      p = std::to_chars(p, end, bids[i].second.first).ptr;
      *p++ = ',';
      p = std::to_chars(p, end, bids[i].second.second).ptr;
    } else {
      *p++ = ',';
      *p++ = ',';
      *p++ = ',';
    }
  }

  *p++ = ',';
  p = std::to_chars(p, end, book.cum_volume).ptr;
  *p++ = ',';
  p = std::to_chars(p, end, book.cum_turnover).ptr;

  *p++ = ',';
  if (book.has_trade || book.high_price != 0) {
    p = std::to_chars(p, end, book.high_price).ptr;
  }
  *p++ = ',';
  if (book.has_trade || book.low_price != 0) {
    p = std::to_chars(p, end, book.low_price).ptr;
  }
  *p++ = ',';
  if (book.has_trade || book.last_price != 0) {
    p = std::to_chars(p, end, book.last_price).ptr;
  }
  *p++ = '\n';

  append_bytes(line, static_cast<size_t>(p - line));
  ++row_count_;
}

BookBuilder::SnapshotCallback SnapshotWriter::make_callback() {
  return [this](uint64_t ts_ns, const SymbolBook& book,
                const std::vector<PriceLevel>& bids,
                const std::vector<PriceLevel>& asks) {
    write_snapshot(ts_ns, book, bids, asks);
  };
}

}  // namespace otx

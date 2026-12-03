#include "pcap.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace otx {

namespace {

constexpr uint32_t kPcapMagicUsec = 0xA1B2C3D4u;
constexpr uint32_t kPcapMagicNsec = 0xA1B23C4Du;
constexpr uint32_t kMaxSnapLen = 262144u;
constexpr size_t kChunkBufferSize = 4 * 1024 * 1024;

template <typename T>
T read_le(const uint8_t* ptr) {
  T value{};
  std::memcpy(&value, ptr, sizeof(T));
  return value;
}

}  // namespace

PcapReader::PcapReader(const std::string& path) : file_(path, std::ios::binary) {
  if (!file_.good()) {
    return;
  }

  std::array<uint8_t, 24> global_header{};
  file_.read(reinterpret_cast<char*>(global_header.data()), global_header.size());
  if (!file_.good() || file_.gcount() != static_cast<std::streamsize>(global_header.size())) {
    return;
  }

  const uint32_t magic = read_le<uint32_t>(global_header.data());
  if (magic == kPcapMagicUsec) {
    ns_precision_ = false;
  } else if (magic == kPcapMagicNsec) {
    ns_precision_ = true;
  } else {
    return;
  }

  const uint32_t link_type = read_le<uint32_t>(global_header.data() + 20);
  if (link_type != 1u && link_type != 0u) {
    return;
  }

  chunk_buf_.resize(kChunkBufferSize);
  valid_ = true;
}

bool PcapReader::good() const { return valid_; }

bool PcapReader::ensure_bytes(size_t needed) {
  const size_t avail = buf_len_ - buf_pos_;
  if (avail >= needed) {
    return true;
  }
  if (eof_reached_) {
    return false;
  }

  if (avail > 0 && buf_pos_ > 0) {
    std::memmove(chunk_buf_.data(), chunk_buf_.data() + buf_pos_, avail);
  }
  buf_pos_ = 0;
  buf_len_ = avail;

  if (needed > chunk_buf_.size()) {
    chunk_buf_.resize(needed);
  }

  while (buf_len_ < needed && !eof_reached_) {
    const size_t to_read = chunk_buf_.size() - buf_len_;
    file_.read(reinterpret_cast<char*>(chunk_buf_.data() + buf_len_),
               static_cast<std::streamsize>(to_read));
    const std::streamsize got = file_.gcount();
    if (got > 0) {
      buf_len_ += static_cast<size_t>(got);
    }
    if (file_.eof() || file_.fail() || got == 0) {
      eof_reached_ = true;
    }
  }

  return buf_len_ >= needed;
}

bool PcapReader::next_view(uint64_t& capture_ts_ns, uint32_t& orig_len,
                           const uint8_t*& data, uint32_t& incl_len) {
  if (!valid_ || !ensure_bytes(16)) {
    return false;
  }

  const uint8_t* hdr = chunk_buf_.data() + buf_pos_;
  const uint32_t ts_sec = read_le<uint32_t>(hdr);
  const uint32_t ts_subsec = read_le<uint32_t>(hdr + 4);
  incl_len = read_le<uint32_t>(hdr + 8);
  orig_len = read_le<uint32_t>(hdr + 12);

  if (incl_len > kMaxSnapLen) {
    valid_ = false;
    return false;
  }

  if (!ensure_bytes(16 + static_cast<size_t>(incl_len))) {
    return false;
  }

  buf_pos_ += 16;
  data = chunk_buf_.data() + buf_pos_;
  buf_pos_ += incl_len;

  const uint64_t subsec_scale = ns_precision_ ? 1ULL : 1000ULL;
  capture_ts_ns = static_cast<uint64_t>(ts_sec) * 1000000000ULL +
                  static_cast<uint64_t>(ts_subsec) * subsec_scale;
  return true;
}

bool PcapReader::next(PcapRecord& record) {
  const uint8_t* data = nullptr;
  uint32_t incl_len = 0;
  if (!next_view(record.capture_ts_ns, record.orig_len, data, incl_len)) {
    return false;
  }
  record.data.assign(data, data + incl_len);
  return true;
}

}  // namespace otx

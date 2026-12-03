#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace otx {

struct PcapRecord {
  uint64_t capture_ts_ns = 0;
  uint32_t orig_len = 0;
  std::vector<uint8_t> data;
};

class PcapReader {
 public:
  explicit PcapReader(const std::string& path);

  bool good() const;
  bool next(PcapRecord& record);
  bool next_view(uint64_t& capture_ts_ns, uint32_t& orig_len, const uint8_t*& data, uint32_t& incl_len);

 private:
  bool ensure_bytes(size_t needed);

  std::ifstream file_;
  std::vector<uint8_t> chunk_buf_;
  size_t buf_pos_ = 0;
  size_t buf_len_ = 0;
  bool valid_ = false;
  bool ns_precision_ = false;
  bool eof_reached_ = false;
};

}  // namespace otx

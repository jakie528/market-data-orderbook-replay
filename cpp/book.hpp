#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "protocol.hpp"

namespace otx {

struct OrderState {
  uint64_t order_id = 0;
  std::string symbol;
  Side side = Side::kUnknown;
  int64_t price = 0;
  uint32_t qty = 0;
};

using PriceLevel = std::pair<int64_t, std::pair<uint64_t, uint64_t>>;

struct SymbolBook {
  std::string symbol;
  std::unordered_map<uint64_t, OrderState> orders;
  std::map<int64_t, std::pair<uint64_t, uint64_t>, std::greater<int64_t>> bids;
  std::map<int64_t, std::pair<uint64_t, uint64_t>> asks;
  uint64_t cum_volume = 0;
  uint64_t cum_turnover = 0;
  int64_t high_price = 0;
  int64_t low_price = 0;
  int64_t last_price = 0;
  bool has_trade = false;
};

class BookBuilder {
 public:
  using SnapshotCallback = std::function<void(
      uint64_t ts_ns, const SymbolBook& book,
      const std::vector<PriceLevel>& bids,
      const std::vector<PriceLevel>& asks)>;

  BookBuilder();
  ~BookBuilder();

  // Synchronous packet handler (deduplicates + handles local intra-channel reordering).
  void handle_packet(const DecodedPacket& packet);

  // Batch replay ingestion handler (deduplicates + buffers for global cross-channel flush).
  void ingest_packet(const DecodedPacket& packet);

  // Flushes any buffered packets in causal per-channel sequence & cross-channel timestamp order.
  void flush();

  void set_snapshot_callback(SnapshotCallback callback);

 private:
  struct SequencedMessage {
    uint32_t sequence = 0;
    MdMessage message;
  };

  struct ChannelState {
    bool tracker_initialized = false;
    uint32_t base_seq = 0;
    std::vector<uint64_t> seen_bits;
    std::unordered_set<uint32_t> fallback_seen;

    bool direct_initialized = false;
    uint32_t expected_seq = 0;
    std::map<uint32_t, MdMessage> pending_direct;

    std::vector<SequencedMessage> batch_messages;

    bool mark_seen_if_new(uint32_t seq);
  };

  // Returns true if the message materially changed book or cumulative state.
  bool apply_message(const MdMessage& message, SymbolBook*& out_book);
  void apply_and_emit(const MdMessage& message);
  void emit_snapshot(uint64_t ts_ns, const SymbolBook& book);

  std::unordered_map<uint16_t, ChannelState> channel_states_;
  std::unordered_map<std::string, SymbolBook> books_;
  SnapshotCallback snapshot_callback_;
  std::vector<PriceLevel> bid_scratch_;
  std::vector<PriceLevel> ask_scratch_;
};

}  // namespace otx

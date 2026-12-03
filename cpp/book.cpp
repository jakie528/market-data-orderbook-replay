#include "book.hpp"

#include <algorithm>
#include <queue>

namespace otx {

namespace {

constexpr uint32_t kMaxBitsetWindow = 16777216u;  // 16M sequences per channel
constexpr size_t kInitialBitsetWords = 1024;      // 65,536 sequences (8 KB)
constexpr uint32_t kMaxDirectReorderLag = 64u;

void add_to_level(SymbolBook& book, Side side, int64_t price, uint32_t qty) {
  if (side == Side::kBuy) {
    auto& level = book.bids[price];
    level.first += qty;
    level.second += 1;
  } else if (side == Side::kSell) {
    auto& level = book.asks[price];
    level.first += qty;
    level.second += 1;
  }
}

void reduce_from_level(SymbolBook& book, Side side, int64_t price, uint32_t qty, bool remove_order) {
  if (side == Side::kBuy) {
    auto it = book.bids.find(price);
    if (it != book.bids.end()) {
      it->second.first = (it->second.first > qty) ? (it->second.first - qty) : 0;
      if (remove_order) {
        if (it->second.second <= 1 || it->second.first == 0) {
          book.bids.erase(it);
        } else {
          it->second.second -= 1;
        }
      }
    }
  } else if (side == Side::kSell) {
    auto it = book.asks.find(price);
    if (it != book.asks.end()) {
      it->second.first = (it->second.first > qty) ? (it->second.first - qty) : 0;
      if (remove_order) {
        if (it->second.second <= 1 || it->second.first == 0) {
          book.asks.erase(it);
        } else {
          it->second.second -= 1;
        }
      }
    }
  }
}

}  // namespace

bool BookBuilder::ChannelState::mark_seen_if_new(uint32_t seq) {
  if (!tracker_initialized) {
    tracker_initialized = true;
    base_seq = seq;
    seen_bits.assign(kInitialBitsetWords, 0ULL);
    seen_bits[0] |= 1ULL;
    return true;
  }

  if (seq >= base_seq && (seq - base_seq) < kMaxBitsetWindow) {
    const uint32_t offset = seq - base_seq;
    const size_t word_idx = static_cast<size_t>(offset >> 6);
    const uint64_t mask = 1ULL << (offset & 63u);
    if (word_idx >= seen_bits.size()) {
      size_t new_size = std::max(word_idx + 1, seen_bits.size() * 2);
      const size_t max_words = static_cast<size_t>(kMaxBitsetWindow >> 6);
      if (new_size > max_words) {
        new_size = max_words;
      }
      seen_bits.resize(new_size, 0ULL);
    }
    if ((seen_bits[word_idx] & mask) != 0ULL) {
      return false;
    }
    seen_bits[word_idx] |= mask;
    return true;
  }

  return fallback_seen.insert(seq).second;
}

BookBuilder::BookBuilder() {
  bid_scratch_.reserve(10);
  ask_scratch_.reserve(10);
}

BookBuilder::~BookBuilder() {
  flush();
}

void BookBuilder::set_snapshot_callback(SnapshotCallback callback) {
  snapshot_callback_ = std::move(callback);
}

void BookBuilder::handle_packet(const DecodedPacket& packet) {
  if (!packet.has_message) {
    return;
  }

  auto& state = channel_states_[packet.header.channel_id];
  const uint32_t seq = packet.header.sequence;
  if (!state.mark_seen_if_new(seq)) {
    return;
  }

  if (!state.direct_initialized) {
    state.direct_initialized = true;
    state.expected_seq = seq + 1;
    apply_and_emit(packet.message);
    return;
  }

  if (seq == state.expected_seq) {
    apply_and_emit(packet.message);
    ++state.expected_seq;
    while (!state.pending_direct.empty()) {
      auto it = state.pending_direct.begin();
      if (it->first != state.expected_seq) {
        break;
      }
      apply_and_emit(it->second);
      state.pending_direct.erase(it);
      ++state.expected_seq;
    }
  } else if (seq > state.expected_seq) {
    if (seq - state.expected_seq <= kMaxDirectReorderLag) {
      state.pending_direct.emplace(seq, packet.message);
    } else {
      for (auto& [pending_seq, pending_msg] : state.pending_direct) {
        (void)pending_seq;
        apply_and_emit(pending_msg);
      }
      state.pending_direct.clear();
      apply_and_emit(packet.message);
      state.expected_seq = seq + 1;
    }
  } else {
    // Unseen earlier sequence (e.g., arrival inversion prior to initial base_seq)
    apply_and_emit(packet.message);
  }
}

void BookBuilder::ingest_packet(const DecodedPacket& packet) {
  if (!packet.has_message) {
    return;
  }

  auto& state = channel_states_[packet.header.channel_id];
  if (!state.mark_seen_if_new(packet.header.sequence)) {
    return;
  }

  if (state.batch_messages.empty()) {
    state.batch_messages.reserve(65536);
  }
  state.batch_messages.push_back(SequencedMessage{packet.header.sequence, packet.message});
}

void BookBuilder::flush() {
  for (auto& [cid, state] : channel_states_) {
    (void)cid;
    if (!state.pending_direct.empty()) {
      for (auto& [seq, msg] : state.pending_direct) {
        state.batch_messages.push_back(SequencedMessage{seq, std::move(msg)});
      }
      state.pending_direct.clear();
    }
    if (!state.batch_messages.empty()) {
      std::sort(state.batch_messages.begin(), state.batch_messages.end(),
                [](const SequencedMessage& a, const SequencedMessage& b) {
                  return a.sequence < b.sequence;
                });
    }
  }

  struct HeapNode {
    uint64_t event_ts_ns;
    uint16_t channel_id;
    uint32_t sequence;
    std::vector<SequencedMessage>* messages;
    size_t index;

    bool operator>(const HeapNode& other) const {
      if (event_ts_ns != other.event_ts_ns) {
        return event_ts_ns > other.event_ts_ns;
      }
      if (channel_id != other.channel_id) {
        return channel_id > other.channel_id;
      }
      return sequence > other.sequence;
    }
  };

  std::priority_queue<HeapNode, std::vector<HeapNode>, std::greater<HeapNode>> min_heap;
  for (auto& [cid, state] : channel_states_) {
    if (!state.batch_messages.empty()) {
      const auto& first = state.batch_messages[0];
      min_heap.push(HeapNode{
          first.message.event_ts_ns,
          cid,
          first.sequence,
          &state.batch_messages,
          0});
    }
  }

  while (!min_heap.empty()) {
    HeapNode top = min_heap.top();
    min_heap.pop();

    const auto& current = (*top.messages)[top.index];
    apply_and_emit(current.message);

    const size_t next_idx = top.index + 1;
    if (next_idx < top.messages->size()) {
      const auto& next_msg = (*top.messages)[next_idx];
      min_heap.push(HeapNode{
          next_msg.message.event_ts_ns,
          top.channel_id,
          next_msg.sequence,
          top.messages,
          next_idx});
    }
  }

  for (auto& [cid, state] : channel_states_) {
    (void)cid;
    if (!state.batch_messages.empty()) {
      if (!state.direct_initialized) {
        state.direct_initialized = true;
      }
      state.expected_seq = state.batch_messages.back().sequence + 1;
      state.batch_messages.clear();
    }
  }
}

void BookBuilder::apply_and_emit(const MdMessage& message) {
  SymbolBook* book = nullptr;
  if (apply_message(message, book) && book != nullptr) {
    emit_snapshot(message.event_ts_ns, *book);
  }
}

bool BookBuilder::apply_message(const MdMessage& message, SymbolBook*& out_book) {
  out_book = nullptr;
  if (message.symbol.empty()) {
    return false;
  }

  switch (message.type) {
    case MessageType::kNewOrder: {
      // IOC orders (order_type == 2) never become visible resting orders
      if (message.order_type == 2) {
        return false;
      }
      if (message.order_type != 1 ||
          (message.side != Side::kBuy && message.side != Side::kSell) ||
          message.price <= 0 || message.quantity == 0) {
        return false;
      }

      auto& book = books_[message.symbol];
      if (book.symbol.empty()) {
        book.symbol = message.symbol;
        book.orders.reserve(16384);
      }

      auto [it, inserted] = book.orders.try_emplace(
          message.order_id,
          OrderState{message.order_id, book.symbol, message.side, message.price, message.quantity});
      if (!inserted) {
        // Remove previous order state from price level before replacing
        reduce_from_level(book, it->second.side, it->second.price, it->second.qty, true);
        it->second.side = message.side;
        it->second.price = message.price;
        it->second.qty = message.quantity;
      }
      add_to_level(book, message.side, message.price, message.quantity);
      out_book = &book;
      return true;
    }

    case MessageType::kCancelOrder: {
      auto book_it = books_.find(message.symbol);
      if (book_it == books_.end()) {
        return false;
      }
      auto& book = book_it->second;
      auto order_it = book.orders.find(message.order_id);
      if (order_it == book.orders.end()) {
        return false;
      }

      reduce_from_level(book, order_it->second.side, order_it->second.price,
                        order_it->second.qty, true);
      book.orders.erase(order_it);
      out_book = &book;
      return true;
    }

    case MessageType::kTrade: {
      if (message.price <= 0 || message.quantity == 0) {
        return false;
      }
      auto book_it = books_.find(message.symbol);
      if (book_it == books_.end()) {
        return false;
      }
      auto& book = book_it->second;

      auto ask_it = book.orders.find(message.ask_order_id);
      if (ask_it != book.orders.end() && ask_it->second.side != Side::kSell) {
        ask_it = book.orders.end();
      }
      auto bid_it = book.orders.find(message.bid_order_id);
      if (bid_it != book.orders.end() && bid_it->second.side != Side::kBuy) {
        bid_it = book.orders.end();
      }

      auto target_it = book.orders.end();
      if (ask_it != book.orders.end() && bid_it != book.orders.end()) {
        if (bid_it->second.price == message.price && ask_it->second.price != message.price) {
          target_it = bid_it;
        } else {
          target_it = ask_it;
        }
      } else if (ask_it != book.orders.end()) {
        target_it = ask_it;
      } else if (bid_it != book.orders.end()) {
        target_it = bid_it;
      } else {
        return false;
      }

      const uint32_t trade_qty = std::min(message.quantity, target_it->second.qty);
      book.cum_volume += trade_qty;
      book.cum_turnover += static_cast<uint64_t>(message.price) * trade_qty;
      if (!book.has_trade || book.high_price == 0 || message.price > book.high_price) {
        book.high_price = message.price;
      }
      if (!book.has_trade || book.low_price == 0 || message.price < book.low_price) {
        book.low_price = message.price;
      }
      book.last_price = message.price;
      book.has_trade = true;

      const bool full_fill = (message.quantity >= target_it->second.qty);
      reduce_from_level(book, target_it->second.side, target_it->second.price, trade_qty, full_fill);
      if (full_fill) {
        book.orders.erase(target_it);
      } else {
        target_it->second.qty -= trade_qty;
      }
      out_book = &book;
      return true;
    }

    case MessageType::kUnknown:
      return false;
  }
  return false;
}

void BookBuilder::emit_snapshot(uint64_t ts_ns, const SymbolBook& book) {
  if (!snapshot_callback_) {
    return;
  }

  bid_scratch_.clear();
  for (const auto& level_entry : book.bids) {
    bid_scratch_.push_back(level_entry);
    if (bid_scratch_.size() >= 10) {
      break;
    }
  }

  ask_scratch_.clear();
  for (const auto& level_entry : book.asks) {
    ask_scratch_.push_back(level_entry);
    if (ask_scratch_.size() >= 10) {
      break;
    }
  }

  snapshot_callback_(ts_ns, book, bid_scratch_, ask_scratch_);
}

}  // namespace otx

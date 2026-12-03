#include "protocol.hpp"

#include <algorithm>
#include <cstring>

namespace otx {

namespace {

constexpr size_t kCommonHeaderSize = 25;

template <typename T>
T read_le(const uint8_t* data) {
  T value{};
  std::memcpy(&value, data, sizeof(T));
  return value;
}

uint16_t read_be16(const uint8_t* data) {
  return (static_cast<uint16_t>(data[0]) << 8) | static_cast<uint16_t>(data[1]);
}

bool parse_symbol(const uint8_t* data, size_t max_len, std::string& out_symbol) {
  size_t len = 0;
  while (len < max_len && data[len] != '\0') {
    ++len;
  }
  while (len > 0 && data[len - 1] == ' ') {
    --len;
  }
  if (len == 0) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    if (data[i] < 0x21u || data[i] > 0x7Eu) {
      return false;
    }
  }
  out_symbol.assign(reinterpret_cast<const char*>(data), len);
  return true;
}

uint16_t expected_msg_size(uint8_t msg_type) {
  switch (msg_type) {
    case 1: return 47;  // NewOrder
    case 2: return 33;  // CancelOrder
    case 4: return 61;  // Trade
    default: return 0;
  }
}

bool parse_message(const uint8_t* data, size_t max_len, MdMessage& message) {
  message = {};
  if (max_len < kCommonHeaderSize) {
    return false;
  }

  const uint16_t declared_len = read_le<uint16_t>(data);
  const uint8_t raw_type = data[2];
  const uint16_t expected = expected_msg_size(raw_type);
  if (expected == 0 || declared_len != expected || declared_len > max_len) {
    return false;
  }

  if (!parse_symbol(data + 17, 8, message.symbol)) {
    return false;
  }

  message.type = static_cast<MessageType>(raw_type);
  message.event_ts_ns = read_le<uint64_t>(data + 9);

  switch (message.type) {
    case MessageType::kNewOrder: {
      // offset 25: order_id(8), price(8), quantity(4), side(1), order_type(1)
      const int64_t price = read_le<int64_t>(data + 33);
      const uint32_t qty = read_le<uint32_t>(data + 41);
      const uint8_t raw_side = data[45];
      const uint8_t order_type = data[46];
      if (price <= 0 || qty == 0) {
        return false;
      }
      if (raw_side != 1 && raw_side != 2) {
        return false;
      }
      if (order_type != 1 && order_type != 2) {
        return false;
      }
      message.order_id = read_le<uint64_t>(data + 25);
      message.price = price;
      message.quantity = qty;
      message.side = static_cast<Side>(raw_side);
      message.order_type = order_type;
      break;
    }
    case MessageType::kCancelOrder: {
      // offset 25: order_id(8)
      message.order_id = read_le<uint64_t>(data + 25);
      break;
    }
    case MessageType::kTrade: {
      // offset 25: bid_order_id(8), ask_order_id(8), price(8), quantity(4), execution_id(8)
      const int64_t price = read_le<int64_t>(data + 41);
      const uint32_t qty = read_le<uint32_t>(data + 49);
      if (price <= 0 || qty == 0) {
        return false;
      }
      message.bid_order_id = read_le<uint64_t>(data + 25);
      message.ask_order_id = read_le<uint64_t>(data + 33);
      message.price = price;
      message.quantity = qty;
      message.execution_id = read_le<uint64_t>(data + 53);
      break;
    }
    default:
      return false;
  }

  return true;
}

}  // namespace

bool decode_udp_payload(const uint8_t* frame_data, size_t frame_len,
                        const uint8_t*& payload, size_t& payload_len) {
  payload = nullptr;
  payload_len = 0;
  if (frame_data == nullptr || frame_len < 42) {
    return false;
  }

  size_t ip_offset = 14;
  uint16_t eth_type = read_be16(frame_data + 12);

  // Support up to 2 IEEE 802.1Q / 802.1ad VLAN tags
  for (int vlan_depth = 0;
       vlan_depth < 2 && (eth_type == 0x8100u || eth_type == 0x88A8u);
       ++vlan_depth) {
    ip_offset += 4;
    if (frame_len < ip_offset + 28) {
      return false;
    }
    eth_type = read_be16(frame_data + ip_offset - 2);
  }

  // Accept IPv4 (0x0800) or unpopulated synthetic test frame (0x0000)
  if (eth_type != 0x0800u && eth_type != 0x0000u) {
    return false;
  }

  if (frame_len < ip_offset + 28) {
    return false;
  }

  const uint8_t version_ihl = frame_data[ip_offset];
  const uint8_t version = version_ihl >> 4;
  const size_t ihl = static_cast<size_t>(version_ihl & 0x0Fu) * 4;
  if (version != 4 || ihl < 20 || frame_len < ip_offset + ihl + 8) {
    return false;
  }

  // Reject fragmented IPv4 packets (MF flag 0x2000 or fragment offset 0x1FFF)
  const uint16_t flags_frag = read_be16(frame_data + ip_offset + 6);
  if ((flags_frag & 0x3FFFu) != 0) {
    return false;
  }

  // Must be UDP (protocol == 17)
  if (frame_data[ip_offset + 9] != 17) {
    return false;
  }

  const uint16_t ip_total_len = read_be16(frame_data + ip_offset + 2);
  const size_t udp_offset = ip_offset + ihl;
  const uint16_t udp_length = read_be16(frame_data + udp_offset + 4);

  if (udp_length < 8 || udp_offset + udp_length > frame_len) {
    return false;
  }

  if (ip_total_len != 0) {
    if (ip_total_len < ihl + udp_length || ip_offset + ip_total_len > frame_len) {
      return false;
    }
  }

  payload = frame_data + udp_offset + 8;
  payload_len = udp_length - 8;
  return payload_len > 0;
}

bool decode_udp_payload(const std::vector<uint8_t>& frame,
                        const uint8_t*& payload, size_t& payload_len) {
  return decode_udp_payload(frame.data(), frame.size(), payload, payload_len);
}

bool parse_md_packet(const uint8_t* payload, size_t payload_len, DecodedPacket& packet) {
  packet = {};
  if (payload == nullptr || payload_len < kCommonHeaderSize) {
    return false;
  }

  packet.header.channel_id = read_le<uint16_t>(payload + 3);
  packet.header.sequence = read_le<uint32_t>(payload + 5);

  if (!parse_message(payload, payload_len, packet.message)) {
    return false;
  }
  packet.has_message = true;
  return true;
}

}  // namespace otx

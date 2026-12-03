#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "book.hpp"
#include "pcap.hpp"
#include "protocol.hpp"
#include "snapshot_writer.hpp"

namespace {

void write16_le(uint8_t* dst, uint16_t v) { std::memcpy(dst, &v, 2); }
void write32_le(uint8_t* dst, uint32_t v) { std::memcpy(dst, &v, 4); }
void write64_le(uint8_t* dst, uint64_t v) { std::memcpy(dst, &v, 8); }
void write64s_le(uint8_t* dst, int64_t v) { std::memcpy(dst, &v, 8); }
void write16_be(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

void write_symbol(uint8_t* dst, const char* symbol) {
  std::memset(dst, 0, 8);
  const size_t n = std::min<size_t>(8, std::strlen(symbol));
  std::memcpy(dst, symbol, n);
}

// Build a valid NewOrder message (47 bytes: 25 common + 22 type-specific)
std::vector<uint8_t> make_add_message(uint16_t channel_id, uint32_t sequence,
                                      uint64_t event_ts_ns, const char* symbol,
                                      uint64_t order_id, int64_t price, uint32_t qty,
                                      uint8_t side, uint8_t order_type) {
  std::vector<uint8_t> msg(47, 0);
  write16_le(msg.data() + 0, 47);
  msg[2] = 1;  // msg_type = NewOrder
  write16_le(msg.data() + 3, channel_id);
  write32_le(msg.data() + 5, sequence);
  write64_le(msg.data() + 9, event_ts_ns);
  write_symbol(msg.data() + 17, symbol);
  write64_le(msg.data() + 25, order_id);
  write64s_le(msg.data() + 33, price);
  write32_le(msg.data() + 41, qty);
  msg[45] = side;
  msg[46] = order_type;
  return msg;
}

// Build a valid CancelOrder message (33 bytes)
std::vector<uint8_t> make_cancel_message(uint16_t channel_id, uint32_t sequence,
                                         uint64_t event_ts_ns, const char* symbol,
                                         uint64_t order_id) {
  std::vector<uint8_t> msg(33, 0);
  write16_le(msg.data() + 0, 33);
  msg[2] = 2;  // msg_type = CancelOrder
  write16_le(msg.data() + 3, channel_id);
  write32_le(msg.data() + 5, sequence);
  write64_le(msg.data() + 9, event_ts_ns);
  write_symbol(msg.data() + 17, symbol);
  write64_le(msg.data() + 25, order_id);
  return msg;
}

// Build a valid Trade message (61 bytes)
std::vector<uint8_t> make_trade_message(uint16_t channel_id, uint32_t sequence,
                                        uint64_t event_ts_ns, const char* symbol,
                                        uint64_t bid_order_id, uint64_t ask_order_id,
                                        int64_t price, uint32_t qty, uint64_t exec_id) {
  std::vector<uint8_t> msg(61, 0);
  write16_le(msg.data() + 0, 61);
  msg[2] = 4;  // msg_type = Trade
  write16_le(msg.data() + 3, channel_id);
  write32_le(msg.data() + 5, sequence);
  write64_le(msg.data() + 9, event_ts_ns);
  write_symbol(msg.data() + 17, symbol);
  write64_le(msg.data() + 25, bid_order_id);
  write64_le(msg.data() + 33, ask_order_id);
  write64s_le(msg.data() + 41, price);
  write32_le(msg.data() + 49, qty);
  write64_le(msg.data() + 53, exec_id);
  return msg;
}

// Wrap a UDP payload in an Ethernet II + IPv4 + UDP frame
std::vector<uint8_t> make_eth_ipv4_udp_frame(const std::vector<uint8_t>& udp_payload,
                                             int vlan_tags = 0,
                                             size_t ip_options_bytes = 0,
                                             size_t trailer_padding = 0) {
  const size_t eth_len = 14 + static_cast<size_t>(vlan_tags) * 4;
  const size_t ip_len = 20 + ip_options_bytes;
  const size_t udp_len = 8 + udp_payload.size();
  std::vector<uint8_t> frame(eth_len + ip_len + udp_len + trailer_padding, 0);

  size_t pos = 12;
  for (int v = 0; v < vlan_tags; ++v) {
    write16_be(frame.data() + pos, (v == 0 && vlan_tags == 2) ? 0x88A8u : 0x8100u);
    write16_be(frame.data() + pos + 2, 100u + static_cast<uint16_t>(v));
    pos += 4;
  }
  write16_be(frame.data() + pos, 0x0800u);

  const size_t ip_offset = eth_len;
  frame[ip_offset] = static_cast<uint8_t>(0x40u | ((ip_len / 4) & 0x0Fu));
  write16_be(frame.data() + ip_offset + 2, static_cast<uint16_t>(ip_len + udp_len));
  frame[ip_offset + 8] = 64;  // TTL
  frame[ip_offset + 9] = 17;  // UDP

  const size_t udp_offset = ip_offset + ip_len;
  write16_be(frame.data() + udp_offset + 0, 12345);
  write16_be(frame.data() + udp_offset + 2, 31001);
  write16_be(frame.data() + udp_offset + 4, static_cast<uint16_t>(udp_len));

  std::memcpy(frame.data() + udp_offset + 8, udp_payload.data(), udp_payload.size());
  return frame;
}

std::vector<uint8_t> make_payload() {
  return make_add_message(101, 7, 1500000000ULL, "ALFA", 42, 123450, 900, 1, 1);
}

size_t g_row_count = 0;

void test_callback(uint64_t /*ts_ns*/, const otx::SymbolBook& /*book*/,
                   const std::vector<otx::PriceLevel>& /*bids*/,
                   const std::vector<otx::PriceLevel>& /*asks*/) {
  ++g_row_count;
}

void test_network_framing() {
  auto msg = make_payload();

  // 1. Standard Ethernet + IPv4 + UDP
  {
    auto frame = make_eth_ipv4_udp_frame(msg);
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(otx::decode_udp_payload(frame, payload, payload_len));
    assert(payload_len == msg.size());
  }

  // 2. Single 802.1Q VLAN tag + IPv4 options (IHL=24) + Ethernet trailer padding
  {
    auto frame = make_eth_ipv4_udp_frame(msg, /*vlan_tags=*/1, /*ip_options_bytes=*/4, /*trailer_padding=*/16);
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(otx::decode_udp_payload(frame, payload, payload_len));
    assert(payload_len == msg.size());
  }

  // 3. Double QinQ VLAN tags (0x88A8 + 0x8100)
  {
    auto frame = make_eth_ipv4_udp_frame(msg, /*vlan_tags=*/2);
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(otx::decode_udp_payload(frame, payload, payload_len));
    assert(payload_len == msg.size());
  }

  // 4. Reject non-IPv4 EtherType (e.g., IPv6 0x86DD)
  {
    auto frame = make_eth_ipv4_udp_frame(msg);
    write16_be(frame.data() + 12, 0x86DDu);
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(!otx::decode_udp_payload(frame, payload, payload_len));
  }

  // 5. Reject fragmented IPv4 packet (MF flag or non-zero fragment offset)
  {
    auto frame = make_eth_ipv4_udp_frame(msg);
    write16_be(frame.data() + 14 + 6, 0x2000u);  // More Fragments flag
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(!otx::decode_udp_payload(frame, payload, payload_len));
  }

  // 6. Reject non-UDP IPv4 protocol (TCP = 6)
  {
    auto frame = make_eth_ipv4_udp_frame(msg);
    frame[14 + 9] = 6;
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(!otx::decode_udp_payload(frame, payload, payload_len));
  }

  // 7. Synthetic zero-initialized Ethernet/IPv4 header compatibility
  {
    std::vector<uint8_t> synth(42 + msg.size(), 0);
    synth[14] = 0x45;
    synth[23] = 17;
    write16_be(synth.data() + 38, static_cast<uint16_t>(8 + msg.size()));
    std::memcpy(synth.data() + 42, msg.data(), msg.size());
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    assert(otx::decode_udp_payload(synth, payload, payload_len));
    assert(payload_len == msg.size());
  }
}

void test_protocol_parsing() {
  // 1. Full 8-char symbol without NUL terminator and space-padded symbol
  {
    auto msg8 = make_add_message(101, 1, 1000ULL, "ABCDEFGH", 1, 100, 10, 1, 1);
    otx::DecodedPacket pkt;
    assert(otx::parse_md_packet(msg8.data(), msg8.size(), pkt));
    assert(pkt.message.symbol == "ABCDEFGH");

    auto msg_sp = make_add_message(101, 2, 1000ULL, "ALFA   ", 2, 100, 10, 2, 1);
    assert(otx::parse_md_packet(msg_sp.data(), msg_sp.size(), pkt));
    assert(pkt.message.symbol == "ALFA");
  }

  // 2. UDP payload with trailing padding bytes (payload_len > declared_len)
  {
    auto msg = make_cancel_message(102, 5, 2000ULL, "BRAV1", 99);
    msg.resize(msg.size() + 12, 0);
    otx::DecodedPacket pkt;
    assert(otx::parse_md_packet(msg.data(), msg.size(), pkt));
    assert(pkt.message.type == otx::MessageType::kCancelOrder);
    assert(pkt.message.order_id == 99);
  }

  // 3. Reject invalid message types, mismatched declared_len, invalid side, invalid order_type, zero qty, <=0 price
  {
    otx::DecodedPacket pkt;

    auto bad_type = make_add_message(101, 1, 1000ULL, "ALFA", 1, 100, 10, 1, 1);
    bad_type[2] = 3;
    assert(!otx::parse_md_packet(bad_type.data(), bad_type.size(), pkt));

    auto bad_side = make_add_message(101, 1, 1000ULL, "ALFA", 1, 100, 10, 3, 1);
    assert(!otx::parse_md_packet(bad_side.data(), bad_side.size(), pkt));

    auto bad_otype = make_add_message(101, 1, 1000ULL, "ALFA", 1, 100, 10, 1, 0);
    assert(!otx::parse_md_packet(bad_otype.data(), bad_otype.size(), pkt));

    auto zero_qty = make_add_message(101, 1, 1000ULL, "ALFA", 1, 100, 0, 1, 1);
    assert(!otx::parse_md_packet(zero_qty.data(), zero_qty.size(), pkt));

    auto neg_price = make_add_message(101, 1, 1000ULL, "ALFA", 1, -50, 10, 1, 1);
    assert(!otx::parse_md_packet(neg_price.data(), neg_price.size(), pkt));

    auto empty_sym = make_add_message(101, 1, 1000ULL, "   ", 1, 100, 10, 1, 1);
    assert(!otx::parse_md_packet(empty_sym.data(), empty_sym.size(), pkt));

    auto bad_trade = make_trade_message(101, 1, 1000ULL, "ALFA", 1, 2, 0, 10, 1);
    assert(!otx::parse_md_packet(bad_trade.data(), bad_trade.size(), pkt));
  }
}

void test_deduplication_and_reordering() {
  auto parse = [](const std::vector<uint8_t>& raw) {
    otx::DecodedPacket pkt;
    const bool ok = otx::parse_md_packet(raw.data(), raw.size(), pkt);
    assert(ok);
    return pkt;
  };

  // 1. A/B duplicate suppression + intra-channel out-of-order recovery (seq = 1, 3, 2)
  {
    otx::BookBuilder builder;
    std::vector<uint64_t> snap_ts;
    std::vector<uint64_t> top_bid_qty;
    builder.set_snapshot_callback([&](uint64_t ts_ns, const otx::SymbolBook& /*book*/,
                                      const std::vector<otx::PriceLevel>& bids,
                                      const std::vector<otx::PriceLevel>& /*asks*/) {
      snap_ts.push_back(ts_ns);
      top_bid_qty.push_back(bids.empty() ? 0 : bids[0].second.first);
    });

    auto p1 = parse(make_add_message(101, 1, 1000ULL, "ALFA1", 10, 5000, 100, 1, 1));
    auto p2 = parse(make_trade_message(101, 2, 2000ULL, "ALFA1", 10, 999, 5000, 40, 1));
    auto p3 = parse(make_cancel_message(101, 3, 3000ULL, "ALFA1", 10));

    // Feed: seq 1 (Line A), seq 1 (Line B duplicate), seq 3 (Line A early), seq 2 (Line B late)
    builder.handle_packet(p1);
    builder.handle_packet(p1);  // duplicate ignored
    assert(snap_ts.size() == 1);
    assert(top_bid_qty.back() == 100);

    builder.handle_packet(p3);  // buffered waiting for seq 2
    assert(snap_ts.size() == 1);

    builder.handle_packet(p2);  // triggers seq 2 (Trade: 100 -> 60) then seq 3 (Cancel: 60 -> 0)
    assert(snap_ts.size() == 3);
    assert(snap_ts[1] == 2000ULL && top_bid_qty[1] == 60);
    assert(snap_ts[2] == 3000ULL && top_bid_qty[2] == 0);
  }

  // 2. Cross-channel timestamp merge + intra-channel causal sequence preservation + permanent gap
  {
    otx::BookBuilder builder;
    std::vector<std::pair<uint64_t, std::string>> emitted;
    builder.set_snapshot_callback([&](uint64_t ts_ns, const otx::SymbolBook& book,
                                      const std::vector<otx::PriceLevel>& /*bids*/,
                                      const std::vector<otx::PriceLevel>& /*asks*/) {
      emitted.push_back({ts_ns, book.symbol});
    });

    // Channel 102 starts at seq=50000, has a permanent gap at 50001, and continues at 50002
    builder.ingest_packet(parse(make_add_message(102, 50002, 3000ULL, "BRAV1", 2, 1000, 50, 1, 1)));
    builder.ingest_packet(parse(make_add_message(102, 50000, 1000ULL, "BRAV1", 1, 1000, 50, 1, 1)));
    // Channel 101 has a message at ts=2000ULL
    builder.ingest_packet(parse(make_add_message(101, 10, 2000ULL, "ALFA1", 3, 2000, 50, 2, 1)));

    builder.flush();
    assert(emitted.size() == 3);
    assert(emitted[0].first == 1000ULL && emitted[0].second == "BRAV1");
    assert(emitted[1].first == 2000ULL && emitted[1].second == "ALFA1");
    assert(emitted[2].first == 3000ULL && emitted[2].second == "BRAV1");
  }
}

void test_book_edge_cases() {
  auto parse = [](const std::vector<uint8_t>& raw) {
    otx::DecodedPacket pkt;
    assert(otx::parse_md_packet(raw.data(), raw.size(), pkt));
    return pkt;
  };

  otx::BookBuilder builder;
  size_t count = 0;
  otx::SymbolBook last_book;
  std::vector<otx::PriceLevel> last_bids;
  std::vector<otx::PriceLevel> last_asks;

  builder.set_snapshot_callback([&](uint64_t /*ts_ns*/, const otx::SymbolBook& book,
                                    const std::vector<otx::PriceLevel>& bids,
                                    const std::vector<otx::PriceLevel>& asks) {
    ++count;
    last_book = book;
    last_bids = bids;
    last_asks = asks;
  });

  uint32_t seq = 1;
  // 1. IOC NewOrder (order_type = 2) is ignored and emits no snapshot
  builder.handle_packet(parse(make_add_message(101, seq++, 100ULL, "ALFA1", 999, 1000, 50, 1, 2)));
  assert(count == 0);

  // 2. Unknown CancelOrder and unmatched Trade are ignored
  builder.handle_packet(parse(make_cancel_message(101, seq++, 101ULL, "ALFA1", 404)));
  builder.handle_packet(parse(make_trade_message(101, seq++, 102ULL, "ALFA1", 404, 405, 1000, 10, 1)));
  assert(count == 0);

  // 3. Insert 12 bid levels and 12 ask levels; verify top-10 sorting and level-12 snapshot emission
  for (int i = 1; i <= 12; ++i) {
    builder.handle_packet(parse(make_add_message(
        101, seq++, 1000ULL + i, "ALFA1", static_cast<uint64_t>(i),
        1000 + i * 10, 100, 1, 1)));  // Bids: 1010 .. 1120 (best = 1120)
    builder.handle_packet(parse(make_add_message(
        101, seq++, 2000ULL + i, "ALFA1", static_cast<uint64_t>(100 + i),
        2000 + i * 10, 100, 2, 1)));  // Asks: 2010 .. 2120 (best = 2010)
  }
  assert(count == 24);
  assert(last_bids.size() == 10);
  assert(last_asks.size() == 10);
  assert(last_bids[0].first == 1120 && last_bids[9].first == 1030);
  assert(last_asks[0].first == 2010 && last_asks[9].first == 2100);

  // 4. Duplicate resting order_id replaces old order cleanly without level drift
  builder.handle_packet(parse(make_add_message(101, seq++, 3000ULL, "ALFA1", 12, 1120, 250, 1, 1)));
  assert(last_bids[0].first == 1120 && last_bids[0].second.first == 250 && last_bids[0].second.second == 1);

  // 5. Overfill Trade (trade qty > resting qty) clamps to resting qty and promotes level 11 -> level 10
  builder.handle_packet(parse(make_trade_message(101, seq++, 4000ULL, "ALFA1", 12, 9999, 1120, 500, 77)));
  assert(last_book.cum_volume == 250);
  assert(last_book.cum_turnover == 250ULL * 1120ULL);
  assert(last_book.high_price == 1120 && last_book.low_price == 1120 && last_book.last_price == 1120);
  assert(last_bids.size() == 10);
  assert(last_bids[0].first == 1110 && last_bids[9].first == 1020);
}

void test_pcap_and_snapshot_writer_end_to_end() {
  const std::string pcap_path = "test_temp_sample.pcap";
  const std::string csv_path = "test_temp_output.csv";

  // Write a synthetic nanosecond PCAP (magic 0xA1B23C4D) with 2 packets
  {
    std::ofstream out(pcap_path, std::ios::binary);
    uint8_t gh[24]{};
    write32_le(gh + 0, 0xA1B23C4Du);  // nanosecond magic
    write16_le(gh + 4, 2);
    write16_le(gh + 6, 4);
    write32_le(gh + 16, 65535u);
    write32_le(gh + 20, 1u);          // LINKTYPE_ETHERNET
    out.write(reinterpret_cast<const char*>(gh), sizeof(gh));

    auto f1 = make_eth_ipv4_udp_frame(make_add_message(101, 1, 5000000ULL, "ALFA1", 1, 10050, 200, 1, 1));
    auto f2 = make_eth_ipv4_udp_frame(make_trade_message(101, 2, 6000000ULL, "ALFA1", 1, 2, 10050, 50, 10));

    auto write_rec = [&](uint32_t sec, uint32_t nsec, const std::vector<uint8_t>& frame) {
      uint8_t rh[16]{};
      write32_le(rh + 0, sec);
      write32_le(rh + 4, nsec);
      write32_le(rh + 8, static_cast<uint32_t>(frame.size()));
      write32_le(rh + 12, static_cast<uint32_t>(frame.size()));
      out.write(reinterpret_cast<const char*>(rh), sizeof(rh));
      out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
    };
    write_rec(0, 5000000u, f1);
    write_rec(0, 6000000u, f2);
  }

  {
    otx::PcapReader reader(pcap_path);
    assert(reader.good());
    otx::SnapshotWriter writer(csv_path);
    assert(writer.good());
    otx::BookBuilder builder;
    builder.set_snapshot_callback(writer.make_callback());

    otx::PcapRecord rec;
    while (reader.next(rec)) {
      const uint8_t* payload = nullptr;
      size_t payload_len = 0;
      assert(otx::decode_udp_payload(rec.data, payload, payload_len));
      otx::DecodedPacket pkt;
      assert(otx::parse_md_packet(payload, payload_len, pkt));
      builder.ingest_packet(pkt);
    }
    builder.flush();
    writer.flush();
    assert(writer.row_count() == 2);
  }

  {
    std::ifstream in(csv_path);
    std::string header, row1, row2;
    assert(std::getline(in, header));
    assert(std::getline(in, row1));
    assert(std::getline(in, row2));
    assert(row1.find("19700101 00:00:00.005,5000000,ALFA1,") == 0);
    assert(row1.rfind(",0,0,,,") == row1.size() - 7);
    assert(row2.find("19700101 00:00:00.006,6000000,ALFA1,") == 0);
    assert(row2.find(",50,502500,10050,10050,10050") != std::string::npos);
  }

  std::remove(pcap_path.c_str());
  std::remove(csv_path.c_str());
}

}  // namespace

int main() {
  // Basic protocol parse and single-packet book smoke test
  auto payload = make_payload();

  otx::DecodedPacket packet;
  assert(otx::parse_md_packet(payload.data(), payload.size(), packet));
  assert(packet.header.channel_id == 101);
  assert(packet.header.sequence == 7);
  assert(packet.has_message);
  assert(packet.message.symbol == "ALFA");
  assert(packet.message.order_id == 42);
  assert(packet.message.quantity == 900);
  assert(packet.message.type == otx::MessageType::kNewOrder);

  otx::BookBuilder builder;
  builder.set_snapshot_callback(test_callback);
  builder.handle_packet(packet);
  assert(g_row_count > 0);

  {
    otx::SnapshotWriter writer("test_output.csv");
    assert(writer.good());
  }
  std::remove("test_output.csv");

  // Extended test suites
  test_network_framing();
  test_protocol_parsing();
  test_deduplication_and_reordering();
  test_book_edge_cases();
  test_pcap_and_snapshot_writer_end_to_end();

  std::cout << "All unit and integration tests passed!\n";
  return 0;
}

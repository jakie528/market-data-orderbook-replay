# Market Data Replay & Order Book Reconstruction

A high-performance **C++20** market-data replay engine that ingests raw UDP multicast packet captures ([PCAP](https://www.ietf.org/archive/id/draft-gharris-opsawg-pcap-01.html)), merges redundant A/B feeds with exact sequence deduplication and causal ordering, maintains incremental L2 order books across multiple symbols, and exports L10 book snapshots and session trade statistics to CSV.

> For a deep dive into the system architecture, traffic characteristics, design trade-offs, edge-case handling, and benchmarks, see [REPORT.md](REPORT.md).

## Key Features

- **Zero-Copy Buffered PCAP Ingestion (`cpp/pcap.cpp`)**
  - Streams PCAP captures through a 4 MB chunk buffer without per-packet heap allocations.
  - Supports both microsecond (`0xA1B2C3D4`) and nanosecond (`0xA1B23C4D`) PCAP formats with strict record-length bounds checking.
- **Robust Network & Protocol Decoding (`cpp/protocol.cpp`)**
  - Decodes Ethernet II (including single and stacked IEEE 802.1Q / QinQ VLAN tags), IPv4 (rejecting fragmented packets and honoring `ip_total_len` to strip Ethernet trailer padding), and UDP frames.
  - Validates binary message framing and semantic fields (`NewOrder`, `CancelOrder`, `Trade`) *prior* to sequence deduplication so corrupted packets on one feed line never block valid copies on the redundant line.
- **Redundant A/B Feed Deduplication & Causal Ordering (`cpp/book.cpp`)**
  - Deduplicates `(channel_id, sequence)` keys in $O(1)$ using a lazily grown, `base_seq`-anchored per-channel bitset with a hash-set fallback for out-of-window sequences.
  - Supports two ingestion modes:
    - **Batch Replay (`ingest_packet` + `flush`):** Orders each channel strictly by `sequence` to preserve intra-channel causality and tolerate permanent packet gaps, then merges channels via a min-heap keyed by `(event_ts_ns, channel_id, sequence)`.
    - **Synchronous Streaming (`handle_packet`):** Emits snapshots immediately for in-order messages with a bounded per-channel reorder buffer for live or incremental consumers.
- **Incremental Order Book & High-Throughput CSV Writer (`cpp/book.cpp`, `cpp/snapshot_writer.cpp`)**
  - Maintains per-symbol order tables (`unordered_map<order_id, OrderState>`) synchronized with incremental sorted price-level maps (`bids` descending, `asks` ascending), delivering $O(\log L)$ updates and $O(1)$ top-10 snapshot reads with zero per-snapshot heap allocations.
  - Serializes CSV snapshots via a per-second cached UTC timestamp formatter, stack-allocated `std::to_chars` integer conversion, and a 4 MB output buffer.

## Performance Highlights

Benchmarked on a 300 MB simulated exchange capture (`2,750,184` UDP packets across 10 redundant A/B channels and 30 symbols $\to$ `1,592,355` unique events / `616 MB` CSV output) on Apple Silicon (`-O2 -std=c++20`):

| Metric | Naive Baseline (Per-Snapshot Rebuild) | Optimized Engine | Speedup |
| :--- | :---: | :---: | :---: |
| **Snapshot Accuracy** | Diverges on reordered packets | **100% exact (`1,592,355 / 1,592,355` rows)** | Byte-for-byte match |
| **User CPU Time** | `433.31 s` | **`0.74 s`** | **585x faster** |
| **Wall-Clock Time** | `440.90 s` | **`1.48 s`** | **297x faster (~1.86M pkts/sec)** |

## Project Structure

```text
.
├── cpp/
│   ├── main.cpp              # CLI entry point (PCAP -> BookBuilder -> SnapshotWriter)
│   ├── pcap.{hpp,cpp}        # Buffered microsecond/nanosecond PCAP reader
│   ├── protocol.{hpp,cpp}    # Ethernet/VLAN/IPv4/UDP & binary market-data decoder
│   ├── book.{hpp,cpp}        # A/B deduplication, causal ordering, and L2 order book
│   └── snapshot_writer.{hpp,cpp} # High-speed buffered CSV snapshot serializer
├── tests/
│   └── test_protocol.cpp     # Unit & integration test suite (framing, dedup, book edge cases, E2E)
├── Makefile                  # Build, test, and run targets
├── Specification.md          # Wire protocol & CSV output schema specification
├── Knowledge.md              # Order book, matching engine, and A/B feed concepts
├── REPORT.md                 # Architecture diagrams, data analysis, trade-offs & benchmarks
├── input.pcap                # Sample 300 MB simulated market-data capture (Git LFS)
└── ground_truth.csv          # Reference snapshot output for validation (Git LFS)
```

## Quick Start

### Prerequisites
- C++20 compiler (`g++` 13+ or `clang++`)
- `make`
- [Git LFS](https://git-lfs.com/) (only required if downloading the sample `input.pcap` and `ground_truth.csv` dataset)

### Build & Test
```bash
# Build bin/build-book (-O2 -std=c++20 -Wall -Wextra)
make build

# Build and run the unit & integration test suite
make test
```

### Run Replay
```bash
# Run on the included sample capture (reads input.pcap, writes output.csv)
make run

# Or specify custom input/output paths directly
./bin/build-book --input path/to/capture.pcap --output path/to/snapshots.csv

# Verify byte-for-byte match against the reference output
cmp -s output.csv ground_truth.csv && echo "Exact match!"
```

## Documentation

- **[Specification.md](Specification.md)** — Packet envelope, binary message layouts (`NewOrder`, `CancelOrder`, `Trade`), and L10 CSV output schema.
- **[Knowledge.md](Knowledge.md)** — Primer on limit order books, price-time priority, IOC vs. limit orders, and redundant A/B feeds.
- **[REPORT.md](REPORT.md)** — Detailed engineering write-up with PlantUML architecture diagrams, empirical feed analysis, edge-case policies, and performance benchmarks.

# Market Data Replay and Order Book Reconstruction — Engineering Report

## 1. Executive Summary

### Problem Overview
Financial exchanges maintain an **order book** for each traded instrument (**symbol**, e.g., `ALFA1`), matching buyer orders (**Bids**, sorted highest price to lowest) against seller orders (**Asks**, sorted lowest price to highest). As market participants submit, cancel, and match orders, the exchange broadcasts a stream of binary market-data messages over UDP:
1. **`NewOrder` (`msg_type = 1`, 47 bytes):** A limit order enters the book as visible resting liquidity (`order_id`, `price`, `quantity`, `side`).
2. **`CancelOrder` (`msg_type = 2`, 33 bytes):** A resting order (`order_id`) is canceled and its remaining quantity is removed from the book.
3. **`Trade` (`msg_type = 4`, 61 bytes):** An incoming aggressive order matches against a resting order (`bid_order_id` or `ask_order_id`), reducing the resting order's quantity (or removing it when fully filled) and updating session trade statistics (`cum_volume`, `cum_turnover`, `high_price`, `low_price`, `last_price`).

Because UDP packets can be dropped or reordered in transit, the exchange transmits each logical channel (`channel_id`) across **two redundant multicast feeds (Line A and Line B)**, tagging every message with a per-channel monotonically increasing counter (`sequence = 1, 2, 3, ...`).

The goal of this system (`./bin/build-book`) is to process [input.pcap](input.pcap) (~300 MB, `2,750,184` UDP packets across 10 channels and 30 symbols), reconstruct the exact state of each symbol's order book, and emit a CSV row (`output.csv`) after every event that materially changes a book or its cumulative trade statistics—reporting the **top 10 Ask levels**, **top 10 Bid levels**, and **session trade statistics** matching [ground_truth.csv](ground_truth.csv) (~616 MB).

### Results Summary

| Metric | Naive Baseline | Optimized Engine | Impact |
| :--- | :--- | :--- | :--- |
| **Output Snapshot Rows** | `1,313,425` (missing `278,930` rows) | **`1,592,355`** | 100% of market events recovered |
| **Accuracy vs. `ground_truth.csv`** | Diverges at row 18 | **`1,592,355 / 1,592,355` (100% byte-for-byte)** | Exact match across all `616,113,976` bytes |
| **User CPU Time** | `433.31 s` | **`0.74 s`** | **585x reduction in CPU time** |
| **End-to-End Wall-Clock Time** | `440.90 s` (7m 20.9s) | **`1.48 s`** | **297x speedup (~1.86M packets/sec)** |

---

## 2. Empirical Data Discoveries (`input.pcap` & `ground_truth.csv`)

Before designing the optimized pipeline, we wrote diagnostic tools to inspect every packet in [input.pcap](input.pcap) and characterize how [ground_truth.csv](ground_truth.csv) behaves across channels, feeds, and order-book events.

### 2.1 Capture Profile & 30x Channel / 150x Symbol Activity Skew
- **Session Window:** The capture spans **71 minutes and 2.239 seconds** on `2026-04-21` from `10:50:00.002` UTC (`event_ts_ns = 1776768600002668782`, `BRAV1`) to `12:01:02.241` UTC (`event_ts_ns = 1776772862241091841`, `ECHO3`), covering `4,263` distinct integer seconds.
- **Packet Framing:** All `2,750,184` PCAP records are valid Ethernet II $\to$ IPv4 $\to$ UDP frames (`0` truncated frames, `0` corrupt headers).
- **Channel Partitioning & Volume Skew:** The 30 symbols are partitioned across 10 channels (`101`–`110`, 3 symbols per channel) with no symbol shared across channels. Message volume follows a steep power-law gradient: Channels 101 and 102 alone carry **46.6%** of all traffic (~371k unique messages each), whereas Channel 110 carries only `12,582` unique messages (**29.5x channel skew**, and **>150x symbol skew** between `ALFA2` with `61,826` new orders and `JADE2` with `436` new orders).

| Channel | Symbols | Line A Endpoint | Line B Endpoint | Raw Packets | Unique Msgs (`1..max_seq`) | Line A Unique (Only A) | Line B Unique (Only B) | Intra-Line Dup Pkts | Reordered Events (Max Lag) |
| :---: | :---: | :---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **101** | `ALFA1..3` | `239.10.1.1:31001` | `239.10.1.2:31002` | `639,260` | `370,199` | `314,868` (`55,770`) | `314,429` (`55,331`) | `9,963` | `64,260` (`13`) |
| **102** | `BRAV1..3` | `239.10.1.3:31003` | `239.10.1.4:31004` | `641,823` | `371,556` | `315,891` (`55,743`) | `315,813` (`55,665`) | `10,119` | `65,459` (`13`) |
| **103** | `CRWN1..3` | `239.10.2.1:32001` | `239.10.2.2:32002` | `357,858` | `207,043` | `175,954` (`30,775`) | `176,268` (`31,089`) | `5,636` | `35,890` (`13`) |
| **104** | `DYNM1..3` | `239.10.2.3:32003` | `239.10.2.4:32004` | `497,384` | `288,127` | `244,736` (`43,215`) | `244,912` (`43,391`) | `7,736` | `49,777` (`15`) |
| **105** | `ECHO1..3` | `239.10.3.1:33001` | `239.10.3.2:33002` | `231,254` | `133,884` | `113,904` (`20,189`) | `113,695` (`19,980`) | `3,655` | `22,736` (`13`) |
| **106** | `FJRD1..3` | `239.10.3.3:33003` | `239.10.3.4:33004` | `178,389` | `103,227` | `87,773` (`15,421`) | `87,806` (`15,454`) | `2,810` | `17,469` (`12`) |
| **107** | `GAMA1..3` | `239.10.4.1:34001` | `239.10.4.2:34002` | `95,406` | `55,262` | `47,113` (`8,447`) | `46,815` (`8,149`) | `1,478` | `9,159` (`12`) |
| **108** | `HLTH1..3` | `239.10.4.3:34003` | `239.10.4.4:34004` | `55,879` | `32,380` | `27,425` (`4,818`) | `27,562` (`4,955`) | `892` | `5,326` (`11`) |
| **109** | `IRON1..3` | `239.10.5.1:35001` | `239.10.5.2:35002` | `31,200` | `18,095` | `15,331` (`2,733`) | `15,362` (`2,764`) | `507` | `2,929` (`10`) |
| **110** | `JADE1..3` | `239.10.5.3:35003` | `239.10.5.4:35004` | `21,731` | `12,582` | `10,685` (`1,881`) | `10,701` (`1,897`) | `345` | `2,072` (`10`) |
| **Total** | **30 Symbols** | **10 Line A** | **10 Line B** | **`2,750,184`** | **`1,592,355`** | **`1,353,680` (`238,992`)** | **`1,353,363` (`238,675`)** | **`43,141`** | **`275,077` (`15`)** |

### 2.2 Redundant A/B Line Dynamics & Clock Skew
1. **Symmetric ~15% Loss & 100% Combined Recovery:** Each individual line drops **~15.0%** of logical sequences, and neither line is consistently faster (Line A arrives first on `796,326` messages [`50.01%`]; Line B arrives first on `796,029` messages [`49.99%`]). However, the union of Line A and Line B recovers **100% of sequences (`1..max_seq`, `0` missing gaps)** on every channel.
2. **Inter-Line and Intra-Line Duplicates:** Out of `2,750,184` packets, `1,157,829` are duplicates (`1,114,688` cross-line duplicates present on both A and B, plus `43,141` intra-line duplicates where the same line emits a packet twice). Every duplicate `(channel_id, sequence)` carries a byte-for-byte identical payload.
3. **Capture-Time Reordering & Clock Offset:** Across all channels, `275,077` unique messages arrive after a higher sequence number on their channel (maximum sequence lag of **15**, maximum per-channel buffer depth of **12**, and maximum cross-channel arrival inversion of **25 packets / 4.499 ms**). Furthermore, PCAP header `capture_ts_ns - event_ts_ns` ranges from **`-2.001 ms` to `+3.384 ms`** (median `+0.255 ms`) due to capture-host clock skew—confirming that chronological reconstruction must rely on payload `event_ts_ns` and `sequence`, not PCAP capture timestamps.

### 2.3 Market Microstructure Patterns in the Feed
1. **Per-Symbol `order_id` and `execution_id` Scoping & Unseen Aggressive Orders:**
   - `order_id` and `execution_id` are **not** globally unique across the exchange or even within a channel—each of the 30 symbols maintains its own independent `1, 2, 3...` counter (e.g., on Channel 101, `ALFA1`, `ALFA2`, and `ALFA3` all start at `order_id = 1` and `execution_id = 1`). Order tables must therefore be partitioned by symbol, never solely by `order_id`.
   - Across all 30 symbols, `max(order_id)` exceeds the `720,340` `NewOrder` messages by exactly **`249,745` IDs**. Why? Because incoming aggressive orders are assigned an `order_id` by the matching engine before matching; the `249,745` aggressive orders that filled completely (or were IOC orders) never rested on the book, appearing *only* as the counterparty `bid_order_id` or `ask_order_id` inside `Trade` messages.
2. **Multi-Fill Aggressive Sweeps (`418,560` Same-Timestamp Continuation Messages):**
   - Within each channel, `event_ts_ns` is monotonically non-decreasing with `sequence` (`0` inversions), and `0` timestamps are shared across different channels.
   - However, **`418,560` messages share the exact same `event_ts_ns` as the immediately preceding message on the same channel**, grouped into **`184,079` multi-message bursts** (up to 16 messages in a single burst):
     - **`416,356` are continuation `Trade` messages:** Out of `668,305` total trades, there are `251,949` distinct aggressive matching events (averaging **2.65 fills per sweep**).
     - **`2,204` are trailing `NewOrder` messages:** When an aggressive limit order sweeps through one or more resting orders and still has unfilled quantity left, the exchange emits a `Trade` message for each fill followed at the **exact same `event_ts_ns` and with the same `order_id`** by a `NewOrder` for the resting remainder (`251,949` aggressive sweeps = `249,745` fully filled/IOC + `2,204` partially filled limit orders).
   - *Concrete Example (`ALFA3`, Channel 101, `event_ts_ns = 1776768601444452456`, `seq = 146..149`):* Incoming Buy limit order `order_id = 36` (limit `76306`) sweeps three resting Sell orders (`seq = 146`: `1,189` @ `76300`; `seq = 147`: `1,017` @ `76302`; `seq = 148`: `401` @ `76302`) and then posts its remaining `5,356` shares as a resting `NewOrder` (`seq = 149`, `order_id = 36` @ `76306`). `ground_truth.csv` emits **4 separate snapshot rows** for `seq = 146..149`.
3. **Deep-Book Updates Beyond Level 10 (`28,656` Identical Top-10 Rows):**
   - Across all 30 symbols, active resting orders reach up to **`8,437` orders per symbol** (`96,700` total across the market), distributed across at most **`37` distinct price levels per side**.
   - Exactly **`28,656` rows (`1.80%` of `ground_truth.csv`)** have top-10 bid/ask columns and trade statistics byte-for-byte identical to that symbol's previous snapshot because an order was added or canceled at price level 11 or deeper (for example, `DYNM3` Row `3,796` at `Ch 104, seq = 669`, where `CancelOrder(order_id = 28)` removes `576` shares at price `233980` beyond `ask10_price`).

---

## 3. Root-Cause Diagnosis of the Naive Baseline

Running the initial single-pass baseline (`./bin/build-book --input input.pcap --output output.csv`) took **7 minutes 20.9 seconds** and produced only **`1,313,425` rows** (missing `278,930` rows and diverging from `ground_truth.csv` at row 18). Profiling and packet-level analysis isolated three distinct root causes:

### 3.1 Bug #1: Dropping Reordered Packets via `sequence <= last_sequence`
In the initial `BookBuilder`, A/B feed deduplication tracked only a single high-water mark (`last_sequence`) per channel:
```cpp
if (packet.header.sequence <= state.last_sequence) {
  return; // Drops every out-of-order packet that arrives after a higher sequence!
}
state.last_sequence = packet.header.sequence;
```
Whenever Line A dropped `seq = 2` and delivered `seq = 3`, `last_sequence` jumped to `3`. When Line B delivered `seq = 2` a millisecond later, `2 <= 3` evaluated to `true` and `seq = 2` was permanently discarded:
- **Direct Loss:** All **`275,077` reordered unique messages** were dropped (`2,750,184` packets $\to$ `1,317,278` accepted instead of `1,592,355`).
- **Cascading Missing Orders:** Because many dropped packets were `NewOrder` messages, **`1,331` later `CancelOrder`s** and **`2,522` later `Trade`s** failed to find their target `order_id` in `book.orders` and returned `false` (`1,317,278 - 1,331 - 2,522 = 1,313,425` rows written).
- **Permanent Ghost Liquidity:** Whenever a `CancelOrder` or `Trade` was dropped due to reordering, the resting order remained stuck in `book.orders` forever, inflating quantities and order counts on all subsequent snapshots.

```plantuml
@startuml
title Bug #1: How a High-Water Mark (seq <= last_seq) Creates Permanent Ghost Orders
skinparam responseMessageBelowArrow true

participant "Line A" as LineA
participant "Line B" as LineB
participant "Naive BookBuilder\n(seq <= last_seq)" as Baseline
database "Order Book" as Book

LineA -> Baseline : seq = 1: NewOrder(id=10, Buy 100 @ $50)
Baseline -> Book : Insert Order #10 (last_seq = 1)

LineA -x Baseline : seq = 2: CancelOrder(id=10) [Dropped in transit on Line A]

LineA -> Baseline : seq = 3: NewOrder(id=11, Buy 200 @ $50)
Baseline -> Book : Insert Order #11 (last_seq jumps to 3)

LineB -> Baseline : seq = 2: CancelOrder(id=10) [Arrives 1ms later on Line B]
Baseline -> Baseline : 2 <= last_seq (3)\nMistaken for duplicate & DROPPED!
note right of Baseline #FFCCCC
  Order #10 is never canceled ("Ghost Order")!
  Book permanently reports 300 qty (2 orders)
  at $50 instead of 200 qty (1 order).
end note
@enduml
```

### 3.2 Bug #2: Cross-Channel Arrival Scrambling (`77,102` Rows)
Even when each channel (`101`–`110`) buffers and reorders its own `1, 2, 3...` sequence stream as packets arrive, emitting snapshots immediately upon closing a local channel gap still mismatches `ground_truth.csv` on **`77,102` rows**. While Channel X waits 1–4 ms for Line B to fill a gap at `event_ts_ns = T`, Channel Y processes an in-order packet at `T + 1 ms` and emits it first—violating global chronological order across channels.

### 3.3 Bottleneck #3: $O(N)$ Full-Book Rebuild on Every Snapshot (`4.61 Billion` Iterations)
In the baseline implementation, `SymbolBook` stored only individual orders (`unordered_map<uint64_t, OrderState> orders`). On every single message, `emit_snapshot()` iterated through all resting orders in `book.orders` (up to `8,437` orders per symbol) and inserted them into two temporary `std::map` instances to compute the top 10 levels—performing **`4,610,979,645` loop iterations and tree insertions** across the session.

---

## 4. Design Principles, Architectural Trade-Offs & Key Takeaways

### 4.1 Guiding Design Principles
We designed the replay engine around three production-systems principles:
1. **Verify Hypotheses Against Data Before Coding:** Rather than guessing why snapshots diverged, we quantified every feed anomaly in `input.pcap` first (proving that `1,592,355` unique messages across Channels `101`–`110` account for 100% of the `1,592,355` data rows in `ground_truth.csv`).
2. **Clean Modular Boundaries:** Separating PCAP framing (`pcap`), wire decoding (`protocol`), order-book state management (`book`), and CSV serialization (`snapshot_writer`) keeps components independently testable and maintainable.
3. **Generalize Beyond a Single Capture:** Real-world market-data captures can contain mid-session starting sequences, permanent packet loss on both A and B lines, intra-channel timestamp jitter, corrupted packets on one line, or deep order books. Every component is built to degrade gracefully without hard-coding assumptions specific to `input.pcap`.

### 4.2 Architectural Alternatives & Trade-Offs Weighed

| Subsystem | Rejected Alternative(s) | Chosen Design | Engineering Rationale |
| :--- | :--- | :--- | :--- |
| **1. Deduplication State** | **(a) High-water mark `seq <= last_seq`** (drops 275k reordered messages)<br>**(b) 0-indexed `vector<bool>`** (wastes hundreds of MB if a capture starts mid-day at `seq = 10^8`)<br>**(c) Pure `unordered_set<uint32_t>`** (`1.59M` heap node allocations) | **Dynamic `base_seq`-Anchored Bitset (`std::vector<uint64_t>`) + `unordered_set` Fallback** | Anchoring a lazily grown bitset at the first sequence seen on each channel uses ~48 KB total across 10 channels with $O(1)$ (~2 ns) bitwise lookup, while the fallback set safely handles any pre-`base_seq` arrival inversion or extreme sequence jump. |
| **2. Event Ordering & Replay** | **(a) Per-channel streaming reorder only** (scrambles `77,102` cross-channel rows and stalls on permanent gaps)<br>**(b) Flat global sort by `event_ts_ns`** ($O(N \log N)$ over `1.59M` items; risks breaking causal order on the `418,560` same-timestamp sweep messages or under intra-channel clock skew) | **Dual-Mode Ingestion:**<br>• **Batch Replay (`ingest_packet` + `flush`):** Per-channel `sequence` sort + cross-channel min-heap merge by `(event_ts_ns, channel_id, sequence)`<br>• **Streaming (`handle_packet`):** Synchronous emission with bounded 64-seq reorder window | Sorting each channel by `sequence` first strictly preserves intra-channel causality (`Trade` fills at `seq 146..148` always precede the resting `NewOrder` remainder at `seq 149`) and skips permanent gaps without stalling, while the min-heap merges channels in $O(N \log C)$ time. Keeping `handle_packet` synchronous supports live and incremental consumers. |
| **3. Price-Level Aggregation** | **(a) Rebuild `std::map` per snapshot** (`4.61B` iterations, `433 s` CPU)<br>**(b) Flat sorted `std::vector<PriceLevel>`** ($O(L)$ shifts on insert/erase; degrades to $O(L^2)$ on stress workloads with 50,000+ price levels) | **Incremental `std::map` per Side (`bids` / `asks`) + Pre-Reserved Top-10 Scratch Vectors** | Since multiple orders share the same price level, 99.9% of updates modify an existing map node in place ($O(\log L) \approx 5$ comparisons for $L \le 37$) while guaranteeing $O(\log L)$ safety on arbitrarily deep books. Copying the first 10 nodes into reusable scratch vectors takes $\le 10$ steps with zero heap allocations. |
| **4. I/O & CSV Formatting** | **`std::ofstream <<` + `gmtime_r`/`strftime` per row** (`1.59M` calendar conversions + ~100M stream insertions) | **4 MB Chunked I/O + Per-Second UTC Prefix Cache + `std::to_chars` Row Buffer** | Once book updates dropped to milliseconds, CSV formatting dominated runtime. Caching `"yyyymmdd HH:MM:SS"` per integer second eliminates `99.7%` of `gmtime_r` calls (`4,263` seconds across `1.59M` rows), and `std::to_chars` formats rows into a stack buffer with zero locale overhead. |

### 4.3 Key Takeaways
1. **Stateful Amplification of Upstream Bugs:** In event-sourced financial systems, order book state carries forward indefinitely. A seemingly minor transport bug (`sequence <= last_sequence`) does not merely skip a snapshot—it permanently mutates downstream state via ghost orders and orphaned cancels.
2. **Validate Before Mutating Deduplication State:** On redundant A/B feeds, packet framing and semantic field checks must happen *before* marking `(channel_id, sequence)` as seen; otherwise, a truncated or corrupted packet arriving first on Line A will poison the deduplicator and cause the valid copy on Line B to be discarded.
3. **Measure Cardinality Before Optimizing:** Discovering that `8,437` orders collapse into at most `37` price levels per side allowed us to achieve a **585x CPU speedup** using clean, maintainable standard library containers.

---

## 5. System Architecture & Pipeline Flows

### 5.1 End-to-End Architecture

```plantuml
@startuml
title Market Data Replay & Order Book Reconstruction Architecture
skinparam componentStyle rectangle

package "Stage 1: Buffered Ingestion & Validation (pcap.cpp, protocol.cpp)" {
  [input.pcap\n(2,750,184 packets)] as PCAP
  [PcapReader\n4MB Buffer & Zero-Copy Slices\n(us/ns magic, LinkType check)] as Reader
  [Frame & Protocol Decoder\nEthernet/VLAN -> IPv4 -> UDP -> MdMessage\n(Pre-dedup semantic validation)] as Decoder
}

package "Stage 2: A/B Deduplication & Causal Ordering (book.cpp)" {
  [Per-Channel Sequence Tracker\n(base_seq Bitset + Hash-Set Fallback)] as Dedup
  [Batch Replay Path: ingest_packet() + flush()\n1. Per-Channel Sequence Sort (seq 1, 2, 3...)\n2. Cross-Channel Min-Heap Merge\n   Key: (event_ts_ns, channel_id, sequence)] as BatchPath
  [Streaming Unit-Test Path: handle_packet()\nSynchronous emission + 64-seq reorder buffer] as DirectPath
}

package "Stage 3: O(log L) Book & O(1) Snapshot Writer (book.cpp, snapshot_writer.cpp)" {
  [SymbolBook State Machine (per symbol)\n- Order table: O(1) lookup by order_id\n- Incremental Bid/Ask price-level maps: O(log L)\n- Cumulative trade stats: vol, turnover, high, low, last] as Book
  [SnapshotWriter\n- Read top-10 asks & bids in O(1) (<=10 steps)\n- Per-second UTC prefix cache + std::to_chars\n- 4MB output buffer -> output.csv] as Writer
}

PCAP --> Reader : Raw bytes
Reader --> Decoder : Packet slice
Decoder --> Dedup : Validated packet\n(corrupt packets rejected first)
Dedup --> BatchPath : Unique messages\n(1,592,355 in input.pcap)
Dedup --> DirectPath : Single / streaming\nunit-test calls
BatchPath --> Book : Globally ordered stream
DirectPath --> Book : Immediate / gap-drained stream
Book --> Writer : Emit after every\nmaterial book/trade update
@enduml
```

### 5.2 Stage 2 Flow: Per-Channel Sequence Recovery & Cross-Channel Merge
Each channel (`channel_id`) deduplicates incoming packets using its bitset tracker (`ChannelState::mark_seen_if_new`). During `flush()`, each channel sorts its surviving messages by `sequence` (`1, 2, 3...`), and a min-heap merges the heads of all active channels by `(event_ts_ns, channel_id, sequence)`:

```plantuml
@startuml
title Stage 2: A/B Deduplication, Per-Channel Sequence Sort & Cross-Channel Merge

actor "PCAP Packet Stream" as Wire
participant "Channel 101 State\n(ALFA1..3)" as Ch101
participant "Channel 104 State\n(DYNM1..3)" as Ch104
participant "Cross-Channel Min-Heap\n(event_ts_ns, chan, seq)" as Heap
participant "BookBuilder\nState Machine" as Book

Wire -> Ch101 : Ch 101, seq=1 (ts=10ms) [Line A]
Ch101 -> Ch101 : Mark offset (1 - base_seq) seen, store

Wire -> Ch101 : Ch 101, seq=3 (ts=30ms) [Line A, early]
Ch101 -> Ch101 : Mark offset (3 - base_seq) seen, store

Wire -> Ch104 : Ch 104, seq=1 (ts=20ms) [Line A]
Ch104 -> Ch104 : Mark offset (1 - base_seq) seen, store

Wire -> Ch101 : Ch 101, seq=1 (ts=10ms) [Line B duplicate]
Ch101 -> Ch101 : Bit already set -> Ignore duplicate

Wire -> Ch101 : Ch 101, seq=2 (ts=15ms) [Line B recovers missing seq=2]
Ch101 -> Ch101 : Mark offset (2 - base_seq) seen, store

== Flush: Per-Channel Sequence Sort + Cross-Channel Min-Heap Merge ==
Ch101 -> Heap : Sequence-sorted stream:\n[seq=1 (10ms), seq=2 (15ms), seq=3 (30ms)]
Ch104 -> Heap : Sequence-sorted stream:\n[seq=1 (20ms)]

Heap -> Book : 1. Apply Ch 101, seq=1 (ts=10ms)
Heap -> Book : 2. Apply Ch 101, seq=2 (ts=15ms)
Heap -> Book : 3. Apply Ch 104, seq=1 (ts=20ms)
Heap -> Book : 4. Apply Ch 101, seq=3 (ts=30ms)
@enduml
```

### 5.3 Stage 3 Flow: Multi-Fill Sweep & Incremental Book Update
When an aggressive order sweeps multiple resting orders at the same nanosecond (such as the `ALFA3` sweep at `seq = 146..149`), each message updates `orders` in $O(1)$, updates the affected price level in `bids` or `asks` in $O(\log L)$, and emits its own snapshot row in $O(1)$ time:

```plantuml
@startuml
title Stage 3: Multi-Fill Aggressive Sweep & Incremental Price-Level Updates (ALFA3 seq=146..149)
skinparam responseMessageBelowArrow true

participant "Ordered Event Stream\n(Same event_ts_ns)" as Stream
participant "SymbolBook::orders\n(Hash Table by order_id)" as Orders
participant "SymbolBook::asks & bids\n(Sorted Price-Level Maps)" as Levels
participant "SnapshotWriter\n(Top-10 O(1) Reader)" as Writer

Stream -> Orders : seq=146: Trade(bid=36, ask=30, price=76300, qty=1189)
Orders -> Levels : Ask #30 fully filled -> erase #30;\nreduce Ask level 76300 by (-1189 qty, -1 order)
Levels -> Writer : Emit Snapshot #1 (cum_vol +1189, last_price=76300)

Stream -> Orders : seq=147: Trade(bid=36, ask=33, price=76302, qty=1017)
Orders -> Levels : Ask #33 fully filled -> erase #33;\nreduce Ask level 76302 by (-1017 qty, -1 order)
Levels -> Writer : Emit Snapshot #2 (cum_vol +1017, last_price=76302)

Stream -> Orders : seq=148: Trade(bid=36, ask=35, price=76302, qty=401)
Orders -> Levels : Ask #35 partially filled (-401 qty);\nreduce Ask level 76302 by (-401 qty, 0 orders)
Levels -> Writer : Emit Snapshot #3 (cum_vol +401, last_price=76302)

Stream -> Orders : seq=149: NewOrder(id=36, Buy, price=76306, qty=5356, Limit)
Orders -> Levels : Insert resting remainder #36;\nincrement Bid level 76306 by (+5356 qty, +1 order)
Levels -> Writer : Emit Snapshot #4 (Bid1 is now 76306 x 5356)
@enduml
```

---

## 6. Edge-Case Handling & Protocol Assumptions

To ensure robustness on imperfect or adversarial feeds beyond the sample capture (`input.pcap`), the engine enforces the following explicit policies:

| Edge Case / Ambiguity | Policy Implemented | Engineering Rationale & Empirical Observation |
| :--- | :--- | :--- |
| **Corrupted packet on one A/B line** | Validate packet lengths and semantic fields (`price > 0`, `quantity > 0`, `side` $\in \{1,2\}$, `order_type` $\in \{1,2\}$, non-empty printable ASCII `symbol`) *before* recording `(channel_id, sequence)` as seen. | Prevents a bit-flipped or truncated packet on Line A from poisoning the deduplicator and blocking the valid copy on Line B (`0` corrupt packets in `input.pcap`; verified via unit test). |
| **IOC `NewOrder` (`order_type = 2`)** | Accept and deduplicate as a valid wire message, but do not insert into the resting book and do not emit a snapshot. | Per `Knowledge.md`, Immediate-or-Cancel orders never rest visibly in the book (`input.pcap` has `0` `NewOrder` messages with `order_type = 2`; defensive safeguard). |
| **Per-symbol `order_id` collisions** | Scope `orders` hash tables strictly per symbol rather than globally or per channel. | In `input.pcap`, all 30 symbols independently assign `order_id = 1, 2, 3...`, so channel-wide or global maps would collide across symbols. |
| **Duplicate resting `order_id` on `NewOrder`** | If `order_id` is already resting in that symbol's book, subtract the old order's `(side, price, qty)` from its price level before inserting the replacement. | Keeps incremental price-level quantities and order counts strictly synchronized with the order table (`0` duplicate resting IDs in `input.pcap`). |
| **`order_id` reused after cancel or full fill** | Allowed and treated as a standard new order. | Erased orders are removed from the symbol's active order table so IDs can be recycled later in a session. |
| **Orphan `CancelOrder` or `Trade` (unknown `order_id`)** | Ignore without modifying book levels or cumulative trade statistics, and emit no snapshot. | Matches `Specification.md` (*"A fill against a resting visible order"*) (`0` orphans in `input.pcap` once reordered). |
| **`Trade` where both `bid_order_id` and `ask_order_id` are resting** | Verify `side` (`bid_order_id` is Buy, `ask_order_id` is Sell) and select the order whose resting `price == message.price` (tie-breaking to `ask_order_id`). | Per `Specification.md`, *"Trade price is the resting order's price."* Level reduction always uses the resting order's stored price so level keys never desynchronize. |
| **`Trade` quantity exceeds resting order quantity** | Clamp filled quantity to `std::min(message.quantity, resting.qty)` and remove the resting order without unsigned underflow. | Protects `uint64_t` price-level quantities from underflowing if an upstream feed missed a prior partial reduction. |
| **Permanent sequence gap (lost on both A & B)** | Per-channel sequence sorting advances past missing sequence numbers without stalling or delaying other channels. | Ensures simultaneous packet loss on both feeds does not freeze replay (`0` combined gaps in `input.pcap`; verified via unit test). |
| **Mid-session starting sequence (`seq > 1`)** | Anchor each channel's deduplication bitset at the first sequence number observed on that channel (`base_seq`). | Supports captures starting mid-day (e.g., `seq = 50,000`) with $O(1)$ memory and lookup. |
| **Updates at price level > 10** | Emit a snapshot row whenever any resting order is added, canceled, or traded, even at level 11 or deeper. | Confirmed by `28,656` rows (`1.80%`) in `ground_truth.csv` where deep book updates emit a row with unchanged top-10 columns. |
| **PCAP precision, VLAN tags & frame padding** | Support microsecond (`0xA1B2C3D4`) and nanosecond (`0xA1B23C4D`) PCAP headers, strip up to two `0x8100`/`0x88A8` VLAN tags, reject IPv4 fragments, and bound payload by `ip_total_len` / `udp_length`. | Handles datacenter switch VLAN headers, nanosecond captures, and 64-byte Ethernet minimum frame trailer padding. |

---

## 7. Performance Benchmark Report & Verification

### 7.1 Before vs. After Benchmark (Apple M-Series macOS, `-O2 -std=c++20`)

| Metric / Subsystem | Naive Baseline | Optimized Engine | Underlying Optimization |
| :--- | :--- | :--- | :--- |
| **PCAP Ingestion** | `11.0M` `ifstream::read` calls + `2.75M` `vector::resize` allocs | **4 MB buffered reader + zero-copy slices** | Eliminates per-packet heap allocations and reduces read syscalls to ~72 chunk reads |
| **Snapshot Level Aggregation** | `4,610,979,645` order-table iterations + tree inserts | **$\le 10$ map steps per snapshot (`0` allocations)** | Incremental `bids`/`asks` maps per symbol + pre-reserved top-10 scratch vectors |
| **UTC Timestamp Formatting** | `1,592,355` `gmtime_r` + `strftime` calls | **`4,263` `gmtime_r` calls (`99.7%` cache hit rate)** | Per-second `"yyyymmdd HH:MM:SS"` cache + direct 3-digit `.mmm` arithmetic |
| **CSV Row Serialization** | ~100M `std::ofstream <<` calls | **`std::to_chars` into stack buffer + 4 MB write buffer** | Eliminates stream locale/formatting overhead and batches disk writes into ~150 flushes |
| **User CPU Time** | `433.31 s` | **`0.74 s`** | **585x faster** |
| **System I/O Time** | `3.73 s` | **`0.53 s`** | **7.0x faster** |
| **Total Wall-Clock Runtime** | **`440.90 s` (7m 20.9s)** | **`1.48 s`** | **297x speedup (~1.86M packets/sec, ~416 MB/s CSV output)** |

### 7.2 Build, Test & Verification Commands

```bash
# 1. Build bin/build-book and tests/test_protocol (-O2 -std=c++20 -Wall -Wextra, 0 warnings)
make build

# 2. Run unit and integration test suite
make test

# 3. Run full market data replay (reads input.pcap, writes output.csv)
make run

# 4. Verify 100% byte-for-byte match against ground_truth.csv (1,592,356 lines / 616,113,976 bytes)
cmp -s output.csv ground_truth.csv && echo "EXACT_BYTE_FOR_BYTE_MATCH_CONFIRMED"
```

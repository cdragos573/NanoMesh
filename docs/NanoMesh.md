# NanoMesh Wire Protocol Specification

Wire format for messages exchanged over the nRF24L01+ link used by `lgt_rf_ext`.
The protocol defines three message families that coexist on the same link:

- **Direct messages** (types 1, 2, 3, 11, 12, 13) — point-to-point and broadcast traffic.
- **Mesh advertisements** (types 31, 32, 33) — periodic broadcast distribution of the
  known device table.
- **Routed mesh unicast** (types 41, 42, 43) — hop-by-hop routed unicast traffic.

## 1. Frame and Conventions

Fixed maximum frame of **32 bytes** (nRF24L01+ payload buffer), byte indices `0..31`.

All multi-byte fields, where present, are little-endian (notably the CRC16 trailer).
Unless noted otherwise, each field described below is a single byte.

`Payload Size` value `0` is interpreted as **256 bytes** (maximum multipart payload).
Literal size 0 is invalid, so no extra header bits are required.

## 2. Message Types

Byte 0 of every frame identifies the message type.

| Value | Name | Family | Kind |
|-------|------|--------|------|
| 1 | Standalone Unicast Message | Direct | Single-part |
| 2 | First Message From Multipart Unicast Message | Direct | Multipart head |
| 3 | Continuation For Multipart Unicast Message | Direct | Multipart tail |
| 11 | Standalone Broadcast Message | Direct | Single-part |
| 12 | First Message From Multipart Broadcast Message | Direct | Multipart head |
| 13 | Continuation For Multipart Broadcast Message | Direct | Multipart tail |
| 31 | Advertise Known Devices (single) | Advertisement | Single-part |
| 32 | Advertise Known Devices (multipart head) | Advertisement | Multipart head |
| 33 | Advertise Known Devices (multipart continuation) | Advertisement | Multipart tail |
| 41 | Standalone Mesh Message | Mesh unicast | Single-part |
| 42 | First Message From Multipart Mesh Unicast Message | Mesh unicast | Multipart head |
| 43 | Continuation For Multipart Mesh Unicast Message | Mesh unicast | Multipart tail |

Each family has its own byte layout and parser:

- Direct messages use the standard header in Section 3.
- Advertisement types 31–33 use the 3-byte common mesh header with a custom layout and
  must not be fed to the standard single-part/head/tail parsers (byte 3 is not
  `Payload Size`, and there is no Recipient Id, Message Flags, or standard CRC trailer).
- Routed mesh unicast types 41–43 use the 6-byte shared routing header and are handled
  independently of both direct traffic and advertisements.

Direct messages remain available and are unaffected by mesh traffic.

## 3. Direct Messages (Types 1, 2, 3, 11, 12, 13)

### 3.1 Headers

- **Single-part / head types** (1, 2, 11, 12) carry a 6-byte header.
- **Tail types** (3, 13) carry a 4-byte header.

All direct messages start with the common header:

| Byte | Field | Notes |
|------|-------|-------|
| 0 | Message Type | See Section 2 |
| 1 | Sender Id | |
| 2 | Message Id | Shared by all parts of one message; used for reassembly. See Message Id Lifecycle |

Single-part and head types (1, 2, 11, 12) extend the header:

| Byte | Field | Notes |
|------|-------|-------|
| 3 | Payload Size | `uint8_t`. Total payload bytes of the whole message, excluding trailer bytes. Max 256. Value `0` encodes 256; literal size 0 is invalid |
| 4 | Recipient Id | `255` for broadcast messages (types 11, 12) |
| 5 | Message Flags | See below |

For single-part messages, trailer bytes (CRC and any future fields) immediately follow
the payload at the end of the frame. For multipart messages, trailer bytes are carried at
the end of the final continuation frame (see Trailer Bytes).

Payload bytes occupy `6..31` → **max 26 bytes** in this frame, minus trailer bytes for
single-part messages.

Tail types (3, 13) use a compact header:

| Byte | Field | Notes |
|------|-------|-------|
| 3 (high nibble) | Part Index | Part number of this frame, starting at `1` |
| 3 (low nibble) | Last Part Index | Index of the final part of the message |

Payload bytes occupy `4..31` → **max 28 bytes** in this frame. In the final continuation
frame the trailer bytes (per the head frame's Message Flags and message type) are included
in this budget.

#### Part Numbering

- Part `0` is the head frame (type 2 or 12); it has no part index field.
- Continuation frames are numbered `1 .. Last Part Index`.
- `Last Part Index = 3` means 4 parts total: 1 head + 3 continuations.
- Payload size for reassembly is taken from the head frame only.

### 3.2 Message Flags (Byte 5)

| Bits 0-1 | CRC | CRC bytes appended |
|----------|-----|--------------------|
| `0` (`00`) | None | 0 |
| `1` (`01`) | CRC8 | 1 |
| `2` (`10`) | CRC16 | 2 |
| `3` (`11`) | Reserved | — (treated as no CRC) |

Trailer bytes are appended after the payload and are **not** counted in Payload Size.
Example: Payload Size `10` with CRC8 → 11 payload bytes on the wire (10 data + 1 CRC).
Example: Payload Size `0` → 256 payload bytes.

Message Flags are defined in the head frame only. Receivers must retain them (together
with the other head fields) until the message is reassembled.

### 3.3 Trailer Bytes

Bytes following the payload are trailer bytes. Their layout and total size are
predefined by message type (and flags); receivers read them in order:

1. CRC bytes per the CRC mode above (0, 1, or 2 bytes).
2. Future fields, e.g. 8-byte IV, signature, encryption data — read per the sizes
   defined for the message type.

Example: with CRC16 plus an 8-byte IV, read 2 bytes for CRC16 then 8 bytes for the IV
after the payload (10 trailer bytes total).

Any frame bytes remaining after the defined trailer are ignored (reserved for future
fields with predefined sizes).

### 3.4 Message Id Lifecycle

- Starts at `0` and increments by `1` for each message sent.
- All parts of a multipart message (head + continuations) carry the same Message Id.
- Wraps from `255` back to `0` (default behavior: plain 8-bit overflow).
- Message Id is only meaningful within one Sender Id; do not deduplicate across senders.

### 3.5 Receive Filtering

- `NanoMesh` is constructed with a local address.
- Unicast standalone messages (type 1) and unicast multipart heads (type 2) are accepted
  only when `Recipient Id == local address`.
- Broadcast message types (11, 12, 13) ignore the address field; `Recipient Id = 255` is
  only a convention for broadcast messages.
- Continuation frames have no Recipient Id; they are matched to their stored head frame.

### 3.6 Reassembly

1. Head frame (type 2 / 12) starts a new assembly keyed by `(Sender Id, Message Id)`. If an
   assembly with the same key is already in progress, it is replaced.
2. Receivers keep a fixed maximum of **2** in-progress multipart messages. If both slots are
   active when a new head arrives, the new head is dropped silently. This 2-slot pool is
   shared with the multipart advertisement (32/33) and mesh unicast (42/43) assemblies.
3. Continuation frames (type 3 / 13) must have `Part Index` equal to the previous part
   index plus 1 (the first continuation is part `1`). Any other part index is discarded as
   a frame only; the in-progress assembly remains.
4. Recipient Id, Message Flags and total payload size are only present in the head frame;
   receivers must retain them for the message's duration.
5. Continuation frames carry no Recipient Id or flags. They are filtered using the head
   frame's fields: the receiver keeps a list of in-progress multipart messages keyed by
   `(Sender Id, Message Id)`. A continuation frame whose `(Sender Id, Message Id)` is not
   in that list is discarded.
6. A message is complete only when the continuation with `Part Index == Last Part Index`
   has been appended (this final part may carry zero payload bytes, e.g. when the head
   already contains all payload and the final frame carries only trailer bytes).
7. The `Last Part Index` value must be consistent across all continuation frames and
   metadata must match the head frame's Payload Size. On metadata conflict, or if the
   received data is smaller than Payload Size, the in-progress assembly is discarded. Extra
   trailing frame bytes after the defined trailer are ignored.
8. **Timeout:** multipart messages are short-lived. The timeout is **2 seconds from the
   head frame**. If a head frame is not followed by all its continuation frames within
   that time, the partial message is discarded (along with its stored head fields).
   Timeout is not reset by continuation frames.

### 3.7 Limits

| Constraint | Value |
|------------|-------|
| Frame size | 32 bytes |
| Max Payload Size (multipart field limit) | 256 bytes (encoded as `0` in the `uint8_t` field) |
| Max payload, single-part message | 26 bytes (25 with CRC8, 24 with CRC16) |
| Max payload, multipart message | 256 bytes (Payload Size `0` means 256) |
| Max part index | 15 (4-bit field) |
| Max parts per message | 16 (head + 15 continuations) |

### 3.8 Checksum

The CRC covers **only the payload bytes** — the `Payload Size` bytes of data, excluding
all header bytes and excluding the CRC bytes themselves. Algorithms match
`NanoMesh::crc8` / `NanoMesh::crc16` in `lib/NanoMesh/NanoMesh.cpp`.

CRC16 is transmitted **little-endian: low byte first, high byte second**.

CRC mode comes from the head frame's Message Flags; continuation frames carry no flags.
The receiver must preserve the head frame's Message Flags in memory and use them to decide
whether a CRC check is required. CRC is computed over the full reassembled payload (all
`Payload Size` bytes), excluding trailer bytes.

CRC bytes trail the last continuation frame's payload data; the receiver verifies them
only after receiving the final part. Trailing bytes after the CRC are ignored. A message
fails validation if the CRC does not match; the receiver should discard it.

## 4. Mesh Advertisements (Types 31, 32, 33)

### 4.1 Known Device Table

Each node maintains a list of up to **64** known devices. Each entry is a pair of bytes:

| Offset | Field | Notes |
|--------|-------|-------|
| 0 | Device Id | `uint8_t`, matches the `Sender Id` byte |
| 1 | Distance | `uint8_t` hop distance from the local node |

- The local node is always present with `distance = 0`.
- A directly reachable device has `distance = 0` as seen by itself; a receiver stores it
  as `distance = 1` (one hop away).
- `TTL = 8` is a protocol constant defining the maximum usable distance. Advertised
  entries whose received distance would exceed `TTL` are ignored. Distance is the
  opposite of remaining TTL: `distance = 0` is a local/directly originating node,
  `distance = 1` is one hop away, and so on up to `TTL`.
- Device Id `255` (broadcast) must not be stored.

### 4.2 Advertisements

- All nodes periodically advertise their known device table as a **broadcast**, every
  **60 seconds** (`AUTO_ADVERTISE_INTERVAL`). Entries whose `age` exceeds
  `ADVERTISE_MAX_AGE` are omitted from the advertisement.
- The advertised table contains the local node at distance `0` and every known device
  with its current stored distance.
- New nodes propagate because receivers add one hop to the advertised distances and
  merge the result into their own table.
- Mesh message types 31, 32, 33 are always broadcast. Address filtering is ignored.

### 4.3 Receive / Merge Rules

For an advertisement received from `Sender Id`:

1. For each advertised `(device_id, distance)` pair, compute
   `candidate_distance = distance + 1`.
2. Discard the pair if `candidate_distance > TTL` (8).
3. Ignore any pair whose `device_id` equals the local node's address.
4. If `device_id` is already in the table, keep the smaller distance
   (`stored = min(stored, candidate_distance)`).
5. If `device_id` is not in the table and the table has fewer than 64 entries, add it
   with `candidate_distance`.
6. If the table is full, ignore the pair unless `candidate_distance` is smaller than the
   largest distance in the table; in that case replace an entry having that largest
   distance.

#### Entry Aging

Internal table entries also carry `age` (seconds) and `next_hop_id` (the neighbour that
advertised the device); neither is present on the wire.

- On each merge for a given `source_id`, every entry routed via `source_id` is aged out
  first (`age = MAX_AGE - 10`), so devices the neighbour no longer advertises expire.
  Pairs actually present in the advertisement reset `age = 0` afterwards, regardless of
  whether they improve the stored distance.
- `tick()` increments `age` for non-local entries every 10 seconds; entries with
  `age > MAX_AGE` are removed. `age > ADVERTISE_MAX_AGE` suppresses advertising that
  entry.
- Entries are only merged after the advertisement is fully validated (type 31 exact
  length, or type 32/33 completion plus CRC8).

### 4.4 Common Mesh Header

All advertisement types 31, 32, and 33 start with the 3-byte common header:

| Byte | Field | Notes |
|------|-------|-------|
| 0 | Message Type | 31, 32, or 33 |
| 1 | Sender Id | Source node address |
| 2 | Message Id | Shared by all parts of a multipart advertisement |

Mesh types are always broadcast. They **do not** use the standard single-part/head
layout: byte 3 is not `Payload Size`, and there is no Recipient Id, Message Flags, or
standard CRC trailer. Frame limit remains 32 bytes (bytes `0..31`).

### 4.5 Type 31: Advertising a Known Device List (Single-part)

Used when the entire known device list fits in one frame.

| Byte | Field | Notes |
|------|-------|-------|
| 0-2 | Common Header | Type = 31 |
| 3 | Device Count | `uint8_t`, number of pairs in this message |
| 4.. | Device Pairs | `device_id`, `distance` repeated (2 bytes each) |

Validation:

- Frame length must be exactly `4 + 2 * Device Count` bytes.
- If the byte count does not match, discard the message.
  Example: Device Count = 2 requires 8 bytes total (4 header + 4 data).
- Maximum Device Count in a type 31 frame is **14** (`4 + 2 * 14 = 32`). Larger lists
  must use the multipart sequence (types 32/33).
- Device Count = 0 is valid (empty pairs).
- A trailing odd byte fails the exact-length check and causes the message to be
  discarded.

### 4.6 Type 32: Multipart Advertisement Head

Used when the device list does not fit in a single type 31 frame.

| Byte | Field | Notes |
|------|-------|-------|
| 0-2 | Common Header | Type = 32 |
| 3 | Device Count | `uint8_t`, **total** number of pairs across all parts |
| 4.. | Device Pairs | First pairs of the list (`device_id`, `distance`) |

Validation:

- The frame must carry complete 2-byte pairs starting at byte 4. An odd number of data
  bytes is invalid; discard the frame.
- The head does **not** need to contain all `Device Count` pairs. For example, a Device
  Count of 10 with a single pair (2 bytes) in the head is valid; the remaining 9 pairs
  follow in type 33 frames.
- Maximum pairs in the head is **14** (bytes `4..31`).
- Device Count must be at least 1 and at most 64.

### 4.7 Type 33: Multipart Advertisement Continuation

| Byte | Field | Notes |
|------|-------|-------|
| 0-2 | Common Header | Type = 33; same Message Id as the type 32 head |
| 3 (high nibble) | Part Index | Starts at `1`; the head (type 32) is part `0` |
| 3 (low nibble) | Last Part Index | Index of the final part |
| 4.. | Device Pairs | Continuation pairs (`device_id`, `distance`) |
| Last byte | CRC8 | Only on the final part; see below |

#### Part Numbering and Reassembly

- Continuation parts are numbered `1 .. Last Part Index`.
- The last part may carry zero pairs (e.g. only the CRC8 byte).
- Parts must be processed using the same rules as standard multipart messages
  (Section 3.6): matched by `(Sender Id, Message Id)`, part index must be strictly
  sequential starting at `1`, `Last Part Index` must be consistent across all parts, and
  the 2-second timeout from the head applies.
- The `Device Count` in the type 32 head is authoritative; stored in the assembly keyed
  by `(Sender Id, Message Id)`.

#### CRC8 and Final Processing

- Only the **final** continuation part (`Part Index == Last Part Index`) carries a CRC8
  byte as its last frame byte. Non-final continuation parts carry pairs only.
- CRC8 covers **all device_id/distance pairs of the complete advertisement**, in wire
  order: the pairs from the type 32 head followed by the pairs from every type 33 part.
- The CRC excludes all headers, the Device Count byte, the part index/last index byte,
  and the CRC byte itself.
- CRC8 algorithm matches `NanoMesh::crc8` in `lib/NanoMesh/NanoMesh.cpp` (`poly = 0x07`,
  `init = 0x00`).
- On the final part, the number of pair bytes is even (`frame_length - 4 - 1`); an odd
  count is invalid and the frame is discarded.
- The message is processed only when:
  1. The final part (`Part Index == Last Part Index`) has been received, and
  2. The total number of received pairs equals the head's `Device Count`, and
  3. The CRC8 matches.
- If the pair count mismatches the head or the CRC fails, discard the whole assembly.
- Any other validation failure discards the frame or assembly per the standard
  multipart rules; no partial advertisement is ever merged into the table.

### 4.8 Advertisement Capacity

| Frame | Max pairs |
|-------|-----------|
| Type 31 single-part | 14 |
| Type 32 multipart head | 14 |
| Type 33 non-final continuation | 14 (28 pair bytes) |
| Type 33 final continuation | 13 (26 pair bytes + 1 CRC byte) |

A 64-device table fits in 1 head + at most 4 continuations (head 14, parts 1-3 carry 14
each, part 4 carries 8 pairs + CRC8).

## 5. Routed Mesh Unicast (Types 41, 42, 43)

### 5.1 Shared Mesh Unicast Routing Header

Types 41, 42, and 43 share the same 6-byte routing header:

| Byte | Field | Notes |
|------|-------|-------|
| 0 | Message Type | 41, 42, or 43 |
| 1 | Sender Id | Originating node; preserved across forwards |
| 2 | Message Id | Per originating sender; shared by all parts |
| 3 | Recipient Id | Final destination; `255` is invalid |
| 4 | Next Node Id | Immediate node expected to process this frame |
| 5 | TTL | Remaining hops for this frame; `1..8` |

Routing fields are present in **every** part, including continuations. Each frame is
routed independently: a relay decrements that frame's TTL and resolves its own
`Next Node Id`. The sender uses the same initial `TTL` (`MESH_TTL`) on every part.

Frame limit remains 32 bytes.

### 5.2 Type 41: Standalone Mesh Message

Routed, single-frame unicast message.

| Byte | Field | Notes |
|------|-------|-------|
| 0 | Message Type | 41 |
| 1 | Sender Id | Originating node; preserved across forwards |
| 2 | Message Id | Per originating sender; preserved across forwards |
| 3 | Recipient Id | Final destination; `255` is invalid for type 41 |
| 4 | Next Node Id | Immediate node expected to process the frame |
| 5 | TTL | Remaining hops; sender uses `MESH_TTL` (8); valid range `1..8` |
| 6 | Payload Size | `uint8_t`; valid range `1..24` after header and trailer; `0` invalid |
| 7 | Message Flags | Same CRC encoding as standard messages (bits 0-1) |
| 8.. | Payload | Payload bytes |
| end | Trailer | CRC bytes per Message Flags; not counted in Payload Size |

Payload capacity depends on CRC mode:

| CRC mode | Trailer bytes | Max payload |
|----------|---------------|-------------|
| None | 0 | 24 |
| CRC8 | 1 | 23 |
| CRC16 | 2 | 22 |

CRC covers only the payload bytes and is calculated exactly like standard messages
(Section 3.8, `NanoMesh::crc8` / `NanoMesh::crc16`). CRC16 trailer is little-endian
(low byte first).

#### Validation and Forwarding

1. Frames shorter than 8 bytes are discarded.
2. `TTL` must be `1..MESH_TTL` (8); `TTL = 0` or `TTL > 8` is discarded.
3. `Recipient Id = 255` is invalid for type 41. Use standard broadcast types for
   broadcast traffic.
4. Payload Size, frame length, and CRC are validated as in standard single-part
   messages. Invalid length or CRC discards the frame.
5. If `Next Node Id != local_address`, ignore the frame — it is not addressed to this
   node.
6. If `Next Node Id == local_address` and `Recipient Id == local_address`, deliver the
   message to the receive callback. The callback sees the original Sender Id, Message
   Id, Recipient Id, Next Node Id, remaining TTL, Message Flags, payload, and length.
7. If `Next Node Id == local_address` and `Recipient Id != local_address`, relay the
   message:
   - Decrement `TTL`. If it becomes `0`, discard it.
   - Resolve the next hop for `Recipient Id`. If no next hop is available, discard it.
   - Re-send the frame with `TTL - 1` and `Next Node Id = resolved hop`. Preserve
     Sender Id, Message Id, Recipient Id, Payload Size, Message Flags, payload, and
     CRC trailer unchanged.

#### Next-Hop Resolution

`known_devices` stores hop distances from the local node, not per-neighbor routes, so
it cannot derive a multi-hop next hop by itself. Type 41 therefore uses a route
resolver callback supplied by the application:

- `RouteNextHopCallback` receives `recipient_id`, returns the next node id, or `255`
  when no route exists.
- Default resolver (no callback configured): return the `next_hop_id` stored for
  `recipient_id` in `known_devices` (the neighbour that advertised it), or `255` when the
  recipient is unknown. A resolved hop equal to the local address is also treated as
  `255` (no route).
- The resolver is used both for relaying frames and for choosing the next hop in
  `send_mesh(...)`.
- A relayed frame is never accepted as delivered at an intermediate node, even if the
  recipient is also in the local known table.

#### Send API

`NanoMesh` exposes a dedicated send method for mesh unicast messages:

```cpp
void send_mesh(uint8_t destination_id, uint8_t flags,
               uint8_t *payload, uint16_t length, uint8_t ttl = MESH_TTL);
```

When the payload fits in a single frame, this sends type 41. Larger payloads are sent
as type 42 head plus type 43 continuations (see Section 5.5). `next_hop_id` is resolved
with the route resolver (Section 5.2, Next-Hop Resolution). Send-side validation rejects:
`destination_id == 255`, `destination_id == local_address`, unresolved next hop (`255`),
`ttl == 0` or `ttl > MESH_TTL`, length `0` or longer than `MULTIPART_PAYLOAD_LENGTH`
(256), and null payload. Message Id is allocated from the same `next_message_id` counter
as other outgoing messages.

### 5.3 Type 42: Multipart Mesh Unicast Head

Used when the payload does not fit in a type 41 frame. Starts a multipart unicast
assembly.

| Byte | Field | Notes |
|------|-------|-------|
| 0-5 | Shared Mesh Unicast Routing Header | Type = 42 |
| 6 | Payload Size | `uint8_t`; total payload bytes of the whole message; `0` encodes 256 |
| 7 | Message Flags | Same CRC encoding as standard messages (bits 0-1); applies to whole message |
| 8.. | Payload | First payload bytes of the message |

- Head payload capacity is **24 bytes** (`bytes 8..31`). No trailer bytes are carried
  in the head frame.
- `Payload Size` max is 256 (`0` encodes 256); literal size 0 is invalid.
- `MsgLength` must be at least `8 + min(Payload Size, 24)`; trailing frame bytes after
  the head chunk are ignored.
- `Recipient Id = 255`, `TTL = 0`, `TTL > MESH_TTL`, or a frame with invalid routing
  fields is discarded.
- Head routing fields `Sender Id`, `Message Id`, `Recipient Id`, `Message Flags`, and
  `Payload Size` are retained in the assembly. `Next Node Id` and `TTL` are per-frame
  routing fields and are not required for reassembly.

### 5.4 Type 43: Multipart Mesh Unicast Continuation

Carries one continuation part of a type 42 message. Every continuation frame carries
its own routing header so it can traverse the mesh independently.

| Byte | Field | Notes |
|------|-------|-------|
| 0-5 | Shared Mesh Unicast Routing Header | Type = 43; same `Sender Id`, `Message Id`, `Recipient Id` as the head |
| 6 (high nibble) | Part Index | Starts at `1`; head (type 42) is part `0` |
| 6 (low nibble) | Last Part Index | Index of the final part |
| 7.. | Payload | Continuation payload bytes |
| end | Trailer | CRC bytes per head's Message Flags; on final part only |

Payload capacity:

| Frame | Max payload |
|-------|-------------|
| Type 42 head | 24 |
| Type 43 non-final continuation | 25 (bytes `7..31`) |
| Type 43 final continuation, CRC none | 25 |
| Type 43 final continuation, CRC8 | 24 (25 minus 1 CRC byte) |
| Type 43 final continuation, CRC16 | 23 (25 minus 2 CRC bytes) |

#### Part Numbering and Reassembly

- Part `0` is the type 42 head. Continuations are numbered `1 .. Last Part Index`.
- A type 43 frame shorter than 7 bytes is discarded.
- The final continuation may carry zero payload bytes, e.g. when it carries only the
  CRC trailer (or when the previous part filled the payload).
- Continuations match an in-progress type 42 assembly by `(Sender Id, Message Id)`.
  A continuation with no matching assembly is discarded.
- The continuation's `Recipient Id` must equal the stored head's `Recipient Id`.
  Mismatch discards the assembly as a metadata conflict.
- `Part Index` must equal `next_part_index` (first continuation is `1`). Any other part
  index discards only the frame; the assembly remains.
- `Last Part Index` must be consistent across all continuations. Conflict discards the
  assembly.
- Assembly slots and timeout follow the standard multipart rules (Section 3.6): a fixed
  pool of **2** in-progress multipart messages shared with standard multipart types
  (and advertisements), and a **2-second timeout from the head frame** (not reset by
  continuations).
- Routing validation for each type 43 frame follows type 41: drop if `Next Node Id !=
  local_address`, relay if `Recipient Id != local_address` (decrement TTL, resolve next
  hop, preserve all other bytes), and process locally only when both `Next Node Id` and
  `Recipient Id` equal `local_address`.

#### Validation and Completion

1. Non-final continuation (`Part Index < Last Part Index`):
   - Remaining payload must be at least 25 bytes and frame length at least `7 + 25`;
     otherwise discard the assembly.
   - Copy 25 payload bytes from byte 7, advance offset by 25, increment
     `next_part_index`.
2. Final continuation (`Part Index == Last Part Index`):
   - Remaining payload must not exceed `25 - trailer_length`; frame length must be at
     least `7 + remaining + trailer_length`; otherwise discard the assembly.
   - Copy remaining payload bytes, verify CRC over the full reassembled payload using
     the head's Message Flags.
   - If CRC fails or total received payload does not equal head `Payload Size`, discard
     the assembly.
3. On success, deliver one `Message` to the receive callback: payload is the complete
   reassembled buffer, `payload_length` is the head `Payload Size`, and
   `destination_id`, `message_flags`, `source_id`, `message_id`, `message_type` come
   from the head. `ttl` reports the head frame's TTL and `next_hop_id` is
   `local_address` (delivered locally). Release the assembly slot.

### 5.5 Multipart Send Selection

For `send_mesh(...)`:

1. Compute `trailer_length` from `flags` (0, 1, or 2 bytes).
2. If `length <= 24 - trailer_length`, send one type 41 frame.
3. Otherwise send one type 42 head (24 payload bytes) and type 43 continuations:
   - `remaining = length - 24`
   - `last_part_index = (remaining + trailer_length + 24) / 25`
   - Each non-final continuation carries 25 payload bytes; the final continuation
     carries the remaining payload bytes plus the trailer.
   - `last_part_index` must fit in the 4-bit field (`1..15`). With a 256-byte payload
     and max 2-byte CRC16 trailer, the worst case is 10 continuations, so this fits.
4. All parts share the same `Message Id`, `Sender Id`, `Recipient Id`, `Message Flags`,
   initial `TTL`, and `Next Node Id`. Each continuation gets its own part byte at
   byte 6: `(part << 4) | last_part_index`.

Maximum payload across the whole message is `MULTIPART_PAYLOAD_LENGTH` (256 bytes).
Capacity check: head 24 + 14 non-final continuations x 25 + final continuation 25 =
399 bytes, so 256 bytes always fits within 16 total parts.

## 6. Implementation Notes

- `Message::MessageType` in `lib/NanoMesh/NanoMesh.h` defines values 1, 2, 3, 11, 12, 13,
  31, 32, 33, 41, 42, 43.
- Types 31–33 and 41–43 are handled by dedicated receive/send paths and are not passed
  through the standard single-part/head/tail parsers, because their byte layouts (no
  `Payload Size` at byte 3 or no Message Flags at the standard offset) differ.
- Standard direct messages (types 1, 2, 3, 11, 12, 13) remain available and are
  unaffected by mesh traffic.
- `Message::payload` points into the receive buffer for single-frame messages and into
  the reassembly slot for multipart messages; the slot is released right after the
  receive callback returns, so callbacks must copy the payload if it must outlive the
  callback.

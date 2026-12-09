# Native save container

Use `bin/run dump-save FILE.oasave` to inspect the section directory and records.
See [snapshot tests](../snapshots.md) for the live-state restoration coverage.
[Native replays](replay.md) share the container layout and use their own signature and sections.

## Container versions 1 and 2

All integers use little-endian byte order.
Floating-point fields use IEEE 754 binary64, and strings use UTF-8.
Simulation timestamps use the raw signed 64-bit [fixed-point time](../time.md) value.
All offsets are measured in bytes from the beginning of the file.

The 32-byte file header contains the following fields in order.

| Field | Type |
| --- | --- |
| Magic `OASAVE\r\n` | 8 bytes |
| Container version | u16 |
| Header size | u16 |
| Directory entry size | u16 |
| Directory entry count | u16 |
| Directory offset | u64 |
| Directory CRC-32 | u32 |
| Reserved | u32 |

Section payloads precede the directory.
Each directory entry starts with the four ASCII tag bytes, u16 schema version, u16 flags, u64 payload offset, u64 stored payload length and u32 stored payload CRC-32.
Version 1 follows these fields with a reserved u32 and stores a raw payload.
Version 2 follows these fields with a u32 codec and a u64 decoded length, for a 40-byte entry.
Codec 0 stores a raw payload, and codec 1 stores independently compressed blocks.
Each compressed block consists of a little-endian u32 stored length followed by the Qt compression frame, which contains a big-endian u32 decoded length and a zlib stream.
Blocks decode to 64 KiB except the last block, which decodes to the remaining section length.
Writers compress a section only if it saves space and keep `META` raw.
The compressed-section decoded size limit is 256 MiB.
The checksums cover exactly the stored section or directory bytes and use the IEEE CRC-32 polynomial.
Writers set reserved bytes to zero.
The directory ends at the end of the file, tags are unique and payloads are disjoint.
The save list uses the directory to read only `META`.

## Sections and fields

| Tag | Payload |
| --- | --- |
| `META` | Simulation time, speed and game settings |
| `STRS` | File-local string table required by indexed sections |
| `PLAY` | Player status, stocks, technologies, score and diplomacy |
| `VISI` | Explored tiles |
| `ENTS` | Entity identity, sampled position, health, build progress and transport links |
| `CURV` | Fixed-point position and facing keyframes in curve order |
| `ECON` | Market prices, tribute ledger and trade routes with pending arrivals |
| `PROD` | Production and research queues, paid costs and scheduled completions |
| `ACTN` | Optional rally points, activity gates, wildlife state and scheduled steps for gathering, movement, construction, repairs, healing, combat and transport arrivals |
| `AIST` | Controller profiles, pending orders and wakeups, decision memory, mission plans, and match limits and elapsed time |
| `TRIG` | Trigger progress, scheduled evaluations, mission state, script variables and scenario entity bindings |

Each section contains records up to the end of its payload.
A record or field starts with a u16 ID, u16 flags and u32 payload length.
Record payloads contain fields with unique IDs.
Record IDs are local to the section type, and field IDs are local to the record type.
The initial IDs and encoded types are defined by the schema in [save_load.cpp](../../../libopenage/gamestate/save_load.cpp).
The version 1 `STRS` section contains a u32 count followed by length-prefixed UTF-8 strings.
Indices are zero-based u32 values.
Version 2 of `PLAY`, `ENTS`, `ECON` and `PROD` stores string references in the same fields that held inline strings in version 1.
Version 2 production cost entries contain a u32 resource name index and an i64 amount.
Version 1 production costs contain a u32 resource name length, the UTF-8 name bytes and an i64 amount.
Version 2 of `VISI` stores the explored field as a row-major bitmap with one bit per tile, least-significant bit first, and zero padding in the last byte.
Version 1 stores each tile as the ASCII digit `0` or `1`.
The section version determines how the reader decodes each payload.
The order of repeated production records preserves queue and completion order.
The optional `ACTN` section uses the shared string table and preserves carried resources, depletion, gather phases, movement waypoints, arrivals and path retries.
Older saves still load and can animate the remaining position curves.
Gather orders are recoverable only when the save contains their state and scheduled steps.
`AIST` and `TRIG` are optional for backward compatibility and required for a reader to understand when present.
Runtime checkpoints store their structured binary fields inside tagged records.
`dump-save` and `pack-save` represent these fields in hexadecimal.
The loader rebases pending event deadlines and remaps references to recreated entities.
The loader restores activity nodes and primes their event gates again at the rebased deadlines.
It also restores the wildlife controller's decision memory and next wakeup.
The engine rebuilds live rendering state.

### Entity blocks

Version 3 of `ENTS` stores fixed-width rows in blocks ordered by increasing entity ID.
The section uses outer codec 0 so clients can seek directly to the block index and each block payload.
It begins with a u32 block count and a u32 row width, followed by 40-byte block entries.
Each entry contains first and last entity IDs (u64), the block offset from the beginning of the section (u64), stored byte length (u32), row count (u32), stored CRC-32 (u32), and codec (u32).
Block offsets and sizes identify contiguous payloads, and each block contains at most 910 rows.
Each block uses codec 0 or 1 independently and decodes to exactly its row count times 72 bytes.
IDs are strictly increasing within and across blocks and match the indexed endpoints.

The fields in each 72-byte row appear in this order.

| Offset | Type | Field |
| --- | --- | --- |
| 0 | u32 | Entity definition string index |
| 4 | u64 | Owner |
| 12 | binary64 × 3 | NE, SE and up coordinates |
| 36 | i64 | Health |
| 44 | i64 | Construction progress |
| 52 | u64 | Unpacked flag |
| 60 | u64 | Entity ID |
| 68 | u32 | Carrier reference string index |

Carrier references retain the version 2 representation, a decimal entity ID or an empty string.
Per-entity position and facing curves remain keyed by entity ID in `CURV`.
`dump-save` prints each block's absolute file offset and ID range before the corresponding entity records.
Readers continue to accept the tagged entity records in versions 1 and 2.

Flag bit 0 marks data required for loading.
A reader skips an unknown optional section, record or field and rejects an unknown required one.
Assign new IDs when adding information and retain previously assigned IDs and types.
Use the section schema version for incompatible changes confined to a section.
Use the container version for incompatible changes to header, directory or framing rules.

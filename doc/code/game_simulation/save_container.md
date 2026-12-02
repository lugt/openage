# Native save container

Use `bin/run dump-save FILE.oasave` to inspect the section directory and records.
See [snapshot tests](../snapshots.md) for the live-state restoration coverage.

## Container version 1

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
Each directory entry has a 32-byte prefix containing the four ASCII tag bytes, u16 schema version, u16 flags, u64 payload offset, u64 payload length, u32 payload CRC-32 and a reserved u32.
The checksums cover exactly the stored section or directory bytes and use the IEEE CRC-32 polynomial.
Writers set reserved bytes to zero.
The directory ends at the end of the file, tags are unique and payloads are disjoint.
The save list uses the directory to read only `META`.

## Sections and fields

| Tag | Payload |
| --- | --- |
| `META` | Simulation time, speed and game settings |
| `PLAY` | Player status, stocks, technologies, score and diplomacy |
| `VISI` | Explored tiles |
| `ENTS` | Entity identity, sampled position, health, build progress and transport links |
| `ECON` | Market prices, tribute ledger and trade routes |
| `PROD` | Production and research queues, paid costs and scheduled completions |

Each section contains records up to the end of its payload.
A record or field starts with a u16 ID, u16 flags and u32 payload length.
Record payloads contain fields with unique IDs.
Record IDs are local to the section type, and field IDs are local to the record type.
The initial IDs and encoded types are defined by the schema in [save_load.cpp](../../../libopenage/gamestate/save_load.cpp).
A production cost entry contains a u32 UTF-8 resource name length, the name bytes and an i64 amount.
The order of repeated production records preserves queue and completion order.

Flag bit 0 marks data required for loading.
A reader skips an unknown optional section, record or field and rejects an unknown required one.
Assign new IDs when adding information and retain previously assigned IDs and types.
Use the section schema version for incompatible changes confined to a section.
Use the container version for incompatible changes to header, directory or framing rules.

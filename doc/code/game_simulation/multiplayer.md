# Multiplayer simulation

An in-process match drives one initialized headless simulation for two player seats.
Each seat submits move intents with strictly increasing sequence numbers.
The match supplies the issuer and execution time when dispatching through the normal player-event path.
A result reports admission to the event loop.
Movement, collision, and pathfinding follow the normal simulation rules.

After each batch settles, the match publishes an immutable full view per seat.
The view contains a revision, simulation time, fog tiles, visible entities, and that seat's move results.
Each entity starts with a sampled position and facing at the view time.
Owned entities also include the ordered keyframes through the next quarter of a simulation second.
Enemy trajectories contain only the visible sample.
Replacing the view removes entities that left sight and replaces the previously published trajectories.

The in-process API has one simulation-thread owner.
The view contains movement and visibility data for the initial two-player test.
See the [target architecture](../architecture.md#goal-architecture) and [Curve operations](../curves.md).

Run the asset-backed regression with `bin/run test gamestate::tests::multiplayer_seat_views`.

## Local TCP demonstration

Start the two-seat host with `bin/run test -d gamestate::tests::multiplayer_loopback`.
The host logs its loopback port and runs for 30 seconds after it begins listening.
Start a client in another terminal with `bin/run test -d gamestate.multiplayer.client_demo PORT 0 --move 10 5`.
Use seat `1` for the second client.
The client reports snapshot revisions, entity identities and trajectory lengths, and move admission results.
The demonstration serves a fixed grass map with one villager per seat.

### Graphical client

Start the same TCP host and launch the graphical client with its port and seat in the environment.

```sh
OPENAGE_MULTIPLAYER_PORT=PORT OPENAGE_MULTIPLAYER_SEAT=0 bin/run test -d presenter::multiplayer_client_demo
```

Open a second client with seat `1`.
Left-click a blue unit to select it, then right-click a tile to move.
The tactical view draws the fog and entities published to that seat.
It samples the received position keyframes between updates and holds the last value once a curve ends.
Each newer snapshot replaces the previous view, including the trajectories and visible entity list.
The window uses the TCP view directly and can run in a process without a local simulation.
Use `presenter::multiplayer_client_input_demo` with the same environment to exercise selection and movement and exit after the receipt.
The main game Presenter, sprite rendering, and authenticated sessions require further integration.

### Wire format

Messages use a big-endian unsigned 32-bit payload length.
The first client payload contains the unsigned 16-bit version and unsigned 8-bit seat index.
Subsequent client payloads contain the unsigned 64-bit command sequence and entity ID, followed by signed 64-bit NE and SE coordinates.
The host assigns the issuer from the bound connection.
Protocol version 1 uses the engine's raw 16-bit fractional scale for time and coordinates.

A server snapshot contains version (u16), revision (u64), time (i64), width and height (u32 each), then one fog byte per tile in row-major order.
The entity count (u32) precedes entity records.
Each record contains ID and owner (u64 each), a position frame count (u32), frames of time and three coordinates (i64 each), a facing frame count (u32), and frames of time (i64) and angle (i32).
A result count (u32) precedes pairs of command sequence (u64) and admission flag (u8).

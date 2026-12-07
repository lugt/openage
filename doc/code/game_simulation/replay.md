# Native replay

A recording rebuilds the starting scenario, then submits player orders to the same event handlers as the original game.
Recorded batch boundaries preserve the order in which the event loop settles dependencies and refreshes visibility and economy.
Playback uses the stored AI profiles, fixed-point simulation times, and the original modpack load order and versions.
Replay files depend on the same engine behavior and converted game data.

Takeover consumes recorded batches up to the selected simulation time and discards every later recorded order.
The live simulation keeps its event queue and curves, including production and construction already scheduled by the recorded commands.
The selected human seat replaces its original AI controller, if any.
Optional replacement profiles assign fresh AI controllers to other seats, and original AI controllers on unlisted seats continue.

## Replay HUD

The upper-right controls can pause playback, change the observed seat, take over that seat, or save the current simulation checkpoint.
Eliminated seats remain available for observation.
A manual takeover uses the last processed batch and gives the selected human precedence over AI profiles for that seat.
The replay panels close when the simulation switches to live control.
Open an exported checkpoint with the in-game Save / Load menu or with `--load-save` on startup.
Supply the replay's original scenario and player setup on startup.
The snapshot serializes production queues but omits campaign trigger runtime and general pending events.
Use in-memory takeover when the game has active AI or requires the entire pending event queue.

The **Match data** panel is available in live games and replays.
It shows resource stockpiles, combat units, researched technologies, population and capacity, remaining health, completed building value, kills, losses, destroyed unit health and the game score.
Remaining health sums the current HP of living entities.
Completed building value uses the engine's scored resource cost.
Kills and losses count non-building units destroyed by an enemy player.
Destroyed unit health sums those units' maximum HP at death.
The combat totals are reconstructed during replay and are not included in native save checkpoints.

The performance tab measures the current session, including simulation batches, aggregate and per-seat AI timing, and the selected AI's phase timings.
Thread CPU time counts time spent on the simulation thread where the platform provides a CPU clock.
Elapsed time includes time when the simulation thread was not running.
Visibility and economy hit rates use successful cache lookups divided by all lookups of that cache.
The rejection rate uses rejected dispatches divided by all attempted dispatches.
The HUD shows a dash when a timing source or denominator is unavailable.

## Container versions 1 and 2

The replay uses the [native save container layout](save_container.md) with the distinct eight-byte signature `OAREPL\r\n`.
`RINF` and `CMDS` are required, and `CMDS` schema version 2 also requires `STRS`.

| Tag | Payload |
| --- | --- |
| `RINF` | Scenario FQON, player setup FQON, original AI JSON, ordered modpack ID and version pairs |
| `CMDS` | Event batches in strictly increasing simulation time |
| `STRS` | Command names, parameter names and string values for `CMDS` version 2 |
| `INIT` | Binary OASAVE checkpoint used instead of the scenario's initial entity state, required when present |

The checkpoint is restored through the native save loader before the first replay batch, using the original scenario and modpacks for terrain and player setup.
Recordings that start from a binary save use replay time zero at the checkpoint and preserve the exact input save bytes so entity-ID reconstruction is repeatable.
These recordings require a checkpoint without active AI.

Strings have a u32 byte length followed by their UTF-8 bytes.
The modpack list starts with a u32 count.
In schema version 1, each batch starts with a raw i64 simulation timestamp and a u32 command count.
In schema version 2, both the difference from the previous timestamp and the command count are unsigned LEB128 integers.
The first timestamp is relative to zero, and every batch is preserved, including those with zero commands.
In schema version 2, command names, parameter names and string values use u32 indices into `STRS`.
The string table uses the same representation as the native save container.
A command contains its event handler name, a u32 parameter count, and parameters in key order.
A parameter contains its name, a u8 type ID, and its value.
The codec in [replay.cpp](../../../libopenage/gamestate/replay.cpp) defines the supported handlers and representations.

See [Running openage](../../running.md#native-replays) for the commands and the in-game takeover control.

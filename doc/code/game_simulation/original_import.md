# Original save and replay import

The [archive inspector](../../running.md#original-definitive-edition-files) reads snapshot identity and object candidates for the supported DE layouts.
A converted campaign supplies the original filename, its seat mapping, its entity catalog and the original trigger IDs.
The filename and map dimensions are compatibility checks.
They do not identify a scenario revision.
A matching placement instance also requires agreement on its source type and owner.

Civilization tokens come from the variable-length player block in the snapshot.
Use the [tech tree catalog export](../../../scripts/tech_tree/catalog.py) to map these tokens to the converter's DAT IDs.
The original scenario's selected civilization remains a separate field so changes to a slot's civilization are visible.

## Replay inputs and snapshot state

The replay log supplies ordered inputs such as a construction order or a request to queue a unit.
A target order is classified after resolving the target's entity definition and capabilities.
A rally point sets a producer's destination.
An omitted actor selection must be resolved from the appropriate replay input state before dispatch.
These inputs may have been rejected or completed, so using them as saved pending jobs would change the match.

The [DE object parser](https://github.com/happyleavesaoc/aoc-mgz/blob/master/mgz/header/objects.py) gives reference layouts for action targets, timers, building work and production entries.
The [DE command parser](https://github.com/happyleavesaoc/aoc-mgz/blob/master/mgz/fast/actions.py) documents replay payloads.
The OpenAge inspector currently validates only the object prefix on the supported save versions.
The sizes and conditions in the object tail need validation across save versions and object classes before the tail is used for restoration.
The game opens native OpenAge saves for play.
Use `inspect-aoe2` to read Definitive Edition saves and check their bindings against converted scenarios.

| State to restore | Information needed from the original snapshot | OpenAge restore point |
| --- | --- | --- |
| Construction | Foundation instance and owner, completed work, associated builders and pending work | Build progress belongs in `ENTS`, and builder assignments and scheduled work belong in `ACTN`. |
| Gathering | Worker and resource instance IDs, phase, carried amount, drop-off and remaining event time | `ACTN` stores gather state, depletion and scheduled steps. |
| Production and research | Producer, subjects in order, active job time or work, and accounting for already paid costs | `PROD` stores the jobs and their scheduled completions. |
| Campaign logic | Original trigger IDs, state, runtime timers and variables | The inspector matches named original records and reports the raw state byte and decoded offset. |
| Computer players | Running AI script, rule and goal state, wakeups and pending orders | `AIST` restores native controllers. The original runtime state is undecoded and has no verified mapping to these controllers. |

Use controlled before-and-after snapshots with the same map and object IDs to validate the unknown fields.
A useful pair brackets one observable state change such as starting a foundation, switching resource targets, queuing a second unit, or firing a named trigger.
Offsets in the inspection JSON are relative to the decoded snapshot and can be passed to `--snapshot-range`.
Trigger evidence is left unresolved when the named records cannot be linked to the converted table.
Unnamed triggers do not yield a state byte through the name-based reader.

A playable conversion needs a verified active-object roster and references resolved against that roster.
See the [native save schema](save_container.md) for the record types accepted by the checkpoint loader.

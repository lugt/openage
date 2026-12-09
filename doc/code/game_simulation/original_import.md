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

## Import contract

The [implementation plan](original_import_plan.md) tracks task ownership boundaries, dependencies and milestone gates.
The first playable milestone targets the Wallace mission 1 DE 68.0 single-player sample and the controlled gathering case below.
Barbarossa DE 68.9 is a separate layout verification target.
Any other edition, save version or game mode requires its own evidence before it is declared playable.
The [Conquerors MGX specification](https://github.com/stefan-kolb/aoc-mgx-format) describes source IDs and recorded inputs.
Derive DE save offsets and record lengths from DE evidence.

1. Decode the source snapshot into a version-specific representation with provenance.
   Every gameplay record carries its source save version and decoded byte offset.
   Object records preserve seat, instance ID, definition ID, lifecycle state and typed references.
   The roster parser consumes each enclosing list through its terminator before marking its records verified.
2. Bind the snapshot to the converted scenario revision, player setup and entity definitions.
   Keep source identities through binding and resolve references after allocating all native entities.
   Preserve object class, ownership, resources and task order as separate fields.
3. Translate validated state into native save records and restore it through the existing OASAVE loader.
   Rebase deadlines against the restored simulation clock and preserve queue order, progress and costs already paid.
   Require explicit evidence for fields that change subsequent simulation.
4. Surface unsupported layouts, unresolved required references and unsupported runtime state with the source version, record location and reason when available.
   Publish an OASAVE only after validation and successful conversion.
   Use the same conversion entry point for CLI and launcher integration.

The representation above is a semantic contract.
The source parser and native writer own their respective byte layouts.
The existing inspector remains the entry point for examination of partial or candidate data.

## Acceptance cases

Record each source save's SHA-256, game build, map, seat, game time, input sequence and observation precision.
Keep expected values from an original-game observation or hand-authored fixture separate from inspector output.
Compare native IDs through the source-to-native identity mapping.
Report a case as pending while its expected observations are missing.

| Case | Controlled observation | Pass condition |
| --- | --- | --- |
| Object prefix | Hand-authored two-seat fixture with a projectile and two units | Exact counts, owner, instance, type, health and coordinates; duplicate instance IDs across seats receive no placement binding. |
| Live roster | Small original scenario with known units, one garrisoned unit and a removed object | Exact per-seat inventory and lifecycle states, correct carrier, zero missing required references and every list terminator consumed at its expected boundary. |
| Gather | One worker carrying C wood, stock W, no other income or spending; save immediately before delivery | Same worker, cargo and depot on load; first delivery changes stock to W+C and clears cargo exactly once. |
| Paid production | Two distinguishable jobs, first partly complete; record paid stock and observe both completions | Same initial stock, queue and order; each unit appears once, with no second debit. |
| Trigger | Save immediately before and after a one-shot reward | First save grants the recorded reward once; second save preserves it across reload without granting it again. |
| AI | Save during a known scripted timer with a pending order and repeat the original continuation | Restore the observable goal, actor, target and order sequence; compare the next decision at the precision established by the original runs. |

Compare the paused state first, then the state immediately before and after each observed event.
Use simulation time from each game and record a timing tolerance before the run based on the source clock resolution.
A seconds-only observation can establish ordering and a time interval; millisecond parity requires a finer reference.
Repeat passing cases after saving the imported world as OASAVE and loading it in a fresh process.

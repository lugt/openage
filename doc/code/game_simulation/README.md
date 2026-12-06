# Game Simulation

*Game simulation* is the engine subsystem that implements game mechanics and data structures
used for gameplay.

The subsystem only contains components that are strictly necessary to simulate a game. Everything else,
e.g. the [input system](/doc/code/input/), [rendering](/doc/code/renderer/),
networking or scripting, are handled as separate subsystems.

1. [Architecture](#architecture)
2. [Workflow](#workflow)

See [Multiplayer simulation](multiplayer.md) for the headless match driver and per-seat views.


## Architecture

![Game simulation overview UML](images/simulation_uml.svg)

The game simulation is instantiated from the main thread via a `GameSimulation` object.
This object controls the game loop, the current game session, and other simulation
parameters necessary to run the game.

The `Game` class represents a game session. Its instances store information about the
gamestate via a `GameState` object which includes references to objects inside the game world
(e.g. players or game entities). It also contains gameplay settings for the current session.

"Physical" objects in the game world are represented by `Terrain` and `GameEntity`. `Terrain`
is used to model the underlying map terrain, while [`GameEntity`](game_entity.md)
is used for every type of world object (e.g. units, buildings, trees, resources, ambience).


## Workflow

To initiate a game, a `GameSimulation` object must be created. This is usually done by
the `Engine` object in the main thread. On initialization, the game simulation automatically sets up
 several subcomponents required for running the game such as:

* [Event loop](/doc/code/event_system.md) for executing events
* Entity factory for creating game entities
* Mod manager for detecting/loading [openage modpacks](/doc/media/openage/modpacks.md)

After the `GameSimulation` object is initialized, modpacks that should be loaded in
the game session can be passed via the `set_modpacks(..)` method.

The game simulation loop is started using the `run()` method of the `GameSimulation` object.
`run()` should be run in its own thread with no other looping subsystems present. Before
the simulation loop is entered, the simulation sets up a new game session (as a `Game`
object). This loads the modpacks specified in the `set_modpacks(..)` method into the
session.

The logic of the simulation loop is quite simple as most of the execution happens in the
[event system](/doc/code/event_system.md). In every loop iteration, the current simulation time is fetched from the
[time subsystem](/doc/code/time.md). This time value is then passed to the simulation's
event loop which executes all events queued until this time.

## Temporary movement obstructions

Player movement checks dynamic occupancy while searching, allowing detours around occupied cells.
If only a statically valid route exists, the swept-footprint check clamps movement before the obstruction and schedules a replan after 0.25 simulation seconds.
A movement generation invalidates retries when another movement or stop replaces the order.
An order permits at most 120 replans; a permanent obstruction then ends with a warning rather than an endless event queue.
Occupancy still reserves planned positions rather than solving continuous collisions between moving trajectories.
With converted campaign assets, `bin/run test testing::movement_replanning` checks detours, retry, cancellation and two simultaneous movers without a renderer.
`bin/run test testing.wallace_golden.movement_golden` checks the existing Mission 1 stop/resume and split-army fixtures separately from full campaign progression.

## Player scores

See [Player scores](scoring.md) for the original resource-value formula, event accounting and leaderboard publication.

## Resource gathering

Right-click a resource with a selected villager to gather it.
Trees must be felled and herdable or hunted animals must be killed before they yield resources.
Each source starts with the amount specified by its game data.
The gather ability's rate determines the simulation time needed to transfer one unit from the source to the villager.
When the villager fills their carrying capacity or exhausts the source, they return to a reachable completed drop site that accepts the cargo.
Right-click a compatible drop site to deliver a partial load.
Resources enter the player's stockpile on delivery.
The bottom selection panel shows the selected villager's cargo or the selected source's remaining amount.

## Computer players

See [Computer player design](ai.md) for researched references, difficulty and action limits, economy coordination and AI golden contracts.

## Building placement

Choose a building from a villager's command panel or press its command-grid shortcut to enter placement mode.
A translucent sprite follows the cursor and snaps to the same tile anchor used by the construction order.
Press **R** to turn the placement angle by 90 degrees, then left-click to start construction.
Sprites with directional artwork show the selected facing.
Press Escape or right-click to cancel placement.

## Water travel and transport

Land and water units follow their respective navigation grids; both can cross passable shallows.
Place docks on a shoreline with access to open water.
Fishing ships collect fish and can build fishing traps on water.
Right-click a friendly transport with selected land units to board, then choose **Unload passengers** and click a landing site.
Passengers travel with the transport and die if it sinks.
Island discovery follows each player's explored tiles.

## Trade, tribute and resignation

Select a completed market to buy or sell food, wood or stone in lots of 100.
The shared market price changes after each exchange, and the displayed quotes include the player's fee.
Right-click another player's matching trade post with a trade cart or trade cog to set up a return route that earns gold at the home post.
Open the diplomacy panel from **Diplomacy** in the upper-right corner of the game.
The panel starts closed and closes again with the same button or Escape.
**Ally**, **Neutral**, and **Enemy** set your units' and buildings' stance towards the selected player.
Each player controls their own outgoing stances.
Trading requires a mutual alliance, as does sharing sight when the scenario enables allied vision.
Use **Tribute** in the diplomacy panel to send resources to another player after completing a market.
The same tribute event serves human and computer players and records the sender, recipient, amount and tax.
See [autonomous commerce](ai.md#autonomous-commerce-and-resignation) for computer-player behavior.
In chat, `/market <buy|sell> <food|wood|stone> [lots]` submits an exchange, and `/tribute <player-id> <food|wood|gold|stone> <amount>` sends an arbitrary amount.
Campaign triggers can apply scripted tribute and check tribute totals.
Confirm **Resign** in the game menu or enter `/resign confirm` to end control, cancel production and remove the player's entities.
The local player can continue watching after resigning.
Save files preserve both directions of diplomacy, market prices, tribute history, trade routes and cargo, player status and passengers aboard transports.
Earlier saves load with default market prices and empty tribute and trade records.

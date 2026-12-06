# How to run openage?

This document explains the different run modes in openage.

1. [Quickstart](#quickstart)
2. [Modes](#modes)
   1. [`game`](#game)
   2. [`main`](#main)
   3. [`test`](#test)
   4. [`convert`](#convert)
   5. [`convert-file`](#convert-file)
   6. [`convert-export-api`](#convert-export-api)
   7. [`codegen`](#codegen)


## Quickstart

After building the project with the commands

```
./configure
make
```

you can execute

```
bin/run
```

from the same subfolder. This automatically selects the [`game` mode](#game) as default
to start a new game instance and also creates all necessary configs.

If prompts appear, follow the instructions and choose what you think is best. It's
almost idiot-proof!


## Modes

Modes can be selected manually by appending the `bin/run` prompt with the mode name.

Use `bin/run dump-save FILE.oasave` to print a native save as text.
From the save file's directory, invoke `bin/run` through its relative or absolute path.

### `game`

```
bin/run game
```

Start the engine and immediately create a new game instance. This run mode is supposed
to jump straight into a game (or replay recording).

If no converted modpacks can be found, this mode will start with a prompt asking if
the user wants to convert any before initializing the game.

It's the default run mode.


### `main`

```
bin/run main
```

This run mode is supposed to start a main menu or launcher which allows configuring a
game. Neither of these are implemented at the moment, so `main` just does the same
thing as `game`.


#### Match data

Open **Match data** in the game HUD to see player statistics and simulation and AI timings while playing.
In the AI performance tab, select an AI row to inspect its phase-level timings.

#### Native replays

Start a game with `--record-replay FILE.oareplay` and quit from the game menu to write the recording.
During recording, open **Esc → Save Game Replay As** to export the completed portion to the save directory and continue recording.
In-game save and replay filenames default to the scenario, non-Gaia player count, and elapsed simulation time as hours, minutes, and seconds.
An existing filename gets a numeric suffix.
To watch it, pass `--play-replay FILE.oareplay`.
The recording supplies the original scenario and AI profiles.
Use the same converted modpacks as for the original game.

```sh
bin/run main --no-prompts --scenario --record-replay game.oareplay
bin/run main --no-prompts --play-replay game.oareplay
bin/run main --no-prompts --play-replay game.oareplay --headless
bin/run main --no-prompts --play-replay game.oareplay --headless --takeover-at 30 --replay-save at-30.oasave
bin/run main --no-prompts --scenario --load-save at-30.oasave
bin/run main --no-prompts --play-replay game.oareplay --replay-player 0 --takeover-at 30
```

While watching, select a player in the upper-right **Seat** menu to see their viewpoint.
Choose **Take over seat** to leave replay mode and play that seat, or **Save snapshot** to export the current state.
Open **Match data** to compare players or inspect AI and simulation timings.
`--replay-player` chooses the initial viewpoint and automatic takeover seat by ID, with player 0 as the default.
`--takeover-at` takes over automatically at the specified number of game seconds.
Use `--takeover-ai-config FILE.json` with playback to assign other seats to AI on takeover.
The file uses the `players` array from the [AI configuration](code/game_simulation/ai.md).
Other original AI controllers continue unless the human or a replacement profile takes their seat.

The Save / Load menu can export the current state to a native save under the same conditions as a live game.
In headless mode, `--replay-save` exports the state reached at `--takeover-at`, or the final state when no time is given.
Use `--load-save FILE.oasave` to continue from a save when starting the game.
Pass the same scenario and player setup used to start the original game.
For a game that started without a scenario, omit `--scenario`.
Use `--save-player ID` to control another seat, with player 0 as the default.
Use replay takeover to preserve pending simulation events in memory.
Console commands, fog overrides, and loading saves are disabled during recording and playback.

### `test`

```
bin/run test
```

Used for running [tests and engine demos](code/testing.md). These show off selected
subsystems of the engine.


### `convert`

```
bin/run convert
```

Runs the [asset conversion](media_convert.md) subsystem which creates openage modpacks
from original game installations.


### `convert-file`

```
bin/run convert-file
```

Allows converting single media files using the original game formats to open formats
(PNG for graphics, OPUS for sounds).


### `convert-export-api`

```
bin/run convert-export-api
```

Exports the [openage modding API](nyan/README.md) nyan objects to a modpack that can
be loaded by the engine.

This is supposed to be temporary solution until the modding API is finalized. Currently,
the modding API nyan objects are hardcoded into the converter. In the future, the
modding API modpack should be part of the engine config which is loaded by both the engine
the converter subsystem as a single source of truth.


### `codegen`

```
bin/run codegen
```

Runs the code generation logic for the build process. In particular, this generates code
for [mako](https://www.makotemplates.org/) templates and creates the test lists for the
[testing](code/testing.md) subsystem.

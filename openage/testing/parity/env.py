# Copyright 2026+ the openage authors. See copying.md for legal info.

"""RL-ready reset/step environment sharing the differential parity schema and live GameSimulation."""

from __future__ import annotations

import json
from typing import Any, Self

from .schema import Checkpoint, CommandOutcome


class OpenAgeEnv:
    """Stateful event-driven openage environment with reset(), step(), save(), and load().

    Shares the exact command and checkpoint schema used by the DE <-> openage
    differential parity framework so mechanism tests and RL policies use one contract.
    """

    def __init__(self, asset_overlay: str = "") -> None:
        self._asset_overlay = asset_overlay
        self._handle: int | None = None
        self._seq: int = 0

    def reset(self, scenario: dict[str, Any], seed: int = 0) -> Checkpoint:
        """Create a fresh GameSimulation from scenario config and return the initial checkpoint."""
        self.close()
        from ...gamestate.tests import parity_session_open  # ty: ignore[unresolved-import]

        payload = dict(scenario)
        payload["seed"] = seed
        handle, obs_json = parity_session_open(json.dumps(payload), self._asset_overlay)
        self._handle = int(handle)
        self._seq = 0
        return Checkpoint.from_dict(json.loads(obs_json))

    def step(
        self,
        actions: list[dict[str, Any]] | None = None,
        decision_interval_s: float = 1.0,
    ) -> tuple[Checkpoint, list[CommandOutcome]]:
        """Submit actions and advance the event-driven simulation by decision_interval_s."""
        if self._handle is None:
            raise RuntimeError("OpenAgeEnv.step() called before reset()")
        from ...gamestate.tests import parity_session_advance  # ty: ignore[unresolved-import]

        commands = []
        for act in actions or []:
            self._seq += 1
            cmd = dict(act)
            cmd.setdefault("seq", self._seq)
            commands.append(cmd)

        req = {"dt": float(decision_interval_s), "commands": commands}
        raw = json.loads(parity_session_advance(self._handle, json.dumps(req)))
        outcomes = [CommandOutcome.from_dict(c) for c in raw["command_results"]]
        checkpoint = Checkpoint.from_dict(raw["checkpoint"])
        return checkpoint, outcomes

    def save_checkpoint(self) -> bytes:
        """Serialize the live simulation into native .oasave bytes."""
        if self._handle is None:
            raise RuntimeError("OpenAgeEnv.save_checkpoint() called before reset()")
        from ...gamestate.tests import parity_session_save_bytes  # ty: ignore[unresolved-import]

        return bytes(parity_session_save_bytes(self._handle))

    def load_checkpoint(self, snapshot: bytes) -> Checkpoint:
        """Restore native .oasave bytes into the live simulation and return its checkpoint."""
        if self._handle is None:
            raise RuntimeError("OpenAgeEnv.load_checkpoint() called before reset()")
        from ...gamestate.tests import parity_session_load_bytes  # ty: ignore[unresolved-import]

        obs_json = parity_session_load_bytes(self._handle, snapshot)
        return Checkpoint.from_dict(json.loads(obs_json))

    def close(self) -> None:
        """Release the underlying C++ GameSimulation session."""
        if self._handle is not None:
            from ...gamestate.tests import parity_session_close  # ty: ignore[unresolved-import]

            parity_session_close(self._handle)
            self._handle = None

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

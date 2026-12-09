# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Differential parity testing framework and RL-ready step interface for openage vs AoE II: DE."""

from .bridge_adapter import (
    analyze_replay_coverage,
    normalize_aoe2control_trace,
)
from .comparator import (
    ComparisonReport,
    Divergence,
    compare_save_reload,
    compare_traces,
)
from .env import OpenAgeEnv
from .schema import (
    DEFAULT_GENIE_TO_FQON,
    Checkpoint,
    CommandOutcome,
    EntityState,
    ParityTrace,
    PlayerState,
    ToleranceConfig,
    compute_trace_sha256,
)

__all__ = [
    "DEFAULT_GENIE_TO_FQON",
    "Checkpoint",
    "CommandOutcome",
    "ComparisonReport",
    "Divergence",
    "EntityState",
    "OpenAgeEnv",
    "ParityTrace",
    "PlayerState",
    "ToleranceConfig",
    "analyze_replay_coverage",
    "compare_save_reload",
    "compare_traces",
    "compute_trace_sha256",
    "normalize_aoe2control_trace",
]

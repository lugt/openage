# Copyright 2026+ the openage authors. See copying.md for legal info.

"""Differential trace comparator locating first divergence and tracking observability gaps."""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Any

from .schema import (
    Checkpoint,
    CommandOutcome,
    EntityState,
    ParityTrace,
    PlayerState,
    ToleranceConfig,
)


@dataclass(frozen=True)
class Divergence:
    """Single mismatch between reference (DE) and candidate (openage) traces."""

    at_s: float
    scope: str
    field: str
    reference: Any
    candidate: Any
    command_seq: int | None = None
    command_type: str | None = None
    command_accepted_ref: bool | None = None
    command_accepted_cand: bool | None = None
    detail: str = ""


@dataclass
class ComparisonReport:
    """Structured parity evaluation report separating passes, divergences, and coverage gaps."""

    reference_engine: str
    candidate_engine: str
    checked_fields: int = 0
    divergences: list[Divergence] = field(default_factory=list)
    unobserved: list[str] = field(default_factory=list)
    unmapped: list[str] = field(default_factory=list)

    @property
    def passed(self) -> bool:
        return len(self.divergences) == 0

    @property
    def first_divergence(self) -> Divergence | None:
        return self.divergences[0] if self.divergences else None

    def summary(self) -> str:
        status = "PASS" if self.passed else "FAIL"
        lines = [
            f"[{status}] {self.reference_engine} vs {self.candidate_engine}: "
            f"checked={self.checked_fields} divergences={len(self.divergences)} "
            f"unobserved={len(self.unobserved)} unmapped={len(self.unmapped)}"
        ]
        if self.first_divergence is not None:
            d = self.first_divergence
            lines.append(
                f"First divergence at t={d.at_s:.2f}s [{d.scope}.{d.field}]: "
                f"ref={d.reference!r} cand={d.candidate!r} "
                f"(cmd_seq={d.command_seq}, cmd_type={d.command_type})"
            )
            if d.detail:
                lines.append(f"  detail: {d.detail}")
        return "\n".join(lines)


def _compare_command_outcomes(
    ref_cmds: list[CommandOutcome],
    cand_cmds: list[CommandOutcome],
    tol: ToleranceConfig,
    report: ComparisonReport,
) -> None:
    if len(ref_cmds) != len(cand_cmds):
        report.divergences.append(
            Divergence(
                at_s=ref_cmds[0].at_s if ref_cmds else 0.0,
                scope="commands",
                field="count",
                reference=len(ref_cmds),
                candidate=len(cand_cmds),
                detail="Reference and candidate command outcome lengths differ.",
            )
        )
        return

    for ref, cand in zip(ref_cmds, cand_cmds, strict=True):
        scope = f"command[seq={ref.seq},type={ref.type}]"
        report.checked_fields += 1
        if ref.type != cand.type:
            report.divergences.append(
                Divergence(
                    at_s=ref.at_s,
                    scope=scope,
                    field="type",
                    reference=ref.type,
                    candidate=cand.type,
                    command_seq=ref.seq,
                    command_type=ref.type,
                )
            )
            continue

        report.checked_fields += 1
        if abs(ref.at_s - cand.at_s) > tol.time_s:
            report.divergences.append(
                Divergence(
                    at_s=ref.at_s,
                    scope=scope,
                    field="at_s",
                    reference=ref.at_s,
                    candidate=cand.at_s,
                    command_seq=ref.seq,
                    command_type=ref.type,
                )
            )

        report.checked_fields += 1
        if ref.accepted != cand.accepted:
            report.divergences.append(
                Divergence(
                    at_s=ref.at_s,
                    scope=scope,
                    field="accepted",
                    reference=ref.accepted,
                    candidate=cand.accepted,
                    command_seq=ref.seq,
                    command_type=ref.type,
                    command_accepted_ref=ref.accepted,
                    command_accepted_cand=cand.accepted,
                    detail=f"ref_reason={ref.reason!r}, cand_reason={cand.reason!r}",
                )
            )

        if ref.type == "build" and (ref.accepted or cand.accepted):
            report.checked_fields += 1
            if sorted(ref.foundation_tiles) != sorted(cand.foundation_tiles):
                report.divergences.append(
                    Divergence(
                        at_s=ref.at_s,
                        scope=scope,
                        field="foundation_tiles",
                        reference=sorted(ref.foundation_tiles),
                        candidate=sorted(cand.foundation_tiles),
                        command_seq=ref.seq,
                        command_type=ref.type,
                        command_accepted_ref=ref.accepted,
                        command_accepted_cand=cand.accepted,
                        detail="Building foundation footprint tiles diverged.",
                    )
                )

        if ref.resources_after is not None and cand.resources_after is not None:
            for res_name in sorted(set(ref.resources_after) | set(cand.resources_after)):
                rv = ref.resources_after.get(res_name)
                cv = cand.resources_after.get(res_name)
                if rv is None or cv is None:
                    report.unobserved.append(f"{scope}.resources_after.{res_name}")
                    continue
                report.checked_fields += 1
                if abs(rv - cv) > tol.resource_stockpile:
                    report.divergences.append(
                        Divergence(
                            at_s=ref.at_s,
                            scope=scope,
                            field=f"resources_after.{res_name}",
                            reference=rv,
                            candidate=cv,
                            command_seq=ref.seq,
                            command_type=ref.type,
                            command_accepted_ref=ref.accepted,
                            command_accepted_cand=cand.accepted,
                        )
                    )


def _last_command_before(cmds: list[CommandOutcome], at_s: float) -> CommandOutcome | None:
    last: CommandOutcome | None = None
    for cmd in cmds:
        if cmd.at_s <= at_s + 1e-9:
            last = cmd
    return last


def _compare_player(
    at_s: float,
    pid: str,
    ref: PlayerState,
    cand: PlayerState,
    tol: ToleranceConfig,
    last_cmd: CommandOutcome | None,
    report: ComparisonReport,
) -> None:
    scope = f"checkpoint[{at_s:.2f}s].player[{pid}]"
    for res_name in sorted(set(ref.resources) | set(cand.resources)):
        rv = ref.resources.get(res_name)
        cv = cand.resources.get(res_name)
        if rv is None or cv is None:
            report.unobserved.append(f"{scope}.resources.{res_name}")
            continue
        report.checked_fields += 1
        if abs(rv - cv) > tol.resource_stockpile:
            report.divergences.append(
                Divergence(
                    at_s=at_s,
                    scope=scope,
                    field=f"resources.{res_name}",
                    reference=rv,
                    candidate=cv,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                )
            )

    for attr in ("population", "population_capacity", "researched_techs"):
        rv = getattr(ref, attr)
        cv = getattr(cand, attr)
        if rv is None or cv is None:
            report.unobserved.append(f"{scope}.{attr}")
            continue
        report.checked_fields += 1
        if rv != cv:
            report.divergences.append(
                Divergence(
                    at_s=at_s,
                    scope=scope,
                    field=attr,
                    reference=rv,
                    candidate=cv,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                )
            )


def _compare_entity(
    at_s: float,
    case_id: str,
    ref: EntityState,
    cand: EntityState,
    tol: ToleranceConfig,
    last_cmd: CommandOutcome | None,
    report: ComparisonReport,
) -> None:
    scope = f"checkpoint[{at_s:.2f}s].entity[{case_id}]"

    # Discrete exact fields
    for attr in ("missing", "dead", "owner", "carried_resource", "footprint_tiles"):
        rv = getattr(ref, attr)
        cv = getattr(cand, attr)
        if rv is None or cv is None:
            report.unobserved.append(f"{scope}.{attr}")
            continue
        report.checked_fields += 1
        if rv != cv:
            report.divergences.append(
                Divergence(
                    at_s=at_s,
                    scope=scope,
                    field=attr,
                    reference=rv,
                    candidate=cv,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                )
            )

    # Position check
    if ref.pos is None or cand.pos is None:
        if not (ref.missing and cand.missing):
            report.unobserved.append(f"{scope}.pos")
    else:
        report.checked_fields += 1
        dist = math.hypot(ref.pos[0] - cand.pos[0], ref.pos[1] - cand.pos[1])
        if dist > tol.position_tiles:
            report.divergences.append(
                Divergence(
                    at_s=at_s,
                    scope=scope,
                    field="pos",
                    reference=ref.pos,
                    candidate=cand.pos,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                    detail=f"euclidean_delta={dist:.4f} > tol={tol.position_tiles}",
                )
            )

    # Bounded integer fields
    bounded_fields = (
        ("hp", tol.hp),
        ("carried_amount", tol.carried_amount),
        ("resource_remaining", tol.resource_remaining),
        ("build_progress", tol.build_progress),
    )
    for attr, limit in bounded_fields:
        rv = getattr(ref, attr)
        cv = getattr(cand, attr)
        if rv is None and cv is None:
            continue
        if rv is None or cv is None:
            report.unobserved.append(f"{scope}.{attr}")
            continue
        report.checked_fields += 1
        if abs(rv - cv) > limit:
            report.divergences.append(
                Divergence(
                    at_s=at_s,
                    scope=scope,
                    field=attr,
                    reference=rv,
                    candidate=cv,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                    detail=f"delta={abs(rv - cv)} > tol={limit}",
                )
            )


def _compare_checkpoints(
    ref_ckpts: list[Checkpoint],
    cand_ckpts: list[Checkpoint],
    ref_cmds: list[CommandOutcome],
    tol: ToleranceConfig,
    report: ComparisonReport,
) -> None:
    if len(ref_ckpts) != len(cand_ckpts):
        report.divergences.append(
            Divergence(
                at_s=ref_ckpts[0].at_s if ref_ckpts else 0.0,
                scope="checkpoints",
                field="count",
                reference=len(ref_ckpts),
                candidate=len(cand_ckpts),
                detail="Reference and candidate checkpoint counts differ.",
            )
        )
        return

    for ref, cand in zip(ref_ckpts, cand_ckpts, strict=True):
        last_cmd = _last_command_before(ref_cmds, ref.at_s)
        report.checked_fields += 1
        if abs(ref.at_s - cand.at_s) > tol.time_s:
            report.divergences.append(
                Divergence(
                    at_s=ref.at_s,
                    scope=f"checkpoint[{ref.at_s:.2f}s]",
                    field="at_s",
                    reference=ref.at_s,
                    candidate=cand.at_s,
                    command_seq=last_cmd.seq if last_cmd else None,
                    command_type=last_cmd.type if last_cmd else None,
                )
            )

        for pid in sorted(set(ref.players) | set(cand.players)):
            if pid not in ref.players or pid not in cand.players:
                report.unmapped.append(f"checkpoint[{ref.at_s:.2f}s].player[{pid}]")
                continue
            _compare_player(ref.at_s, pid, ref.players[pid], cand.players[pid], tol, last_cmd, report)

        for case_id in sorted(set(ref.entities) | set(cand.entities)):
            if case_id not in ref.entities or case_id not in cand.entities:
                report.unmapped.append(f"checkpoint[{ref.at_s:.2f}s].entity[{case_id}]")
                continue
            _compare_entity(
                ref.at_s, case_id, ref.entities[case_id], cand.entities[case_id], tol, last_cmd, report
            )


def compare_traces(
    reference: ParityTrace,
    candidate: ParityTrace,
    tolerances: ToleranceConfig | None = None,
) -> ComparisonReport:
    """Compare a reference trace (e.g. DE baseline) against a candidate trace (openage)."""
    tol = tolerances or ToleranceConfig()
    report = ComparisonReport(
        reference_engine=reference.engine,
        candidate_engine=candidate.engine,
    )
    _compare_command_outcomes(reference.command_results, candidate.command_results, tol, report)
    _compare_checkpoints(reference.checkpoints, candidate.checkpoints, reference.command_results, tol, report)
    report.divergences.sort(key=lambda d: (d.at_s, d.command_seq or -1))
    return report


def compare_save_reload(
    trace: ParityTrace,
    tolerances: ToleranceConfig | None = None,
) -> ComparisonReport:
    """Compare uninterrupted checkpoints against save/reloaded suffix checkpoints in the same trace."""
    if trace.save_reload_at_s is None:
        raise ValueError("Trace does not contain save_reload_at_s suffix data.")
    tol = tolerances or ToleranceConfig(
        time_s=0.0,
        position_tiles=0.001,
        resource_stockpile=0,
        carried_amount=0,
        resource_remaining=0,
        build_progress=0,
        hp=0,
    )
    suffix_cmds = [c for c in trace.command_results if c.at_s > trace.save_reload_at_s]
    suffix_ckpts = [c for c in trace.checkpoints if c.at_s >= trace.save_reload_at_s]
    ref_suffix = ParityTrace(
        engine=f"{trace.engine}:uninterrupted",
        command_results=suffix_cmds,
        checkpoints=suffix_ckpts,
    )
    cand_suffix = ParityTrace(
        engine=f"{trace.engine}:reloaded",
        command_results=trace.reloaded_command_results,
        checkpoints=trace.reloaded_checkpoints,
    )
    return compare_traces(ref_suffix, cand_suffix, tolerances=tol)

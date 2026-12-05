# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Stage 1 partitioning: plan, simulate, predict, persist, apply, recheck.

Order (each step only when the previous one passed):
  1. read the raw GPT, plan from it (partition.plan), simulate the result;
  2. prediction gate on the simulated table (predict.run) for every existing install and the new one;
  3. persist the plan, the predicted verdicts and the sha256 of the table it was made for (fsync) BEFORE the first command;
  4. apply: every created partition's raw entry is recorded in the state before the next command;
  5. recheck the prediction on the real re-read table.
A state that already holds a plan can only resume that plan: stage 1 never plans afresh over a half-done run.
"""
import hashlib
import os
import sys
from dataclasses import dataclass
from typing import Callable, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gptread  # noqa: E402
import partition  # noqa: E402
import predict  # noqa: E402
import state as state_mod  # noqa: E402


@dataclass
class Env:
    read_gpt: Callable[[], "gptread.Gpt"]  # raw read of the whole disk's GPT (accept.read_gpt)
    slots: Callable[[], List[Tuple[str, dict]]]  # [(install name, slot)] of every existing install
    new_slot_ids: Optional[Callable[[], dict]] = None  # {"vgid","nguid","eui64"} of the install being created
    resolve: Optional[Callable] = None  # GUID -> device (devmap.resolve bound to the right disk)
    whole: str = "disk0"  # the disk the GPT was read from
    predict: bool = True  # False is honoured only for a 512-byte disk image with OB_TEST_IMAGE=1 (derive models 4096-byte disks)


def _allowed(opts):
    """Container placement changes nothing in the table: only `window` passes (`apple-entries` refuses); gap placement allows both."""
    return predict.STRICT if (opts or {}).get("placement") == "container" else predict.ALLOWED


def _verdict_list(vs):
    return [[v.install, v.verdict, v.allowed] for v in vs]


def _use_predict(env, gpt):
    return env.predict or not (gpt.lba == 512 and os.environ.get("OB_TEST_IMAGE") == "1")


def _all_slots(env, gpt, pp):
    slots = list(env.slots())
    if env.new_slot_ids is not None:
        ids = env.new_slot_ids()
        slots.append(("new", predict.new_slot(gpt, pp, ids["vgid"], ids["nguid"], ids["eui64"])))
    return slots


def preview(env: Env, opts, out=print):
    """Read-only: the plan the install would carry out, the prediction on the simulated table, and the exact commands, printed
    before the typed word. Raises partition.PlanRefused / predict.PredictRefused / gptread.GptError (nothing was written)."""
    g = env.read_gpt()
    slots = env.slots()
    pp = partition.plan(g, [s for _, s in slots], opts)
    sim = partition.simulate(g, pp)
    pre = predict.run(sim, _all_slots(env, sim, pp), "before-write", _allowed(opts)) if _use_predict(env, sim) else []
    for w in pp.warnings:
        out("warning: %s" % w)
    if pp.container:
        out("plan: container %s, free %d bytes, needs %d; no partition command, the GPT stays byte for byte as it is" %
            (pp.container["ref"], pp.container["free"], pp.container["need"]))
    if pp.resize:
        out("plan: shrink the macOS container: last LBA %d -> %d (%d bytes)" %
            (pp.resize["old_last"], pp.resize["new_last"], int([s for s in pp.steps if s.kind == "resize"][0].cmd[-1][:-1])))
    for p in pp.parts:
        out("plan: %-5s LBA %d-%d (%d bytes)" % (p.name, p.first, p.last, p.nbytes))
    for st in pp.steps:
        out("plan: step %-10s %s" % (st.id, " ".join(st.cmd)))
    for v in pre:
        out("prediction: %s -> %s" % (v.install, v.verdict))
    return pp, pre


def _gpt_digests(g):
    raw = gptread.encode(g)
    return hashlib.sha256(raw).hexdigest(), hashlib.md5(raw).hexdigest()


def run_container_placement(env: Env, state_path, opts, out=print) -> int:
    """Container placement: no partition plan is applied and no command is run. The table is read, planned (`partition.plan` returns
    a plan without steps), predicted (every verdict must be `window`), and recorded with `placement`, `container_ref` and
    `container_store_guid`; the record is `complete` at once. A later run only compares the table with the recorded digest.
    0 ok, 2 refused (nothing was written)."""
    try:
        st = state_mod.load(state_path)
    except state_mod.StateError as e:
        out("REFUSED: %s" % e)
        return 2
    rec = st.get("partition")
    try:
        if rec is not None:
            bad = _container_record_problem(rec, opts)
            if bad:
                out("REFUSED: the state file's partition record: %s" % bad)
                return 2
            g = env.read_gpt()
            if _gpt_digests(g)[0] != rec["gpt_sha256"]:
                out("REFUSED: the GPT is not the one stage 1 recorded (it changed between runs); nothing was written. "
                    "If the stub volumes exist, take them back with `obinstall remove --stub-only`")
                return 2
            out("stage 1 container placement already recorded; the GPT is unchanged")
            return 0
        g = env.read_gpt()
        slots = env.slots()
        pp = partition.plan(g, [s for _, s in slots], opts)
        pre = predict.run(g, _all_slots(env, g, pp), "before-write", predict.STRICT) if _use_predict(env, g) else []
        sha, md5 = _gpt_digests(g)
        for w in pp.warnings:
            out("warning: %s" % w)
        for v in pre:
            out("prediction: %s -> %s" % (v.install, v.verdict))
        rec = {"plan": pp.to_dict(), "gpt_sha256": sha, "gpt_md5": md5, "verdicts": _verdict_list(pre), "created": {}, "done": [],
               "status": "complete", "placement": "container", "container_ref": pp.container["ref"],
               "container_store_guid": pp.container["store_guid"]}
        state_mod.update(state_path, partition=rec)  # durable before the first volume is created
        state_mod.mark(state_path, "partitioned")
    except (partition.PlanRefused, predict.PredictRefused, gptread.GptError) as e:
        out("REFUSED: %s" % e)
        return 2
    except Exception as e:  # reading the disk failed: nothing was written
        out("REFUSED: %s" % e)
        return 2
    out("stage 1 container placement recorded in %s; no partition command is run" % rec["container_ref"])
    return 0


def _container_record_problem(rec, opts):
    """Why a stored partition record is not the container-placement record of this run, or ""."""
    if not isinstance(rec, dict) or rec.get("placement") != "container":
        return "it is not a container-placement record (placement %r); not mixing placements" % (rec.get("placement") if isinstance(rec, dict) else None)
    if rec.get("created") or rec.get("plan", {}).get("steps") or rec.get("plan", {}).get("parts"):
        return "it carries partition steps or created partitions; a container-placement record never does"
    if rec.get("status") != "complete" or not isinstance(rec.get("gpt_sha256"), str):
        return "it is not complete"
    want = (opts.get("container") or {}).get("ref")
    if want and rec.get("container_ref") != want:
        return "it was made for container %s, the running macOS's is %s" % (rec.get("container_ref"), want)
    return ""


def recheck_container(env: Env, state_path, opts, out=print) -> int:
    """After the stage 1 hooks: the table must still be byte for byte the recorded one and the prediction unchanged.
    0 ok, 4 stopped (the `remove --stub-only` hint is printed)."""
    hint = "take the stub group back with `obinstall remove --stub-only`"
    try:
        rec = state_mod.load(state_path).get("partition")
        g = env.read_gpt()
        if not isinstance(rec, dict) or _gpt_digests(g)[0] != rec.get("gpt_sha256"):
            out("STOPPED: the GPT changed during stage 1 (container placement must leave it as it was); %s" % hint)
            return 4
        pp = partition.PartPlan.from_dict(rec["plan"])
        pre = [predict.Verdict(i, v, a) for i, v, a in rec["verdicts"]]
        if _use_predict(env, g):
            predict.recheck(pre, g, _all_slots(env, g, pp), predict.STRICT)
    except (predict.PredictChanged, predict.PredictRefused, gptread.GptError, state_mod.StateError, KeyError, ValueError, OSError) as e:
        out("STOPPED: %s; %s" % (e, hint))
        return 4
    out("GPT unchanged (sha256 %s); prediction after stage 1 matches" % rec["gpt_sha256"][:12])
    return 0


def run_partition(run, env: Env, state_path, opts, out=print) -> int:
    """0 ok, 2 refused before any write, 4 stopped or failed after a write (rollback hint printed), 6 interrupted."""
    if opts.get("placement") == "container":
        return run_container_placement(env, state_path, opts, out)
    try:
        st = state_mod.load(state_path)
    except state_mod.StateError as e:
        out("REFUSED: %s" % e)
        return 2
    rec = st.get("partition")
    try:
        if rec is None:
            g = env.read_gpt()
            slots = env.slots()
            pp = partition.plan(g, [s for _, s in slots], opts)
            sim = partition.simulate(g, pp)
            pre = predict.run(sim, _all_slots(env, sim, pp), "before-write") if _use_predict(env, sim) else []
            rec = {"plan": pp.to_dict(), "gpt_sha256": hashlib.sha256(gptread.encode(g)).hexdigest(),
                   "verdicts": _verdict_list(pre), "created": {}, "done": [], "status": "planned"}
            for w in pp.warnings:
                out("warning: %s" % w)
            for p in pp.parts:
                out("plan: %-5s LBA %d-%d (%d bytes)" % (p.name, p.first, p.last, p.nbytes))
            for v in pre:
                out("prediction: %s -> %s" % (v.install, v.verdict))
            state_mod.update(state_path, partition=rec)  # durable before the first command
        else:
            pp = partition.PartPlan.from_dict(rec["plan"])
            if rec.get("status") == "complete":
                out("stage 1 partitioning already complete; nothing to do")
                return 0
            out("resuming the stored partition plan (nothing is planned afresh)")
            pre = [predict.Verdict(i, v, a) for i, v, a in rec["verdicts"]]
    except (partition.PlanRefused, predict.PredictRefused, gptread.GptError) as e:
        out("REFUSED: %s" % e)
        return 2
    except Exception as e:  # reading the disk failed (sysinfo.Refused and friends): nothing was written
        out("REFUSED: %s" % e)
        return 2

    def persist(**kw):
        cur = state_mod.load(state_path)
        cur["partition"].update(kw)
        state_mod.save(state_path, cur)

    def on_record(name, raw_hex):
        cur = state_mod.load(state_path)
        cur["partition"]["created"][name] = {"guid": raw_hex[32:64], "raw": raw_hex}
        state_mod.save(state_path, cur)

    def on_step(step_id):
        cur = state_mod.load(state_path)
        d = cur["partition"]["done"]
        if step_id not in d:
            d.append(step_id)
        state_mod.save(state_path, cur)

    persist(status="applying")
    done = set(rec.get("done", []))
    try:
        final = partition.apply(pp, env.read_gpt, run, env.resolve, done, on_step, on_record, whole=env.whole)
        post = predict.recheck(pre, final, _all_slots(env, final, pp)) if _use_predict(env, final) else []
    except partition.ApplyInterrupted as e:
        out("INTERRUPTED: %s" % e)
        return 6
    except KeyboardInterrupt:
        out("INTERRUPTED between steps; re-run to resume, or `obinstall remove --stub-only` to roll back")
        return 6
    except (partition.ApplyError, predict.PredictChanged, predict.PredictRefused, gptread.GptError) as e:
        out("STOPPED after a write: %s" % e)
        out("roll back with `obinstall remove --stub-only` (it deletes exactly what the state file recorded)")
        persist(status="stopped")
        return 4
    persist(status="complete", verdicts_after=_verdict_list(post))
    state_mod.mark(state_path, "partitioned")
    out("stage 1 partitioning complete; prediction after the write matches")
    return 0

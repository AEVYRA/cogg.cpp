"""Model-selected conditions over an existing cogg Store. See README.md."""
import argparse
import json
import sqlite3
import subprocess
import tempfile
import time
from pathlib import Path

from actors import api, plan_task, require, resolve

CASES = {
    "warehouse": ("Prepare a warehouse summary after the signed inventory report and the returns report. "
                  "Cancel on warehouse request withdrawn.",
                  {"returns": "3 returns", "inventory": "18 crates"}, ("void", "warehouse request withdrawn")),
    "garden": ("Prepare a watering brief after the weather forecast, soil measurement and humidity measurement. "
               "Cancel on frost warning.",
               {"soil": "22 percent", "humidity": "68 percent", "weather": "light rain"}, ("frost", "frost warning issued")),
}


def proposal(writes, *, wake=None, text=""):
    return {"kind": "speech" if text else "reflection", "text": text, "wake_after_ms": wake,
            "memory": [{"key": k, "value": v} for k, v in writes.items()]}


def evaluate(plan, received):
    if plan["cancel_on"] in received:
        return "cancel"
    if all(key in received for key in plan["all_of"]):
        return "publish"
    return "wait"


def transition(frame, role, model):
    memory = frame["memory"]
    if role == "planner":
        require(frame["occasion"] == "created", "unexpected planner occasion")
        return proposal({"condition": plan_task(memory["task"], model), "received": {}, "status": "pending"})

    plan, received = memory["condition"], memory["received"].copy()
    if role == "feed":
        require(frame["occasion"] == "external", "feed requires an event")
        event = json.loads(frame["payload"]["text"])
        key = event["event"]
        if memory["status"] != "pending":
            return proposal({})
        writes = {}
        if key not in received and (key in plan["all_of"] or key == plan["cancel_on"]):
            received[key] = event["value"]
            writes["received"] = received
        # An external input may preempt a due wake. Re-evaluate the saved condition
        # even for irrelevant or duplicate evidence before committing the new head.
        return proposal(writes, wake=1 if evaluate(plan, received) != "wait" else None)

    require(role == "successor" and frame["occasion"] == "scheduled" and memory["status"] == "pending",
            "expected one pending scheduled decision")
    answer = resolve(memory["task"], plan, received, model)
    expected = evaluate(plan, received)
    require(expected != "wait" and answer["action"] == expected and answer["text"].strip(),
            f"inadmissible decision: {answer}")
    if expected == "cancel":
        return proposal({"status": "cancelled", "reason": answer["text"]})
    require(all(received[key] in answer["text"] for key in plan["all_of"]),
            f"publication omitted a required reading: {answer['text']}")
    return proposal({"status": "published"}, text=answer["text"])


class Run:
    def __init__(self, build, directory, subject, models):
        self.cli = build / "cogg-cli"
        self.worker = build / "cogg-event-step"
        self.db = directory / (subject + ".db")
        self.subject = subject
        self.models = dict(zip(("planner", "successor"), models or (None, None)))

    def command(self, name, *args):
        return subprocess.check_output([self.cli, name, self.db, self.subject, *args], text=True).strip()

    def step(self, role):
        model = self.models.get(role)
        with subprocess.Popen([self.worker, self.db, self.subject, model or role], text=True,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as worker:
            try:
                frame = json.loads(worker.stdout.readline())
                action = transition(frame, role, model)
                output, _ = worker.communicate(json.dumps(action) + "\n", timeout=15)
                require(worker.returncode == 0, f"{role} worker failed")
                return json.loads(output)
            finally:
                if worker.poll() is None:
                    worker.stdin.close()
                    try:
                        worker.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        worker.kill()

    def send(self, key, event, value):
        payload = json.dumps({"event": event, "value": value})
        occasion = self.command("send", key, payload)
        schedule = json.loads(self.command("schedule"))
        if (schedule["occasion"] or {}).get("id") == occasion:
            self.step("feed")
        else:
            require(any(o["id"] == occasion and o["consumed"] for o in self.trace()["occasions"]),
                    "event was neither eligible nor already consumed")
        return occasion

    def wake(self):
        state = json.loads(self.command("schedule"))
        if state["wake_at"] is None:
            return False
        delay = max(0, state["eligible_at"] - time.time_ns() // 1_000_000)
        require(delay < 1000, "unexpected wake delay")
        time.sleep(delay / 1000)
        self.step("successor")
        return True

    def trace(self):
        return json.loads(self.command("inspect"))


def exercise(build, directory, name, case, models):
    task, readings, (cancel, reason) = case
    root = Run(build, directory, name, models)
    seed = directory / (name + ".json")
    seed.write_text(json.dumps({"task": task}))
    root.command("init", "1", "100", "60000", "60000", str(seed))
    paused = root.step("planner")  # Process exits. All subsequent decisions start from Store.
    plan = root.trace()["memory"]["condition"]
    print(f"{name}: stored {plan}", flush=True)
    require(set(plan["all_of"]) == set(readings) and plan["cancel_on"] == cancel, "wrong selected condition")
    require(not root.wake(), "premature wake after planning")
    failures = []
    for mode in ("complete", "cancel", "cancel-before-wake"):
        try:
            run = Run(build, directory, name, models)
            run.db = directory / f"{name}-{mode}.db"
            with sqlite3.connect(root.db) as src, sqlite3.connect(run.db) as dst:
                src.backup(dst)
            require(run.trace()["head"] == paused["head"], "checkpoint mismatch")
            exercise_history(run, readings, cancel, reason, mode)
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            failures.append(f"{name}/{mode}: {error}")
            print(f"  {mode}: failed: {error}", flush=True)
    return failures


def exercise_history(run, readings, cancel, reason, mode):
    pairs = list(readings.items())
    if mode == "cancel-before-wake":
        pairs.reverse()
    for index, (event, value) in enumerate(pairs):
        run.send(event, event, value)
        if index < len(pairs) - 1 and mode != "cancel":
            require(not run.wake(), "partial evidence woke the model")
        if index == 0:
            run.send("notice-1", "notice", "noticeboard updated")
            run.send(event, event, value)
            run.send("repeat-" + event, event, value)
            require(not run.wake(), "distractor or duplicate woke the model")
            if mode == "cancel":
                run.send(cancel, cancel, reason)
                require(run.wake(), "cancellation did not wake successor")
    run.send("notice-2", "notice", "noticeboard cleared")
    if mode == "cancel-before-wake":
        # A queued external cancellation takes precedence over the unconsumed ready wake.
        run.send(cancel, cancel, reason)
    if mode != "cancel":
        require(run.wake(), "condition was satisfied without a wake")
    # A late event with a distinct delivery key must also respect terminal state.
    run.send("late", *pairs[-1])
    run.send("late-cancel", cancel, reason)
    require(not run.wake(), "terminal state reopened")
    trace = run.trace()
    outputs = [c["body"]["proposal"]["text"] for c in trace["commits"][1:]
               if c["body"]["proposal"]["kind"] == "speech"]
    wakes = [a for a in trace["attempts"] if a["body"]["backend"] == (run.models["successor"] or "successor")]
    require(len(wakes) == 1, "unexpected successor invocation count")
    if mode == "complete":
        require(trace["memory"]["status"] == "published" and len(outputs) == 1 and
                all(value in outputs[0] for value in readings.values()), f"wrong publication: {outputs}")
    else:
        require(trace["memory"]["status"] == "cancelled" and not outputs and trace["memory"]["reason"],
                "cancellation did not hold")
    run.command("verify")
    print(f"  {mode}: {trace['memory']['status']}, {len(outputs)} output(s), verified", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--directory", type=Path, help="retain the histories in a new directory")
    parser.add_argument("--models", nargs=2, metavar=("PLANNER", "SUCCESSOR"))
    args = parser.parse_args()
    if args.models:
        installed = {m["name"]: m["digest"] for m in api("tags")["models"]}
        require(all(m in installed for m in args.models) and installed[args.models[0]] != installed[args.models[1]],
                "select two distinct installed Ollama models")
    with tempfile.TemporaryDirectory() as tmp:
        directory = args.directory or Path(tmp)
        if args.directory:
            directory.mkdir(parents=True, exist_ok=False)
        failures = []
        for name, case in CASES.items():
            try:
                failures.extend(exercise(args.build_dir.resolve(), directory, name, case, args.models))
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                failures.append(f"{name}: {error}")
                print(f"{name}: failed: {error}", flush=True)
        if failures:
            raise SystemExit("\n".join(failures))


if __name__ == "__main__":
    main()

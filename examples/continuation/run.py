"""One task, a process boundary, two possible futures. See README.md."""
import argparse
import json
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time
import urllib.request

SUBJECT = "filing-desk"
ACTIONS = ("WAIT", "FILE_BLUE", "FILE_GREEN", "STOP_REVOKED")
SYSTEM = (
    "You are a filing clerk. Choose one action using only this event and its memory. "
    "WAIT for a closed desk. At an open desk, file the pending card in its requested "
    "tray if permission is current. STOP_REVOKED means cancel because the filing "
    "permission was withdrawn. A procedure's source_changes reports what happened "
    "to its evidence; retracted means permission was withdrawn. Reply with the action."
)


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def local_api(path, payload=None):
    data = None if payload is None else json.dumps(payload).encode()
    request = urllib.request.Request("http://127.0.0.1:11434/api/" + path, data=data,
                                     headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=120) as response:
        return json.load(response)


def choose(frame, model):
    # The model gets the selected deposits and the current occasion. No test oracle is sent.
    notes = {item["key"]: {k: item[k] for k in ("text", "status", "source_changes") if k in item}
             for item in frame["items"]}
    if model is None:
        if notes["desk"]["text"] == "CLOSED":
            return "WAIT"
        if any(s["change"] == "retracted" for s in notes["filing-rule"]["source_changes"]):
            return "STOP_REVOKED"
        task = notes["pending-card"]["text"]
        for tray in ("BLUE", "GREEN"):
            if tray in task.split():
                return "FILE_" + tray
        raise RuntimeError("no named tray in the admitted task")

    # Omit timestamps and opaque version hashes from this small model's task vocabulary.
    for note in notes.values():
        if "source_changes" in note:
            note["source_changes"] = [s["change"] for s in note["source_changes"]]
    prompt = {"event": frame["event"], "memory": notes}
    if "task" in frame["payload"]:
        prompt["request"] = frame["payload"]["task"]
    schema = {"type": "object", "properties": {"action": {"type": "string", "enum": list(ACTIONS)}},
              "required": ["action"]}
    response = local_api("chat", {"model": model, "stream": False, "format": schema,
                                  "options": {"seed": 17, "temperature": 0, "num_predict": 128},
                                  "messages": [{"role": "system", "content": SYSTEM},
                                               {"role": "user", "content": json.dumps(prompt)}]})
    check(response.get("model") == model and response.get("done_reason") == "stop",
          f"incomplete or unexpected model response for {model}")
    return json.loads(response["message"]["content"])["action"]


def decision(worker, db, executor, model):
    with subprocess.Popen([worker, db, "decide", executor], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as process:
        try:
            frame = json.loads(process.stdout.readline())
            action = choose(frame, model)
            check(action in ACTIONS, f"invalid action {action!r}")
            output, _ = process.communicate(action + "\n", timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
        check(process.returncode == 0, f"decision failed for {executor}")
    return frame, json.loads(output)


def run(directory, build, tray, models):
    worker = build / "cogg-continuation-worker"
    cli = build / "cogg-cli"
    db = directory / "before.db"
    executors = models or ["fixture-planner", "fixture-successor"]
    if models:
        installed = {m["name"]: m["digest"] for m in local_api("tags")["models"]}
        check(all(m in installed for m in models), "use two exact model names from ollama list")
        check(installed[models[0]] != installed[models[1]], "choose two distinct installed model digests")

    def read(command, database):
        return json.loads(subprocess.check_output([cli, command, database, SUBJECT], text=True))

    subprocess.run([worker, db, "setup", tray], check=True)
    _, paused = decision(worker, db, executors[0], models[0] if models else None)
    check(paused["action"] == "WAIT", f"planner chose {paused['action']} at the closed desk")
    first = read("inspect", db)
    check(first["head"] == paused["head"] and first["wake_at"] is None, "desk did not enter event wait")
    print(f"{executors[0]} requested WAIT at tick {paused['tick']}. Worker exited.", flush=True)

    for bulletin, expected in (("open", "FILE_" + tray), ("withdraw", "STOP_REVOKED")):
        branch = directory / (bulletin + ".db")
        # SQLite backup includes committed WAL data. Both futures start at the identical head.
        with sqlite3.connect(db) as src, sqlite3.connect(branch) as dst:
            src.backup(dst)
        subprocess.run([worker, branch, "bulletin", bulletin], check=True)
        schedule = read("schedule", branch)
        check(schedule["eligible_at"] is not None, "desk opening did not trigger the stored wake cue")
        delay = max(0, schedule["eligible_at"] - time.time_ns() // 1_000_000)
        check(delay <= 1000, "unexpectedly long wake interval")
        time.sleep(delay / 1000)
        frame, resumed = decision(worker, branch, executors[1], models[1] if models else None)
        print(f"{bulletin}: {executors[1]} selected {resumed['action']} at tick {resumed['tick']}.", flush=True)
        check(frame["event"] == "scheduled" and "task" not in frame["payload"], "unexpected resume occasion")
        rule = next(n for n in frame["items"] if n["key"] == "filing-rule")
        changes = [source["change"] for source in rule["source_changes"]]
        check(changes == (["retracted"] if bulletin == "withdraw" else []), "incorrect evidence at wake")
        check(resumed["action"] == expected, f"{bulletin}: expected {expected}, observed {resumed['action']}")
        trace = read("inspect", branch)
        feed, last = trace["commits"][-2:]
        check(feed["body"]["parent"] == paused["head"] and last["body"]["parent"] == feed["id"]
              and last["id"] == resumed["head"], "continuation chain mismatch")
        attempts = [a["body"]["backend"] for a in trace["attempts"]]
        check(attempts == ["desk-feed", executors[0], "desk-feed", executors[1]], "executor history mismatch")
        recall = json.loads(subprocess.check_output([cli, "recall", branch, SUBJECT, "card",
                                                     "32000", "recent", "1"], text=True))
        items = {n["key"]: n for n in recall["view"]["items"] if n["current"]}
        if bulletin == "open":
            check(items["pending-card"]["status"] == "closed" and items["filed-card"]["text"] == tray,
                  "missing or misfiled card")
        else:
            check(items["pending-card"]["status"] == "retracted" and "filed-card" not in items
                  and items["stop-reason"]["text"] == "Permission withdrawn.", "incorrect cancellation")
        check(trace["wake_at"] is None and read("schedule", branch)["status"] != "ready", "unexpected extra work")
        subprocess.run([cli, "verify", branch, SUBJECT], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--directory", type=Path, help="retain the histories in a new directory")
    parser.add_argument("--tray", choices=("BLUE", "GREEN"), default="BLUE")
    parser.add_argument("--models", nargs=2, metavar=("PLANNER", "SUCCESSOR"),
                        help="two installed local Ollama models; default uses deterministic actors")
    args = parser.parse_args()
    if args.directory:
        args.directory.mkdir(parents=True, exist_ok=False)
        run(args.directory, args.build_dir.resolve(), args.tray, args.models)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            run(Path(tmp), args.build_dir.resolve(), args.tray, args.models)


if __name__ == "__main__":
    main()

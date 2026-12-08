# Resume a pending filing job after an executor change

A clerk receives one request to file a card in a particular tray. The desk is
closed. Choosing `WAIT` stores the open task, a wake condition and
a procedure citing the filing permission. The worker process exits.

The driver takes two SQLite backups of that same checkpoint. In each copy a
desk bulletin records the opening and wakes the subject because its saved
condition matches. One bulletin also withdraws the filing permission. A fresh
worker admits a scheduled occasion under the second executor. It receives the
pending task from memory. The withdrawn permission appears in the procedure's
`source_changes`. The user request is submitted only once, before the backup.

## Run locally

From the repository root with the usual C++ build dependencies and Python 3:

```sh
cmake -S . -B build-continuation -DCOGG_CONTINUATION_EXAMPLE=ON
cmake --build build-continuation --target cogg-cli cogg-continuation-worker -j2
python3 examples/continuation/run.py --build-dir build-continuation --tray GREEN
```

The default run uses deterministic actors and works offline. The same driver
can ask two installed Ollama models to select actions. Supply the exact model
names listed by your local Ollama server on port 11434. The driver checks that
their installed digests differ. For example, with these two models installed:

```sh
python3 examples/continuation/run.py --build-dir build-continuation \
  --models qwen2.5:0.5b qwen2.5:3b --tray BLUE --directory filing-run
build-continuation/cogg-cli inspect filing-run/withdraw.db filing-desk
```

The directory must be new. Without that option the run uses temporary files.
A wrong choice fails the run and is printed. The driver checks the committed
tray or cancellation reason, shared parent, executor history, final idle state
and both verified histories. Change the initial tray to repeat the run with a
different required result.

The four actions and the desk-opening condition are part of this example
application. Filing a card writes a record to its SQLite store. The models
select an action from the admitted evidence. The host implements those actions
and supplies the desk observations. This measures a bounded continuation task
with a known condition and a small action set.

In a local run with Qwen2.5 0.5B planning and Qwen2.5 3B taking over,
the first model chose to wait on both tray assignments. The successor selected
the requested tray on opening and stopped on withdrawal for both assignments.
During development the same models also filed too early or stopped with a
valid permit under different prompt wording. These two public cases exercise
the example and can be repeated with other models.

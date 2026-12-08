# A model chooses what will wake its successor

The planner receives a task and the same catalog of eight named events in every
case. It chooses the set of events that must all arrive and one event that cancels
the job. The host checks that the names exist and the two conditions are disjoint,
then commits the plan to Store. For example, the warehouse task needs the inventory
and returns reports, and a withdrawal cancels it. The watering brief needs three
different observations and has a different cancellation condition.

The first worker exits. Each event then passes through a fresh worker, which
evaluates the saved condition against received observations. The successor model
is invoked only on a scheduled wake. It sees the task, plan and evidence from
Store and proposes either a summary or a cancellation reason. The host validates
the proposed action; a published summary must contain every required reading
verbatim. The speech and terminal state are committed in the same transition.
The reason is recorded silently when the job is cancelled. A failed model
decision fails the experiment and leaves the task available for diagnosis.

## Reproduce

From the repository root, with the usual C++ dependencies and Python 3:

```sh
cmake -S . -B build-events -DCOGG_CONTINUATION_EXAMPLE=ON
cmake --build build-events --target cogg-cli cogg-event-step -j2
python3 examples/event_conditions/run.py --build-dir build-events
```

The default actors are deterministic fixtures. To exercise real models, give the
exact names of two distinct models already installed on your local Ollama server:

```sh
python3 examples/event_conditions/run.py --build-dir build-events \
  --models "$PLANNER" "$SUCCESSOR" --directory event-run
build-events/cogg-cli inspect event-run/warehouse-complete.db warehouse
```

Each task is submitted once through the initial state. Three SQLite backups of
the same planned head exercise completion, cancellation between reports, and
cancellation after the final report but before publication. The driver also sends
unrelated events, replays a delivery, repeats evidence under a new delivery key,
and sends a report and a cancellation after settlement. It checks every partial
prefix on the completion path, the number of successor calls and committed speech
records, the actual summary contents, the terminal state and the verified history.

The host implements a bounded event language, with first observation per event
and serialized delivery. Conditions and prompts are shared across domains; the
specific predicate comes from the planner. Cancellation processed before a
publication wins; later deliveries preserve an already committed result. Exactly
once here counts a speech record in one Store history. Delivery to an external
recipient would require its own acknowledgement and deduplication contract.

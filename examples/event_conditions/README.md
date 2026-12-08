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

## Observed local results

Each column below covers three independent histories of one task: publication
after all reports, cancellation after the first report, and cancellation between
readiness and publication. Both tasks used the same prompts and event catalog.
The two Ollama models were `qwen2.5:3b-instruct-q4_K_M` (357c53fb659c) and
`gemma4:e2b` (7fbdbf8f5e45). Each model chose the correct stored plan for both
tasks when it was the planner.

| Planner → successor | Warehouse | Watering |
| --- | --- | --- |
| Qwen → Gemma | 3/3 | 2/3 |
| Gemma → Qwen | 1/3 | 0/3 |

As successor, Gemma cancelled the watering publication on a frost warning that
had never arrived. Qwen attempted to publish in all four cancellation histories.
Its watering summary also changed “22 percent” to “22%” and “68 percent” to
“68%”, failing the verbatim reading check. Each rejected proposal left the task
pending with zero speech records. The deterministic reference actors passed all
six histories. These counts describe the two prompts and model builds exercised.

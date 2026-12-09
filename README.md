# cogg.cpp

[![C++ kernel](https://github.com/AEVYRA/cogg.cpp/actions/workflows/build.yml/badge.svg)](https://github.com/AEVYRA/cogg.cpp/actions/workflows/build.yml)
[![Local model adapter](https://github.com/AEVYRA/cogg.cpp/actions/workflows/llama.yml/badge.svg)](https://github.com/AEVYRA/cogg.cpp/actions/workflows/llama.yml)

A C++20 runtime for AI agents with durable state, bounded scheduling and
recoverable model execution.

`cogg.cpp` stores an agent's state, memory, inbox and logical clock in SQLite.
A model proposes a transition; the kernel checks its limits and commits accepted
changes atomically to a SHA-256 history chain. After a process crash, the host
can reopen the database and continue from the last committed state. Interrupted
inference may run again and produce different text.

**Status: experimental, v0.15.0.** The project originated in the Physalia Gyre
research program and can be embedded independently. Logical clocks and stored
self-state are runtime mechanisms; they do not establish subjective experience.

## What it provides

- **Durable transitions:** atomic state and inbox updates, idempotent input,
  admission accounting and verifiable commit history.
- **Bounded waking & event-watches:** model-requested wake times constrained by
  host intervals and attempt quotas, plus kernel-evaluated event-watches
  (`all_of`, `any_of`, `cancel_on`, deadlines) with zero premature LLM wakes.
- **Typed actions & crash-safe effect journal:** `kind="action"` proposals,
  multi-round `ActionRuntime` (`include/cogg/actions.hpp`) and durable
  `effect_receipts` preventing duplicate external side-effects after a crash.
- **Memory:** typed deposits (`fact`, `episode`, `task`, `summary`, `procedure`,
  `prospective`), protected open tasks, version-aware lexical + synonym/semantic
  retrieval and source-linked compaction.
- **Executor choices:** a native CPU/GPU [llama.cpp](https://github.com/ggml-org/llama.cpp)
  adapter (`n_gpu_layers`, `main_gpu`), optional Ollama/Chat Completions adapters,
  a `<1 ms` subcortical `PreAdmissionGate` (`Noul` fast-path), or a custom C++ backend.
- **Recovery:** compatible native KV checkpoints can be restored; missing or
  incompatible caches cause reconstruction from committed state. HTTP
  executors reconstruct context and do not transfer native KV.
- **Optional host modules:** guarded self-state, a separate terminal client
  and host, and image observation with retained memory.

## Actions, event-watches, fast gate and GPU offload in v0.15

Subjects can propose typed external tool calls (`Proposal::kind == "action"`,
`Proposal::actions`) and register declarative event-watches (`Proposal::watch`
or `Store::watch`). `ActionRuntime` records SHA-256 `effect_receipts` per
committed `(subject, commit, action_id)` before advancing, replaying completed
receipts after an abrupt process crash so side-effects execute at-most-once per
durable receipt. `Store::deliver_signal` evaluates `all_of` / `any_of` /
`cancel_on` conditions directly inside SQLite without waking any model until a
watch settles or expires. Hosts can attach a `<1 ms` `PreAdmissionGate`
(`defer`, `settle_silent` via `cogg-noul/v1`, or dynamic `preferred_executor`
tier promotion), and `LlamaOptions` supports GPU layer offload (`n_gpu_layers`,
`main_gpu`). Existing schema-5 commit hashes remain unchanged.

## Procedure evidence in v0.14

A recalled procedure lists the sources that have been replaced or retracted as of
the view's head. Hosts can inspect the new versions and decide whether the procedure
still applies. See [procedure source changes](docs/MEMORY.md#procedure-source-changes).

[Run the continuation example](examples/continuation/README.md) to follow one task
through a process exit, an executor change and two possible outcomes after a desk opens.

## Core and memory improvements in v0.13

`Runtime`, `RoutedRuntime` and `SelfRuntime` now share a unified attempt
execution engine (`execute_attempt` / `StepResult`) with consistent deadline,
cancellation, abstention and failure-scope accounting. `Store::set_transition_guard`
and `install_self_guard` allow hosts to enforce transition invariants directly inside
`Store::commit` before SQL commit, and `SelfRuntime` maintains a head-checked
incremental self-state cache with $O(1)$ tip verification (`Store::verify_head`).

Memory v0.13 adds grounded `procedure` deposits (requiring explicit non-summary
source evidence in the subject chain), `prospective` cues, and a semantic/synonym
retrieval lane (`hybrid` / `semantic` strategies, `MemoryPolicy::synonyms` and
`MemoryPolicy::semantic_scorer`). See [Kernel](docs/KERNEL.md),
[Self-state](docs/SELF_STATE.md) and [Memory](docs/MEMORY.md).

## Recovery improvements in v0.12

Repeated, explicitly classified invalid outcomes can now settle an occasion with
an auditable null transition, allowing later inbox messages to proceed. The
retry limit is fixed at subject creation (three for new subjects, zero disables);
existing subjects retain their prior behavior. Transport, timeout, unknown
backend and storage failures keep the input pending. See [Kernel](docs/KERNEL.md)
for failure scope, wake behavior and the `disposed` result.

History verification avoids rewriting all old versions of a superseded memory
key. Routed execution verifies a subject once per runtime, while full forensic
verification remains available through `Store::verify`.

## Embedding improvements in v0.11

Recover one request by its idempotency key, read bounded history pages, open a
database read-only, and explicitly recover from task memory pressure. See
[request recovery and memory budgets](docs/EMBEDDING_RECOVERY.md) for examples.
Existing schema-5 histories keep their original records.

## Build

Dependencies: C++20 compiler, CMake 3.20+, SQLite3 with FTS5, OpenSSL libcrypto
and nlohmann/json 3.10+. CI runs on Ubuntu 24.04.

```sh
sudo apt-get install g++ cmake ninja-build libsqlite3-dev libssl-dev nlohmann-json3-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

The default build needs no model service. Python 3 enables additional process
tests. [Dockerfile.build](Dockerfile.build) provides a Debian build environment.

| CMake option | Enables |
|---|---|
| `COGG_LLAMA=ON` | Pinned native libllama backend; downloads its source at configure time |
| `COGG_HTTP=ON` | Ollama and Chat Completions; requires libcurl 7.85+, Python 3 for tests |
| `COGG_SELF=ON` | Host-authorized self-state policy |
| `COGG_TUI=ON` | Linux host and terminal client; downloads pinned FTXUI |
| `COGG_PERCEPTION=ON` | POSIX image host module; requires HTTP |
| `COGG_SANITIZE=ON` | AddressSanitizer and UndefinedBehaviorSanitizer |

Options default to OFF. See [validation](docs/VALIDATION.md) for the full CI
configuration and real-model tests.

## Try the CLI

This demo uses a deterministic backend. Run it with a new database:

```sh
./build/cogg-cli init demo.db explorer 100 100 60000
./build/cogg-cli send demo.db explorer greeting-1 "Hello, world!"
./build/cogg-cli run demo.db explorer 5 100
./build/cogg-cli inspect demo.db explorer
./build/cogg-cli verify demo.db explorer
```

For actual inference, follow [Local models](docs/LOCAL_MODELS.md) or
[HTTP executors](docs/EXECUTORS.md). For an interactive session, see
[Terminal interface](docs/TUI.md).

## Embed and explore

The [embedding tutorial](docs/GETTING_STARTED.md) introduces `cogg::Store`,
`cogg::Backend` and `cogg::Runtime`. Public headers live in
[`include/cogg`](include/cogg). The [documentation index](docs/README.md) covers
each implemented module; [ARCHITECTURE.md](ARCHITECTURE.md) preserves the broader
research roadmap and includes proposals beyond the current implementation.

Current limits include lexical retrieval misses on unindexed phrasing,
model-dependent answer quality, and incomplete long-duration scheduling
validation. Audio, subject signatures and broader cognitive integration remain
research work. See [validation and limitations](docs/VALIDATION.md).

## Contributing and license

See [CONTRIBUTING.md](CONTRIBUTING.md) for checks and issue reports.
MIT; see [LICENSE](LICENSE). Dependencies retain their own licenses.

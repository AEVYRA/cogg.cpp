#pragma once

#include "cogg/kernel.hpp"
#include "cogg/routing.hpp"
#include <map>
#include <set>
#include <string>
#include <vector>

namespace cogg {

struct ToolOutput {
    bool ok = true;
    json result = json::object();
};

using ToolHandler = std::function<ToolOutput(const ActionCall& call, millis timeout_ms,
                                             const std::function<bool()>& cancelled)>;

struct ToolSpec {
    std::string name;
    std::string description;
    json parameters_schema = {{"type", "object"}};
};

// Host-owned deterministic tool table. Models propose ActionCalls; only the host
// invokes handlers and records durable EffectReceipts in Store.
class ToolRegistry {
public:
    void add(std::string name, ToolHandler handler, std::string description = "",
             json parameters_schema = {{"type", "object"}});
    bool has(const std::string& name) const;
    ToolOutput invoke(const ActionCall& call, millis timeout_ms = 30000,
                      const std::function<bool()>& cancelled = {}) const;
    json describe() const;
private:
    struct Entry {
        ToolSpec spec;
        ToolHandler handler;
    };
    std::map<std::string, Entry> tools_;
};

#if defined(__unix__) || defined(__APPLE__)
// Spawns executable directly (no shell), writes one JSON line {"id","tool","arguments"}\n
// to stdin, and reads one bounded JSON output object {"ok":bool,"result":JSON} within timeout_ms.
ToolHandler make_stdio_json_tool(std::string executable, std::vector<std::string> args = {},
                                 std::size_t max_output_bytes = 6144);
#endif

// Subcortical <1 ms pre-admission gate (Noul / Jev fast-path).
enum class GateDecision {
    admit,         // Proceed to model admission (optionally promoting preferred_executor).
    defer,         // Leave occasion pending without spending attempt quota or waking a model.
    settle_silent  // Consume ready occasion with a deterministic null transition (cogg-noul/v1, 0 LLM calls).
};

struct GateVerdict {
    GateDecision decision = GateDecision::admit;
    std::string preferred_executor;
    std::string reason;
};

using PreAdmissionGate = std::function<GateVerdict(const Snapshot& state, const json& schedule)>;

struct ActionStepOptions {
    std::size_t max_rounds = 4;
    millis step_timeout_ms = 60000;
    millis tool_timeout_ms = 15000;
    std::function<bool()> cancelled;
    json initial_context = nullptr;
};

struct ActionStepResult {
    std::string status = "waiting";
    std::optional<Snapshot> snapshot;
    std::size_t rounds = 0;
    std::size_t actions_executed = 0;
    std::size_t actions_replayed = 0;
    std::string gate_reason;
    json receipts = json::array();
    StepResult last_step;
};

// Crash-safe multi-round action runtime. Replays durable effect_receipts after a crash
// so committed ActionCalls execute at-most-once per recorded receipt.
class ActionRuntime {
public:
    ActionRuntime(Store& store, Backend& backend, const ToolRegistry& tools,
                  std::function<millis()> wall_clock = {});
    void set_pre_admission_gate(PreAdmissionGate gate);
    std::size_t resume_pending_effects(const std::string& subject, millis now,
                                       millis tool_timeout_ms = 15000,
                                       const std::function<bool()>& cancelled = {},
                                       json* out_receipts = nullptr,
                                       std::size_t* out_replayed = nullptr);
    ActionStepResult step(const std::string& subject, millis now,
                          const ActionStepOptions& options = {});
private:
    Store& store_;
    Backend& backend_;
    const ToolRegistry& tools_;
    std::function<millis()> wall_clock_;
    PreAdmissionGate gate_;
    std::set<std::string> verified_;
};

// Evaluates PreAdmissionGate before RoutedRuntime::step: supports zero-cost defer,
// silent Noul settlement, or dynamic tier promotion via GateVerdict::preferred_executor.
RouteResult step_routed_gated(Store& store, RoutedRuntime& runtime,
                              const std::string& subject, const Route& route,
                              millis now, const PreAdmissionGate& gate);

} // namespace cogg

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>
#include <variant>
#include <nlohmann/json.hpp>
#include "cogg/memory.hpp"

namespace cogg {
using json = nlohmann::json;
using millis = std::int64_t;

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };
struct ContextOverflow : Error { using Error::Error; };
struct Conflict : Error { using Error::Error; };
struct Limits {
    millis min_wake_ms = 30000;
    std::int64_t max_attempts = 20;
    millis period_ms = 3600000;
    millis max_wake_ms = 365LL * 24 * 60 * 60 * 1000;
    // Occasion-scoped failures after which the kernel settles an occasion as
    // undeliverable so the inbox advances. 0 disables disposition; subjects
    // created before this field existed behave as 0.
    std::int64_t max_occasion_failures = 3;
};
// Whom a failed attempt blames. Transport, timeout, credentials, cancellation and
// conflicts are transient: an outage must never dispose of a healthy message.
enum class FailureScope { transient, occasion };
enum class FailureKind { backend, transport, timeout, invalid_output, credentials };
struct BackendFailure : Error {
    FailureKind kind;
    explicit BackendFailure(const std::string& message, FailureKind failure = FailureKind::backend)
        : Error(message), kind(failure) {}
};
// Only an explicit invalid-output failure counts automatically. Unknown backend
// failures can be infrastructure faults and must preserve the occasion.
FailureScope failure_scope(FailureKind);
const char* failure_reason(FailureKind);
struct Snapshot {
    std::string subject;
    std::int64_t tick = 0;
    std::string head;
    json memory = json::object();
    std::optional<millis> wake_at;
    std::string lifecycle;
};
struct Occasion {
    std::string id;
    std::string kind;
    json payload;
};
struct Present {
    Snapshot state;
    Occasion occasion;
    // An earlier reservation has no settlement. This can mean a crash OR a
    // concurrent worker; it is not evidence that the earlier inference failed.
    bool prior_unsettled_attempt = false;
    // Runtime-issued clock, wake provenance and admission accounting.
    json temporal = json::object();
    json working_memory = nullptr; // Selected legacy keys; Snapshot remains complete.
    json memory_view = nullptr; // Frozen retrieval receipt and source-addressed deposits.
    json inputs = json::array(); // Host-supplied evidence, frozen at admission; not memory writes.
};
// Prompt-only projection: replace a duplicate admission payload with a JSON pointer.
// Stored admission/Present receipts remain complete.
json prompt_temporal(const Present&);
struct MemoryWrite { std::string key; json value; };
struct ActionCall {
    std::string id;
    std::string tool;
    json arguments = json::object();
};
struct WatchSpec {
    std::string id;
    std::vector<std::string> all_of;
    std::vector<std::string> any_of;
    std::vector<std::string> cancel_on;
    std::optional<millis> deadline_after_ms;
    json context = json::object();
};
WatchSpec parse_watch_spec(const json& value);
json watch_spec_json(const WatchSpec& value);
struct EffectReceipt {
    std::string id;
    std::string subject;
    std::string commit_id;
    std::string action_id;
    std::string tool;
    std::string status;
    json output;
    millis executed_at = 0;
};
struct PendingActions {
    std::string commit_id;
    std::int64_t tick = 0;
    std::vector<ActionCall> actions;
    std::vector<EffectReceipt> completed;
};
struct SignalResult {
    std::string signal_id;
    bool duplicate = false;
    std::vector<std::string> triggered_occasions;
};
struct Proposal {
    std::string kind = "null";
    std::string text;
    std::vector<MemoryWrite> memory;
    std::optional<millis> wake_after_ms;
    std::vector<MemoryNote> notes;
    std::vector<ActionCall> actions;
    std::optional<WatchSpec> watch;
};
// Untrusted JSON has no tick, head, signature, or storage mutation fields.
Proposal parse_proposal(const json& value);
json proposal_json(const Proposal& value);

// Non-participation is neither a failed transport nor a subject-level null transition.
struct Abstention {
    std::string reason; // missing_input, unsupported, uncertain, refused
    std::string detail; // Bounded diagnostic, never a user-facing answer or instruction.
};
using Outcome = std::variant<Proposal, Abstention>;
Outcome parse_outcome(const json&);
json outcome_json(const Outcome&);
// Classifies malformed returned outcomes without blaming allocation/backend faults.
void validate_backend_outcome(const Outcome&);
// Inputs are content-addressed host assertions, not certified observations.
json make_input(const std::string& kind, const std::string& producer, const json& content,
                const std::vector<std::string>& sources = {});
void validate_inputs(const json&);
// occasion:null binds only the not-yet-materialized due wake at head; it is not a wildcard.
void validate_admission_context(const json&); // null or {head, occasion, inputs}

struct Attempt {
    std::string id;
    Present present;
};
enum class CommitPoint { before_sql_commit, after_sql_commit };

// Optional commit-time transition guard invoked inside Store::commit_locked before
// any SQL state mutation. Throwing an Error rolls back the commit transaction.
using TransitionGuard = std::function<void(const std::string& subject, const Snapshot& state,
                                           const json& admission, const Proposal& proposal)>;

// Trusted host API. One Store connection per thread; independent connections
// cooperate through SQLite transactions. Model adapters receive an Attempt/Present, never a Store.
enum class OpenMode { read_write, read_only };

class Store {
public:
    explicit Store(const std::string& path, OpenMode mode = OpenMode::read_write);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    void set_transition_guard(TransitionGuard guard);
    void create(const std::string& subject, Limits limits, millis now,
                const json& initial_memory = json::object());
    Snapshot snapshot(const std::string& subject);
    std::string submit(const std::string& subject, const std::string& key,
                       const json& payload, millis now);
    std::optional<Attempt> admit(const std::string& subject,
                                const std::string& backend, millis now,
                                const std::optional<MemoryPolicy>& memory_policy = std::nullopt,
                                const std::function<bool(const Present&)>& fits = {},
                                const json& execution = nullptr, const json& context = nullptr);
    Snapshot commit(const std::string& attempt, const Proposal& proposal, millis now,
                    const std::function<void(CommitPoint)>& fault_hook = {},
                    std::optional<millis> inference_elapsed_ms = std::nullopt,
                    const json& emission = nullptr);
    // Atomic, idempotent settlement; preserves head, memory, wake and pending occasion.
    std::string abstain(const std::string& attempt, const Abstention&, const json& provider = json::object());
    void fail(const std::string& attempt, const std::string& reason);
    // Occasion-scoped failures count toward Limits::max_occasion_failures. At the
    // limit the kernel settles the occasion with a host-authored null transition
    // carrying a cogg:disposition/v1 record, preserving a pending future wake.
    // Returns that snapshot; nullopt when the attempt was only marked failed.
    std::optional<Snapshot> fail(const std::string& attempt, const std::string& reason,
                                 FailureScope scope, millis now);
    // Read-only eligibility; polling never creates an occasion or a subject tick.
    json schedule(const std::string& subject, millis now);
    json clock(const std::string& subject);
    // Verified same-chain duration [from,to), in committed-transition units.
    json duration(const std::string& subject, const std::string& from, const std::string& to);
    json timeline(const std::string& subject);
    json record(const std::string& id);
    // A single SQLite read snapshot. Bounded attempts plus an exact count and
    // the consuming commit; suitable for recovering an idempotent host request.
    json request_trace(const std::string& subject, const std::string& key, std::size_t limit = 64);
    // after_tick is exclusive; -1 includes genesis. expected_head prevents mixing pages.
    json commits_page(const std::string& subject, std::int64_t after_tick = -1,
                      std::size_t limit = 64, const std::string& expected_head = "");
    void verify(const std::string& subject);
    // Fast O(1) tip check verifying the head commit record, parent link and projection.
    void verify_head(const std::string& subject);
    json recall(const std::string& subject, MemoryPolicy policy = {});
    json open_tasks(const std::string& subject, const std::string& after_key = "", std::size_t limit = 8);
    void rebuild_memory(const std::string& subject);
    json memory_record(const std::string& subject, const std::string& id);
    // Crash-safe idempotent external effect journal for committed kind="action" transitions.
    std::optional<EffectReceipt> find_effect(const std::string& subject, const std::string& commit_id,
                                             const std::string& action_id);
    EffectReceipt record_effect(const std::string& subject, const std::string& commit_id,
                                const std::string& action_id, const std::string& status,
                                const json& output, millis now);
    std::optional<PendingActions> pending_actions(const std::string& subject);
    std::string submit_action_results(const std::string& subject, const std::string& commit_id, millis now);
    // First-class kernel event-watches and signal bus (0 premature LLM wakes).
    std::string watch(const std::string& subject, const WatchSpec& spec, millis now);
    bool cancel_watch(const std::string& subject, const std::string& watch_id, millis now,
                      bool emit_occasion = false);
    json active_watches(const std::string& subject);
    SignalResult deliver_signal(const std::string& subject, const std::string& signal_key,
                                const std::string& dedup_key, const json& payload, millis now);
    std::vector<std::string> sweep_watches(const std::string& subject, millis now);
private:
    void verify_impl(const std::string& subject, bool compare_memory_index);
    Snapshot commit_locked(const std::string& attempt, const Proposal& proposal, millis now,
                           std::optional<millis> inference_elapsed_ms, const json& emission,
                           const json& disposition);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    TransitionGuard transition_guard_;
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual std::string name() const = 0;
    virtual Proposal propose(const Present&) = 0;
    // Cooperative interruption is optional; RoutedRuntime also rejects late results.
    virtual Proposal propose_attempt(const Attempt& a, millis, const std::function<bool()>&) { return propose(a.present); }
    virtual Outcome respond_attempt(const Attempt& a, millis timeout, const std::function<bool()>& cancel) {
        return propose_attempt(a, timeout, cancel);
    }
    virtual json telemetry() const { return json::object(); }
    virtual std::optional<MemoryPolicy> memory_policy() const { return std::nullopt; }
    // Trusted pure host callback: complete prompt plus reserved output must fit.
    virtual bool context_fits(const Present&) const { return true; }
    // Optional cache/maintenance work after a successful durable commit.
    // Exceptions cannot undo the commit and are reported by Runtime separately.
    virtual void committed(const Present&, const Snapshot&) {}
};

// Unified attempt execution result shared across Runtime, RoutedRuntime and SelfRuntime.
struct StepResult {
    std::string status = "waiting";
    std::optional<Snapshot> snapshot;
    std::optional<Abstention> abstention;
    std::string abstention_receipt;
    json outcome = nullptr;
    std::string attempt_id;
    std::string error_reason;
    std::string maintenance_error;
    std::exception_ptr exception = nullptr;
};

using ProposalGuard = std::function<std::optional<std::string>(const Proposal&)>;

StepResult execute_attempt(Store& store, Backend& backend, const Attempt& attempt, millis now,
                           const json& execution = nullptr, millis timeout_ms = 3600000,
                           const std::function<bool()>& cancelled = {},
                           const ProposalGuard& proposal_guard = {},
                           const std::function<millis()>& wall_clock = {},
                           bool redact_diagnostics = true,
                           bool rethrow_commit_overflow = false);

class Runtime {
public:
    // Pass a wall sampler in a live host to observe clock adjustments during inference.
    // Without it, step(now) extrapolates its supplied timestamp using steady elapsed time.
    Runtime(Store& store, Backend& backend, std::function<millis()> wall_clock = {})
        : store_(store), backend_(backend), wall_clock_(std::move(wall_clock)) {}
    std::optional<Snapshot> step(const std::string& subject, millis now, const json& context = nullptr);
    StepResult step_result(const std::string& subject, millis now, const json& context = nullptr,
                           millis timeout_ms = 3600000, const std::function<bool()>& cancelled = {});
    const std::optional<Abstention>& last_abstention() const { return abstention_; }
    const std::string& maintenance_error() const { return maintenance_error_; }
    // Set when the last step's failure made the kernel settle its occasion as undeliverable.
    const std::optional<Snapshot>& last_disposition() const { return disposed_; }
private:
    void fail_scoped(const std::string& attempt, const std::string& reason, FailureScope scope,
                     millis now, std::chrono::steady_clock::time_point started);
    Store& store_;
    Backend& backend_;
    std::function<millis()> wall_clock_;
    std::set<std::string> verified_;
    std::string maintenance_error_;
    std::optional<Abstention> abstention_;
    std::optional<Snapshot> disposed_;
};
millis wall_now();
} // namespace cogg

#include "cogg/actions.hpp"
#include <sqlite3.h>
#include <chrono>
#include <filesystem>
#include <iostream>

using namespace cogg;

namespace {
void check(bool ok, const char* msg) {
    if (!ok) throw Error(msg);
}

template <class F>
void rejects(F fn) {
    bool caught = false;
    try {
        fn();
    } catch (const std::exception&) {
        caught = true;
    }
    check(caught, "expected exception was not thrown");
}

struct TempDb {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
        ("cogg-actions-watches-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TempDb() { std::filesystem::create_directory(dir); }
    ~TempDb() { std::filesystem::remove_all(dir); }
    std::string path() const { return (dir / "subject.db").string(); }
};

void mutate_sql(const std::string& path, const char* query) {
    sqlite3* db = nullptr;
    check(sqlite3_open(path.c_str(), &db) == SQLITE_OK, "sqlite open failed");
    const int rc = sqlite3_exec(db, query, nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(rc == SQLITE_OK, "sqlite mutation failed");
}

void proposal_action_and_watch_validation() {
    // Classic proposal JSON shape remains byte-identical (no actions/watch fields emitted when unused).
    Proposal classic;
    classic.kind = "speech";
    classic.text = "hello";
    const auto classic_j = proposal_json(classic);
    check(classic_j.size() == 4 && !classic_j.contains("actions") && !classic_j.contains("watch"),
          "classic proposal JSON gained unexpected fields");

    // Action validation invariants.
    rejects([] {
        Proposal bad;
        bad.kind = "action";
        (void)proposal_json(bad);
    });
    rejects([] {
        Proposal bad;
        bad.kind = "speech";
        bad.text = "hi";
        bad.actions.push_back({"c1", "echo", {{"x", 1}}});
        (void)proposal_json(bad);
    });
    rejects([] {
        Proposal bad;
        bad.kind = "action";
        bad.text = "not allowed";
        bad.actions.push_back({"c1", "echo", {{"x", 1}}});
        (void)proposal_json(bad);
    });
    rejects([] {
        Proposal dup;
        dup.kind = "action";
        dup.actions.push_back({"dup-id", "echo", json::object()});
        dup.actions.push_back({"dup-id", "echo", json::object()});
        (void)proposal_json(dup);
    });

    // Watch validation invariants.
    rejects([] {
        WatchSpec empty;
        empty.id = "w-empty";
        (void)watch_spec_json(empty);
    });
    rejects([] {
        WatchSpec overlap;
        overlap.id = "w-overlap";
        overlap.all_of = {"sig.a"};
        overlap.cancel_on = {"sig.a"};
        (void)watch_spec_json(overlap);
    });
    rejects([] {
        WatchSpec bad_deadline;
        bad_deadline.id = "w-dl";
        bad_deadline.deadline_after_ms = 0;
        (void)watch_spec_json(bad_deadline);
    });

    // Roundtrip parse + serialize with actions and watch.
    Proposal act;
    act.kind = "action";
    act.actions = {{"call-1", "market/quote", {{"symbol", "NVDA"}}}};
    WatchSpec ws;
    ws.id = "fill-watch";
    ws.all_of = {"order.ack", "order.fill"};
    ws.cancel_on = {"order.reject"};
    ws.deadline_after_ms = 30000;
    ws.context = {{"order_ref", "ord-7"}};
    act.watch = ws;
    const auto parsed = parse_proposal(proposal_json(act));
    check(proposal_json(parsed) == proposal_json(act), "action+watch roundtrip mismatch");
}

void multi_round_action_runtime_and_integrity() {
    TempDb tmp;
    Store store(tmp.path());
    store.create("trader", {1, 100, 60000}, 100);
    // Settle initial created occasion.
    auto boot = store.admit("trader", "boot/v1", 100);
    check(boot.has_value(), "missing boot admission");
    store.commit(boot->id, Proposal{}, 100);

    int quote_calls = 0;
    int size_calls = 0;
    ToolRegistry tools;
    tools.add("market.quote", [&](const ActionCall& call, millis, const std::function<bool()>&) {
        ++quote_calls;
        return ToolOutput{true, {{"symbol", call.arguments.at("symbol")}, {"ask", 125.0}}};
    }, "Fetch live ask quote");
    tools.add("risk.size", [&](const ActionCall& call, millis, const std::function<bool()>&) {
        ++size_calls;
        const double budget = call.arguments.at("budget").get<double>();
        const int shares = static_cast<int>(budget / 125.0);
        return ToolOutput{true, {{"shares", shares}}};
    }, "Compute share count");
    check(tools.describe().size() == 2, "tool registry description mismatch");

    struct AgentBackend final : Backend {
        int calls = 0;
        std::string name() const override { return "agent-test/v1"; }
        Proposal propose(const Present& p) override {
            ++calls;
            Proposal out;
            if (p.occasion.kind == "external") {
                out.kind = "action";
                out.actions = {
                    {"q1", "market.quote", {{"symbol", "AAPL"}}},
                    {"s1", "risk.size", {{"budget", 500.0}}}
                };
                return out;
            }
            check(p.occasion.kind == "action_result", "expected action_result occasion");
            const auto& results = p.occasion.payload.at("results");
            check(results.size() == 2 && results.at(0).at("status") == "ok" &&
                  results.at(1).at("output").at("shares") == 4, "unexpected action_result payload");
            out.kind = "speech";
            out.text = "Sized 4 shares of AAPL at 125.0";
            out.memory = {{"last_shares", 4}};
            return out;
        }
    } backend;

    store.submit("trader", "req-1", {{"text", "Size AAPL for $500"}}, 200);
    ActionRuntime runtime(store, backend, tools);
    const auto res = runtime.step("trader", 200);
    check(res.status == "committed" && res.rounds == 2 && res.actions_executed == 2 &&
          res.actions_replayed == 0 && quote_calls == 1 && size_calls == 1,
          "multi-round action execution mismatch");
    check(res.snapshot.has_value() && res.snapshot->tick == 3 &&
          res.snapshot->memory.at("last_shares") == 4, "terminal state mismatch");

    // Forged effect receipt for uncommitted action ID or non-action commit must be rejected.
    const auto timeline = store.timeline("trader");
    const auto action_commit_id = timeline.at("commits").at(2).at("id").get<std::string>();
    const auto speech_commit_id = timeline.at("commits").at(3).at("id").get<std::string>();
    rejects([&] {
        store.record_effect("trader", action_commit_id, "forged-id", "ok", json::object(), 300);
    });
    rejects([&] {
        store.record_effect("trader", speech_commit_id, "q1", "ok", json::object(), 300);
    });

    store.verify("trader");

    // Corrupting effect_receipts body must fail Store::verify.
    TempDb corrupt_tmp;
    {
        Store cs(corrupt_tmp.path());
        cs.create("s", {1, 100, 60000}, 0);
        auto b0 = cs.admit("s", "t/v1", 0);
        Proposal act;
        act.kind = "action";
        act.actions = {{"a1", "echo", {{"v", 1}}}};
        auto s1 = cs.commit(b0->id, act, 0);
        cs.record_effect("s", s1.head, "a1", "ok", {{"v", 1}}, 1);
        cs.verify("s");
    }
    mutate_sql(corrupt_tmp.path(), "UPDATE effect_receipts SET body=json_set(body,'$.status','error')");
    {
        Store cs(corrupt_tmp.path());
        rejects([&] { cs.verify("s"); });
    }
}

void crash_recovery_zero_duplicate_side_effects() {
    TempDb tmp;
    int broker_order_executions = 0;
    int audit_log_executions = 0;

    ToolRegistry tools;
    tools.add("broker.place_order", [&](const ActionCall& call, millis, const std::function<bool()>&) {
        ++broker_order_executions;
        return ToolOutput{true, {{"order_id", "IB-9001"}, {"symbol", call.arguments.at("symbol")}}};
    });
    tools.add("audit.record", [&](const ActionCall&, millis, const std::function<bool()>&) {
        ++audit_log_executions;
        return ToolOutput{true, {{"logged", true}}};
    });

    std::string action_head;
    {
        Store store(tmp.path());
        store.create("impuls", {1, 100, 60000}, 1000);
        auto boot = store.admit("impuls", "boot/v1", 1000);
        Proposal p;
        p.kind = "action";
        p.actions = {
            {"tx-order", "broker.place_order", {{"symbol", "MSFT"}}},
            {"tx-audit", "audit.record", {{"ref", "IB-9001"}}}
        };
        const auto committed = store.commit(boot->id, p, 1000);
        action_head = committed.head;

        // Execute ONLY the first action and record its durable receipt, then simulate
        // abrupt process termination before tx-audit or submit_action_results!
        const auto first_out = tools.invoke(p.actions.at(0), 5000);
        store.record_effect("impuls", action_head, "tx-order",
                            first_out.ok ? "ok" : "error", first_out.result, 1005);
        check(broker_order_executions == 1 && audit_log_executions == 0, "pre-crash setup mismatch");
        // Incomplete batch cannot submit action_result prematurely.
        rejects([&] { store.submit_action_results("impuls", action_head, 1006); });
    }

    // Reopen in a fresh Store + ActionRuntime after crash.
    {
        Store reopened(tmp.path());
        const auto pending = reopened.pending_actions("impuls");
        check(pending.has_value() && pending->commit_id == action_head &&
              pending->actions.size() == 2 && pending->completed.size() == 1,
              "pending_actions did not detect half-finished batch");

        struct RecoveryBackend final : Backend {
            int calls = 0;
            std::string name() const override { return "recovery-model/v1"; }
            Proposal propose(const Present& p) override {
                ++calls;
                check(p.occasion.kind == "action_result", "expected recovered action_result");
                const auto& res = p.occasion.payload.at("results");
                check(res.size() == 2 &&
                      res.at(0).at("action_id") == "tx-order" &&
                      res.at(0).at("output").at("order_id") == "IB-9001" &&
                      res.at(1).at("action_id") == "tx-audit" &&
                      res.at(1).at("output").at("logged") == true,
                      "recovered action_result missing replayed or newly executed receipt");
                Proposal done;
                done.kind = "speech";
                done.text = "Recovered cleanly with order IB-9001";
                done.memory = {{"order_id", "IB-9001"}};
                return done;
            }
        } backend;

        ActionRuntime runtime(reopened, backend, tools);
        const auto res = runtime.step("impuls", 2000);
        check(res.status == "committed", "post-crash step did not commit");
        // CRITICAL INVARIANT: broker.place_order MUST NOT execute a second time!
        check(broker_order_executions == 1, "CRITICAL: duplicate external order side-effect after crash!");
        check(audit_log_executions == 1, "remaining action did not execute once");
        check(res.actions_replayed == 1 && res.actions_executed == 1 && backend.calls == 1,
              "replay/execution counters mismatch");
        check(!reopened.pending_actions("impuls").has_value(), "pending_actions not cleared");
        reopened.verify("impuls");
    }
}

void event_watches_zero_premature_wakes_and_deadlines() {
    TempDb tmp;
    Store store(tmp.path());
    store.create("watcher", {1, 100, 60000}, 1000);

    int llm_wakes = 0;
    struct WatchBackend final : Backend {
        int& wakes;
        explicit WatchBackend(int& w) : wakes(w) {}
        std::string name() const override { return "watch-model/v1"; }
        Proposal propose(const Present& p) override {
            ++wakes;
            Proposal out;
            if (p.occasion.kind == "created") {
                out.kind = "reflection";
                WatchSpec w;
                w.id = "ibie-launch";
                w.all_of = {"sepa.credited", "gateway.healthy"};
                w.any_of = {"market.rth", "market.pre"};
                w.cancel_on = {"account.frozen"};
                w.deadline_after_ms = 50000;
                w.context = {{"phase", "2a"}};
                out.watch = w;
                return out;
            }
            out.kind = "speech";
            out.text = "Watch event: " + p.occasion.kind;
            out.memory = {{"last_event", p.occasion.kind}, {"last_watch", p.occasion.payload.at("watch_id")}};
            return out;
        }
    } backend(llm_wakes);

    Runtime runtime(store, backend);
    auto s1 = runtime.step("watcher", 1000);
    check(s1.has_value() && s1->tick == 1 && llm_wakes == 1, "initial watch registration failed");
    check(store.active_watches("watcher").size() == 1, "active watch missing");
    check(store.schedule("watcher", 1010).at("status") == "watching", "schedule did not report watching");

    // Polling and partial signal arrival MUST cause 0 LLM wakes!
    check(!runtime.step("watcher", 1010) && llm_wakes == 1, "premature wake while watching");

    auto sig1 = store.deliver_signal("watcher", "sepa.credited", "sepa-1", {{"usd", 580.0}}, 1020);
    check(!sig1.duplicate && sig1.triggered_occasions.empty(), "1 of 2 all_of triggered prematurely");
    check(!runtime.step("watcher", 1025) && llm_wakes == 1, "premature wake on partial all_of");

    // Duplicate dedup_key is idempotent; conflicting payload on same dedup_key fails.
    auto sig1_dup = store.deliver_signal("watcher", "sepa.credited", "sepa-1", {{"usd", 580.0}}, 1026);
    check(sig1_dup.duplicate && sig1_dup.signal_id == sig1.signal_id && sig1_dup.triggered_occasions.empty(),
          "duplicate signal not idempotent");
    rejects([&] {
        store.deliver_signal("watcher", "sepa.credited", "sepa-1", {{"usd", 999.0}}, 1027);
    });

    auto sig2 = store.deliver_signal("watcher", "gateway.healthy", "gw-1", {{"port", 4002}}, 1030);
    check(sig2.triggered_occasions.empty(), "all_of without required any_of triggered prematurely");
    check(!runtime.step("watcher", 1035) && llm_wakes == 1, "premature wake before any_of");

    // Final signal satisfies all_of + any_of atomically!
    const auto t0 = std::chrono::steady_clock::now();
    auto sig3 = store.deliver_signal("watcher", "market.rth", "mkt-1", {{"open", true}}, 1040);
    const auto eval_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count();
    check(sig3.triggered_occasions.size() == 1, "satisfied watch did not emit occasion");
    check(eval_us < 25000, "signal watch evaluation exceeded latency bound");
    check(store.active_watches("watcher").empty(), "satisfied watch remained active");

    auto s2 = runtime.step("watcher", 1045);
    check(s2.has_value() && s2->tick == 2 && llm_wakes == 2 &&
          s2->memory.at("last_event") == "watch_satisfied" &&
          s2->memory.at("last_watch") == "ibie-launch", "watch_satisfied transition mismatch");

    // Host watch cancelled by cancel_on signal.
    WatchSpec cancel_spec;
    cancel_spec.id = "guard-watch";
    cancel_spec.all_of = {"fill.done"};
    cancel_spec.cancel_on = {"risk.halt"};
    store.watch("watcher", cancel_spec, 2000);
    auto halt = store.deliver_signal("watcher", "risk.halt", "halt-1", {{"reason", "drawdown"}}, 2010);
    check(halt.triggered_occasions.size() == 1, "cancel_on did not emit watch_cancelled");
    auto s3 = runtime.step("watcher", 2015);
    check(s3.has_value() && s3->memory.at("last_event") == "watch_cancelled", "watch_cancelled transition mismatch");

    // Host watch deadline expiration (lazy materialization via schedule + admit).
    WatchSpec deadline_spec;
    deadline_spec.id = "timeout-watch";
    deadline_spec.all_of = {"never.arrives"};
    deadline_spec.deadline_after_ms = 500;
    store.watch("watcher", deadline_spec, 3000);
    check(!runtime.step("watcher", 3499) && llm_wakes == 3, "watch expired before deadline");
    check(store.schedule("watcher", 3500).at("occasion").at("kind") == "watch_expired",
          "schedule did not expose due watch_expired");
    auto s4 = runtime.step("watcher", 3500);
    check(s4.has_value() && s4->memory.at("last_event") == "watch_expired" && llm_wakes == 4,
          "watch_expired transition mismatch");

    store.verify("watcher");
    Store ro(tmp.path(), OpenMode::read_only);
    ro.verify("watcher");
}

void subcortical_gate_and_tier_routing() {
    TempDb tmp;
    Store store(tmp.path());
    store.create("sub", {1, 100, 60000}, 100);

    int fast_calls = 0;
    int deep_calls = 0;
    struct TierBackend final : Backend {
        std::string id;
        int& counter;
        TierBackend(std::string i, int& c) : id(std::move(i)), counter(c) {}
        std::string name() const override { return id; }
        Proposal propose(const Present&) override {
            ++counter;
            Proposal p;
            p.kind = "speech";
            p.text = "handled by " + id;
            p.memory = {{"tier", id}};
            return p;
        }
    };

    Registry reg;
    reg.add("fast", {}, [&] { return std::make_unique<TierBackend>("fast/v1", fast_calls); });
    reg.add("deep", {}, [&] { return std::make_unique<TierBackend>("deep/v1", deep_calls); });
    RoutedRuntime routed(store, reg);
    Route route;
    route.executors = {"fast", "deep"};

    // 1. Settle initial created occasion silently through Noul (<1 ms, 0 LLM calls!).
    auto r0 = step_routed_gated(store, routed, "sub", route, 100,
        [](const Snapshot&, const json& sched) {
            if (sched.at("occasion").at("kind") == "created") {
                return GateVerdict{GateDecision::settle_silent, "", "bootstrap_noul"};
            }
            return GateVerdict{};
        });
    check(r0.status == "settled_silent" && r0.snapshot.has_value() && r0.snapshot->tick == 1 &&
          fast_calls == 0 && deep_calls == 0, "settle_silent invoked LLM or failed to advance tick");

    // 2. Defer low-priority ping without spending attempt quota or waking any model!
    store.submit("sub", "ping-1", {{"text", "heartbeat"}, {"priority", "low"}}, 200);
    const auto used_before = store.schedule("sub", 200).at("budget").at("used").get<int>();
    auto r1 = step_routed_gated(store, routed, "sub", route, 200,
        [](const Snapshot&, const json& sched) {
            if (sched.at("occasion").at("payload").value("priority", "") == "low") {
                return GateVerdict{GateDecision::defer, "", "sub_threshold"};
            }
            return GateVerdict{};
        });
    const auto used_after = store.schedule("sub", 200).at("budget").at("used").get<int>();
    check(r1.status == "deferred" && used_after == used_before && fast_calls == 0 && deep_calls == 0,
          "defer spent attempt budget or woke model");

    // 3. Consume ping silently, then route a complex architecture query directly to "deep"!
    auto r1_settle = step_routed_gated(store, routed, "sub", route, 201,
        [](const Snapshot&, const json&) {
            return GateVerdict{GateDecision::settle_silent, "", "ack_heartbeat"};
        });
    check(r1_settle.status == "settled_silent" && r1_settle.snapshot->tick == 2, "heartbeat silent settle failed");

    store.submit("sub", "arch-1", {{"text", "prove consensus safety"}, {"complexity", "high"}}, 300);
    auto r2 = step_routed_gated(store, routed, "sub", route, 300,
        [](const Snapshot&, const json& sched) {
            if (sched.at("occasion").at("payload").value("complexity", "") == "high") {
                return GateVerdict{GateDecision::admit, "deep", "high_novelty"};
            }
            return GateVerdict{};
        });
    check(r2.status == "committed" && fast_calls == 0 && deep_calls == 1 &&
          r2.snapshot->memory.at("tier") == "deep/v1", "preferred_executor did not promote deep tier");
    store.verify("sub");
}

#if defined(__unix__) || defined(__APPLE__)
void posix_stdio_tool_bridge() {
    ToolRegistry tools;
    tools.add("py.sum", make_stdio_json_tool("/usr/bin/python3", {
        "-c",
        "import json,sys; req=json.loads(sys.stdin.readline()); "
        "a=req['arguments']; print(json.dumps({'ok':True,'result':{'sum':a['x']+a['y']}}))"
    }));
    tools.add("py.hang", make_stdio_json_tool("/usr/bin/python3", {
        "-c",
        "import time; time.sleep(10)"
    }));

    const auto ok_out = tools.invoke({"c1", "py.sum", {{"x", 19}, {"y", 23}}}, 5000);
    check(ok_out.ok && ok_out.result.at("sum") == 42, "stdio JSON tool calculation failed");

    const auto hang_out = tools.invoke({"c2", "py.hang", json::object()}, 80);
    check(!hang_out.ok && hang_out.result.value("error", "") == "timeout",
          "stdio JSON tool timeout did not kill hung child");
}
#endif

} // namespace

int main() {
    try {
        proposal_action_and_watch_validation();
        multi_round_action_runtime_and_integrity();
        crash_recovery_zero_duplicate_side_effects();
        event_watches_zero_premature_wakes_and_deadlines();
        subcortical_gate_and_tier_routing();
#if defined(__unix__) || defined(__APPLE__)
        posix_stdio_tool_bridge();
#endif
        std::cout << "PASS actions, effect journal, event-watches and subcortical gate\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}

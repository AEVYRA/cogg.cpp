#include "cogg/actions.hpp"
#include <algorithm>
#include <chrono>
#include <thread>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace cogg {
namespace {
constexpr std::size_t max_effect_bytes = 6144;

void need(bool ok, const char* msg) {
    if (!ok) throw Error(msg);
}

bool valid_tool_name(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    for (unsigned char ch : s) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                        ch == '.' || ch == ':' || ch == '/';
        if (!ok) return false;
    }
    return true;
}

json receipt_json(const EffectReceipt& r, bool replayed) {
    return {{"id", r.id}, {"commit", r.commit_id}, {"action_id", r.action_id},
            {"tool", r.tool}, {"status", r.status}, {"output", r.output},
            {"executed_at", r.executed_at}, {"replayed", replayed}};
}

std::optional<Snapshot> settle_noul(Store& store, const std::string& subject, millis now, const json& context) {
    auto attempt = store.admit(subject, "cogg-noul/v1", now, std::nullopt, {}, nullptr, context);
    if (!attempt) return std::nullopt;
    return store.commit(attempt->id, Proposal{}, now, {}, millis{0}, nullptr);
}
} // namespace

void ToolRegistry::add(std::string name, ToolHandler handler, std::string description, json parameters_schema) {
    need(valid_tool_name(name), "invalid tool name");
    need(bool(handler) && tools_.size() < 256 && !tools_.count(name), "duplicate or invalid tool handler");
    need(description.size() <= 1024 && description.find('\0') == std::string::npos, "invalid tool description");
    need(parameters_schema.is_object() && parameters_schema.dump().size() <= 8192, "invalid tool parameters schema");
    ToolSpec spec{name, std::move(description), std::move(parameters_schema)};
    tools_.emplace(std::move(name), Entry{std::move(spec), std::move(handler)});
}

bool ToolRegistry::has(const std::string& name) const {
    return tools_.count(name) != 0;
}

json ToolRegistry::describe() const {
    json out = json::array();
    for (const auto& [unused, entry] : tools_) {
        (void)unused;
        out.push_back({{"name", entry.spec.name}, {"description", entry.spec.description},
                       {"parameters", entry.spec.parameters_schema}});
    }
    return out;
}

ToolOutput ToolRegistry::invoke(const ActionCall& call, millis timeout_ms,
                                const std::function<bool()>& cancelled) const {
    if (cancelled && cancelled()) return ToolOutput{false, {{"error", "cancelled"}}};
    if (timeout_ms <= 0) return ToolOutput{false, {{"error", "timeout"}}};
    const auto it = tools_.find(call.tool);
    if (it == tools_.end()) {
        return ToolOutput{false, {{"error", "unknown_tool"}, {"tool", call.tool}}};
    }
    try {
        auto out = it->second.handler(call, timeout_ms, cancelled);
        const auto bytes = out.result.dump().size();
        if (bytes > max_effect_bytes) {
            return ToolOutput{false, {{"error", "tool_output_too_large"}, {"bytes", bytes}}};
        }
        return out;
    } catch (const std::exception& e) {
        return ToolOutput{false, {{"error", "tool_exception"}, {"detail", std::string(e.what()).substr(0, 512)}}};
    } catch (...) {
        return ToolOutput{false, {{"error", "tool_exception"}, {"detail", "unknown exception"}}};
    }
}

#if defined(__unix__) || defined(__APPLE__)
ToolHandler make_stdio_json_tool(std::string executable, std::vector<std::string> args,
                                 std::size_t max_output_bytes) {
    need(!executable.empty() && executable.find('\0') == std::string::npos, "invalid tool executable");
    need(args.size() <= 64 && max_output_bytes > 0 && max_output_bytes <= max_effect_bytes,
         "invalid stdio tool limits");
    for (const auto& arg : args) need(arg.find('\0') == std::string::npos, "invalid stdio tool argument");

    return [exe = std::move(executable), extra = std::move(args), cap = max_output_bytes](
               const ActionCall& call, millis timeout_ms, const std::function<bool()>& cancelled) -> ToolOutput {
        if (cancelled && cancelled()) return ToolOutput{false, {{"error", "cancelled"}}};
        if (timeout_ms <= 0) return ToolOutput{false, {{"error", "timeout"}}};

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        auto close_fd = [](int& fd) {
            if (fd >= 0) { ::close(fd); fd = -1; }
        };
        struct PipeGuard {
            int* in_fds;
            int* out_fds;
            ~PipeGuard() {
                for (int i = 0; i < 2; ++i) {
                    if (in_fds[i] >= 0) ::close(in_fds[i]);
                    if (out_fds[i] >= 0) ::close(out_fds[i]);
                }
            }
        } guard{in_pipe, out_pipe};

        if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
            return ToolOutput{false, {{"error", "pipe_failed"}}};
        }

        const std::string request = json({{"id", call.id}, {"tool", call.tool}, {"arguments", call.arguments}}).dump() + "\n";
        // Preload request into the kernel pipe buffer while in_pipe[0] is open locally
        // so write() cannot trigger SIGPIPE even if the child exits immediately.
        ::fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
        std::size_t written = 0;
        while (written < request.size()) {
            const ssize_t n = ::write(in_pipe[1], request.data() + written, request.size() - written);
            if (n > 0) {
                written += static_cast<std::size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }

        const pid_t pid = ::fork();
        if (pid < 0) return ToolOutput{false, {{"error", "fork_failed"}}};
        if (pid == 0) {
            (void)::dup2(in_pipe[0], STDIN_FILENO);
            (void)::dup2(out_pipe[1], STDOUT_FILENO);
            const int devnull = ::open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                (void)::dup2(devnull, STDERR_FILENO);
                ::close(devnull);
            }
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
            ::close(out_pipe[0]);
            ::close(out_pipe[1]);
            std::vector<char*> argv;
            argv.reserve(extra.size() + 2);
            std::string exe_copy = exe;
            std::vector<std::string> args_copy = extra;
            argv.push_back(exe_copy.data());
            for (auto& a : args_copy) argv.push_back(a.data());
            argv.push_back(nullptr);
            ::execvp(exe_copy.c_str(), argv.data());
            ::_exit(127);
        }

        close_fd(in_pipe[0]);
        close_fd(out_pipe[1]);
        if (written == request.size()) close_fd(in_pipe[1]);
        ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::string output;
        bool overflow = false;
        bool timed_out = false;
        bool was_cancelled = false;

        while (out_pipe[0] >= 0 || in_pipe[1] >= 0) {
            if (cancelled && cancelled()) { was_cancelled = true; break; }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) { timed_out = true; break; }
            const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int wait_slice = static_cast<int>(std::min<std::int64_t>(50, std::max<std::int64_t>(1, rem_ms)));

            pollfd fds[2];
            nfds_t nfds = 0;
            int out_idx = -1, in_idx = -1;
            if (out_pipe[0] >= 0) {
                out_idx = static_cast<int>(nfds);
                fds[nfds++] = pollfd{out_pipe[0], POLLIN | POLLHUP, 0};
            }
            if (in_pipe[1] >= 0) {
                in_idx = static_cast<int>(nfds);
                fds[nfds++] = pollfd{in_pipe[1], POLLOUT, 0};
            }
            const int prc = ::poll(fds, nfds, wait_slice);
            if (prc < 0 && errno == EINTR) continue;
            if (prc < 0) break;

            if (in_idx >= 0 && (fds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
                const ssize_t n = ::write(in_pipe[1], request.data() + written, request.size() - written);
                if (n > 0) {
                    written += static_cast<std::size_t>(n);
                    if (written == request.size()) close_fd(in_pipe[1]);
                } else if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
                    // Wait for next poll cycle.
                } else {
                    close_fd(in_pipe[1]);
                }
            }

            if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[2048];
                while (true) {
                    const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
                    if (n > 0) {
                        if (output.size() + static_cast<std::size_t>(n) > cap) {
                            overflow = true;
                            close_fd(out_pipe[0]);
                            break;
                        }
                        output.append(buf, static_cast<std::size_t>(n));
                    } else if (n == 0) {
                        close_fd(out_pipe[0]);
                        break;
                    } else if (errno == EINTR) {
                        continue;
                    } else {
                        break;
                    }
                }
            }
            if (overflow) break;
        }

        close_fd(in_pipe[1]);
        close_fd(out_pipe[0]);

        int status = 0;
        if (was_cancelled || timed_out || overflow) {
            (void)::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            if (was_cancelled) return ToolOutput{false, {{"error", "cancelled"}}};
            if (overflow) return ToolOutput{false, {{"error", "tool_output_too_large"}}};
            return ToolOutput{false, {{"error", "timeout"}}};
        }

        while (true) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) break;
            if (w < 0 && errno != EINTR) break;
            if ((cancelled && cancelled()) || std::chrono::steady_clock::now() >= deadline) {
                (void)::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                return ToolOutput{false, {{"error", (cancelled && cancelled()) ? "cancelled" : "timeout"}}};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const auto parsed = json::parse(output, nullptr, false);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("ok") &&
                parsed.at("ok").is_boolean() && !parsed.at("ok").get<bool>() && parsed.contains("result")) {
                return ToolOutput{false, parsed.at("result")};
            }
            const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            return ToolOutput{false, {{"error", "tool_exit_nonzero"}, {"code", exit_code}}};
        }
        if (parsed.is_discarded() || !parsed.is_object()) {
            return ToolOutput{false, {{"error", "invalid_tool_json"}}};
        }
        if (parsed.contains("ok") && parsed.at("ok").is_boolean() && parsed.contains("result")) {
            return ToolOutput{parsed.at("ok").get<bool>(), parsed.at("result")};
        }
        return ToolOutput{true, parsed};
    };
}
#endif

ActionRuntime::ActionRuntime(Store& store, Backend& backend, const ToolRegistry& tools,
                             std::function<millis()> wall_clock)
    : store_(store), backend_(backend), tools_(tools), wall_clock_(std::move(wall_clock)) {}

void ActionRuntime::set_pre_admission_gate(PreAdmissionGate gate) {
    gate_ = std::move(gate);
}

std::size_t ActionRuntime::resume_pending_effects(const std::string& subject, millis now,
                                                  millis tool_timeout_ms,
                                                  const std::function<bool()>& cancelled,
                                                  json* out_receipts,
                                                  std::size_t* out_replayed) {
    need(now >= 0 && tool_timeout_ms > 0 && tool_timeout_ms <= 3600000, "invalid effect execution limits");
    if (!verified_.count(subject)) {
        store_.verify(subject);
        verified_.insert(subject);
    }
    const auto pending = store_.pending_actions(subject);
    if (!pending.has_value()) return 0;

    const auto started = std::chrono::steady_clock::now();
    auto current_wall = [&]() -> millis {
        if (wall_clock_) return wall_clock_();
        const auto dt = std::max<millis>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count());
        return now + dt;
    };

    std::map<std::string, EffectReceipt> done;
    for (const auto& rec : pending->completed) done.emplace(rec.action_id, rec);

    std::size_t executed = 0;
    for (const auto& act : pending->actions) {
        if (auto it = done.find(act.id); it != done.end()) {
            if (out_replayed) ++(*out_replayed);
            if (out_receipts) out_receipts->push_back(receipt_json(it->second, true));
            continue;
        }
        if (cancelled && cancelled()) return executed;
        if (auto existing = store_.find_effect(subject, pending->commit_id, act.id)) {
            if (out_replayed) ++(*out_replayed);
            if (out_receipts) out_receipts->push_back(receipt_json(*existing, true));
            continue;
        }
        const auto tool_out = tools_.invoke(act, tool_timeout_ms, cancelled);
        if (cancelled && cancelled() && !tool_out.ok &&
            tool_out.result.is_object() && tool_out.result.value("error", "") == "cancelled") {
            return executed;
        }
        const auto rec = store_.record_effect(subject, pending->commit_id, act.id,
                                              tool_out.ok ? "ok" : "error", tool_out.result, current_wall());
        ++executed;
        if (out_receipts) out_receipts->push_back(receipt_json(rec, false));
    }
    (void)store_.submit_action_results(subject, pending->commit_id, current_wall());
    return executed;
}

ActionStepResult ActionRuntime::step(const std::string& subject, millis now, const ActionStepOptions& options) {
    need(now >= 0 && options.max_rounds >= 1 && options.max_rounds <= 32 &&
         options.step_timeout_ms > 0 && options.step_timeout_ms <= 3600000 &&
         options.tool_timeout_ms > 0 && options.tool_timeout_ms <= options.step_timeout_ms,
         "invalid ActionRuntime options");
    validate_admission_context(options.initial_context);

    if (!verified_.count(subject)) {
        store_.verify(subject);
        verified_.insert(subject);
    }

    const auto started = std::chrono::steady_clock::now();
    auto elapsed = [&]() -> millis {
        return std::max<millis>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count());
    };
    millis sim_floor = now;
    auto current_wall = [&]() -> millis {
        if (wall_clock_) return wall_clock_();
        return std::max(sim_floor, now + elapsed());
    };

    ActionStepResult out;
    if (options.cancelled && options.cancelled()) {
        out.status = "cancelled";
        return out;
    }

    // Crash recovery: complete any committed kind="action" effects left mid-flight.
    out.actions_executed += resume_pending_effects(
        subject, current_wall(), options.tool_timeout_ms, options.cancelled,
        &out.receipts, &out.actions_replayed);
    if (options.cancelled && options.cancelled()) {
        out.status = "cancelled";
        return out;
    }

    for (std::size_t round = 0; round < options.max_rounds; ++round) {
        if (options.cancelled && options.cancelled()) {
            out.status = "cancelled";
            return out;
        }
        if (elapsed() >= options.step_timeout_ms) {
            out.status = "timeout";
            return out;
        }
        if (!wall_clock_ && round > 0) {
            sim_floor = std::max(sim_floor + 1, now + elapsed());
        }

        auto sched = store_.schedule(subject, current_wall());
        if (round > 0 && sched.at("status") == "minimum_interval" && wall_clock_) {
            const auto wait_ms = sched.at("eligible_at").get<millis>() - sched.at("accounting_at").get<millis>();
            if (wait_ms > 0 && wait_ms <= 50 && elapsed() + wait_ms < options.step_timeout_ms) {
                std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
                sched = store_.schedule(subject, current_wall());
            }
        }
        if (sched.at("status") != "ready") {
            out.status = sched.at("status").get<std::string>();
            return out;
        }

        const json round_context = (round == 0) ? options.initial_context : json(nullptr);
        if (gate_) {
            const auto verdict = gate_(store_.snapshot(subject), sched);
            if (verdict.decision == GateDecision::defer) {
                out.status = "deferred";
                out.gate_reason = verdict.reason;
                return out;
            }
            if (verdict.decision == GateDecision::settle_silent) {
                if (auto settled = settle_noul(store_, subject, current_wall(), round_context)) {
                    out.status = "settled_silent";
                    out.gate_reason = verdict.reason;
                    out.snapshot = std::move(settled);
                    return out;
                }
                out.status = "waiting";
                return out;
            }
        }

        const millis admit_now = current_wall();
        auto attempt = store_.admit(
            subject, backend_.name(), admit_now, backend_.memory_policy(),
            [&](const Present& p) { return backend_.context_fits(p); }, nullptr, round_context);
        if (!attempt.has_value()) {
            out.status = "waiting";
            return out;
        }

        const millis rem_timeout = std::max<millis>(1, options.step_timeout_ms - elapsed());
        out.last_step = execute_attempt(
            store_, backend_, *attempt, admit_now, nullptr, rem_timeout,
            options.cancelled, {}, wall_clock_, true, false);
        if (out.last_step.status != "committed" || !out.last_step.snapshot.has_value()) {
            out.status = out.last_step.status;
            if (out.last_step.snapshot.has_value()) out.snapshot = out.last_step.snapshot;
            return out;
        }

        ++out.rounds;
        out.snapshot = out.last_step.snapshot;
        if (!wall_clock_) {
            const auto committed_at = store_.record(out.snapshot->head).at("committed_at").get<millis>();
            sim_floor = std::max(sim_floor, committed_at);
        }

        const auto committed_proposal = parse_proposal(store_.record(out.snapshot->head).at("proposal"));
        if (committed_proposal.kind != "action") {
            out.status = "committed";
            return out;
        }

        const millis tool_rem = std::min(options.tool_timeout_ms,
                                         std::max<millis>(1, options.step_timeout_ms - elapsed()));
        out.actions_executed += resume_pending_effects(
            subject, current_wall(), tool_rem, options.cancelled,
            &out.receipts, &out.actions_replayed);
        if (options.cancelled && options.cancelled()) {
            out.status = "cancelled";
            return out;
        }
        if (store_.pending_actions(subject).has_value()) {
            out.status = "timeout";
            return out;
        }
    }

    out.status = "action_limit_reached";
    return out;
}

RouteResult step_routed_gated(Store& store, RoutedRuntime& runtime,
                              const std::string& subject, const Route& route,
                              millis now, const PreAdmissionGate& gate) {
    validate_admission_context(route.context);
    const auto sched = store.schedule(subject, now);
    if (sched.at("status") != "ready") {
        RouteResult waiting;
        waiting.status = sched.at("occasion").is_null() ? "waiting" : sched.at("status").get<std::string>();
        return waiting;
    }
    if (!gate) return runtime.step(subject, route, now);

    const auto verdict = gate(store.snapshot(subject), sched);
    if (verdict.decision == GateDecision::defer) {
        RouteResult deferred;
        deferred.status = "deferred";
        deferred.attempts.push_back({{"executor", "cogg-noul/v1"}, {"status", "deferred"}, {"reason", verdict.reason}});
        return deferred;
    }
    if (verdict.decision == GateDecision::settle_silent) {
        RouteResult silent;
        if (auto settled = settle_noul(store, subject, now, route.context)) {
            silent.status = "settled_silent";
            silent.snapshot = std::move(settled);
            silent.attempts.push_back({{"executor", "cogg-noul/v1"}, {"status", "settled_silent"}, {"reason", verdict.reason}});
        } else {
            silent.status = "waiting";
        }
        return silent;
    }

    Route effective = route;
    if (!verdict.preferred_executor.empty()) {
        std::vector<std::string> reordered;
        reordered.push_back(verdict.preferred_executor);
        for (const auto& id : route.executors) {
            if (id != verdict.preferred_executor && reordered.size() < 8) {
                reordered.push_back(id);
            }
        }
        effective.executors = std::move(reordered);
    }
    return runtime.step(subject, effective, now);
}

} // namespace cogg

#include "cogg/kernel.hpp"
#ifdef COGG_HTTP
#include "cogg/http_backend.hpp"
#endif
#include <sstream>
#ifdef COGG_LLAMA
#include "cogg/llama_backend.hpp"
#endif
#include <csignal>
#include <iostream>
#include <fstream>
#include <thread>

namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
std::int64_t number(const char* arg) {
    std::size_t used = 0;
    const std::string s(arg);
    const auto n = std::stoll(s, &used);
    if (used != s.size() || n < 0) throw cogg::Error("expected a nonnegative integer");
    return n;
}
std::int64_t signed_number(const char* arg) {
    std::size_t used = 0;
    const std::string s(arg);
    const auto n = std::stoll(s, &used);
    if (used != s.size()) throw cogg::Error("expected an integer");
    return n;
}
std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (!item.empty()) out.push_back(item);
    }
    return out;
}
// Deliberately deterministic: demonstrates runtime mechanics, not intelligence.
class Counter final : public cogg::Backend {
public:
    explicit Counter(cogg::millis interval) : interval_(interval) {}
    std::string name() const override { return "demo-counter/v1"; }
    cogg::Proposal propose(const cogg::Present& p) override {
        const auto n = p.state.memory.value("counter", std::int64_t{0}) + 1;
        cogg::Proposal result;
        result.kind = p.occasion.kind == "external" ? "speech" : "reflection";
        if (result.kind == "speech") result.text = "Demo received: " + p.occasion.payload.dump();
        result.memory.push_back({"counter", n});
        if (interval_ > 0) result.wake_after_ms = interval_ * (1 + n % 3);
        return result;
    }
private:
    cogg::millis interval_;
};
void usage() {
    std::cout << "cogg-cli init DB SUBJECT [min-interval-ms max-attempts period-ms [max-wake-ms [seed-memory.json]]]\n"
                 "cogg-cli send DB SUBJECT IDEMPOTENCY-KEY TEXT\n"
                 "cogg-cli run DB SUBJECT [steps=0 idle-base-ms=0]\n"
                 "cogg-cli run-model DB SUBJECT MODEL.gguf [--steps N] [--ctx N]\n"
                 "    [--tokens N] [--threads N] [--n-gpu-layers N] [--main-gpu N] [--timeout-ms N] [--template NAME]\n"
                 "    [--release-context] [--once] [--internal-only] [--allow-abstention] [--allow-actions]\n"
                 "    [--context FILE (requires --once)] [--checkpoint-dir DIRECTORY] [--checkpoint-mib N]\n"
                 "cogg-cli run-route DB SUBJECT CONFIG --route ID[,ID...] [--allow-remote]\n"
                 "    [--timeout-ms N] [--attempt-timeout-ms N] [--require-exact-tokens]\n"
                 "    [--require-checkpoint] [--require-cancellation] [--context FILE] (one routed step)\n"
                 "cogg-cli watch DB SUBJECT WATCH-ID [--all-of SIG,...] [--any-of SIG,...]\n"
                 "    [--cancel-on SIG,...] [--deadline-ms N]\n"
                 "cogg-cli watches DB SUBJECT\n"
                 "cogg-cli signal DB SUBJECT SIGNAL-KEY DEDUP-KEY [PAYLOAD-JSON]\n"
                 "cogg-cli schedule DB SUBJECT\n"
                 "cogg-cli duration DB SUBJECT FROM-COMMIT TO-COMMIT\n"
                 "cogg-cli inspect DB SUBJECT\n"
                 "cogg-cli verify DB SUBJECT\n"
                 "cogg-cli recall DB SUBJECT QUERY [max-bytes strategy history]\n"
                 "cogg-cli rebuild-memory DB SUBJECT\n"
                 "cogg-cli memory-record DB SUBJECT NOTE-ID\n"
                 "run uses the deterministic demo backend; 0 steps runs until interrupted.\n"
                 "idle-base-ms=0 requests no autonomous wake. Positive values enable demo wakes.\n";
}
}
int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--help") { usage(); return 0; }
        if (argc < 4) { usage(); return 2; }
        const std::string command = argv[1], subject = argv[3];
        cogg::Store store(argv[2]);
        if (command == "init" && (argc == 4 || argc == 7 || argc == 8 || argc == 9)) {
            cogg::Limits limits;
            if (argc >= 7) limits = {number(argv[4]), number(argv[5]), number(argv[6])};
            if (argc >= 8) limits.max_wake_ms = number(argv[7]);
            cogg::json seed = cogg::json::object();
            if (argc == 9) {
                std::ifstream in(argv[8]);
                if (!in) throw cogg::Error("cannot open seed memory");
                in >> seed;
            }
            store.create(subject, limits, cogg::wall_now(), seed);
            std::cout << "created " << subject << " tick=0\n";
        } else if (command == "send" && argc == 6) {
            std::cout << store.submit(subject, argv[4], {{"text", argv[5]}}, cogg::wall_now()) << '\n';
        } else if (command == "schedule" && argc == 4) {
            std::cout << store.schedule(subject, cogg::wall_now()).dump() << '\n';
        } else if (command == "duration" && argc == 6) {
            std::cout << store.duration(subject, argv[4], argv[5]).dump() << '\n';
        } else if (command == "inspect" && argc == 4) {
            std::cout << store.timeline(subject).dump(2) << '\n';
        } else if (command == "recall" && (argc == 5 || argc == 8)) {
            cogg::MemoryPolicy policy; policy.query = argv[4];
            if (argc == 8) { policy.max_bytes = static_cast<std::size_t>(number(argv[5])); policy.strategy = argv[6]; policy.history = number(argv[7]) != 0; }
            std::cout << store.recall(subject, policy).dump(2) << '\n';
        } else if (command == "memory-record" && argc == 5) {
            std::cout << store.memory_record(subject, argv[4]).dump(2) << '\n';
        } else if (command == "rebuild-memory" && argc == 4) {
            store.rebuild_memory(subject); std::cout << "rebuilt memory index; subject unchanged\n";
        } else if (command == "watches" && argc == 4) {
            std::cout << store.active_watches(subject).dump(2) << '\n';
        } else if (command == "watch" && argc >= 5) {
            cogg::WatchSpec spec;
            spec.id = argv[4];
            for (int i = 5; i < argc; ++i) {
                const std::string flag = argv[i];
                if (++i >= argc) throw cogg::Error("missing value for " + flag);
                if (flag == "--all-of") spec.all_of = split_csv(argv[i]);
                else if (flag == "--any-of") spec.any_of = split_csv(argv[i]);
                else if (flag == "--cancel-on") spec.cancel_on = split_csv(argv[i]);
                else if (flag == "--deadline-ms") spec.deadline_after_ms = number(argv[i]);
                else throw cogg::Error("unknown watch option: " + flag);
            }
            const auto rec_id = store.watch(subject, spec, cogg::wall_now());
            std::cout << cogg::json({{"record_id", rec_id}, {"watch_id", spec.id}}).dump() << '\n';
        } else if (command == "signal" && (argc == 6 || argc == 7)) {
            cogg::json payload = cogg::json::object();
            if (argc == 7) payload = cogg::json::parse(argv[6]);
            const auto res = store.deliver_signal(subject, argv[4], argv[5], payload, cogg::wall_now());
            std::cout << cogg::json({{"signal_id", res.signal_id}, {"duplicate", res.duplicate},
                                     {"triggered_occasions", res.triggered_occasions}}).dump() << '\n';
        } else if (command == "verify" && argc == 4) {
            store.verify(subject);
            std::cout << "verified " << subject << " tick=" << store.snapshot(subject).tick << '\n';
        } else if (command == "run-route" && argc >= 7) {
#ifdef COGG_HTTP
            cogg::Route route;
            for (int i = 5; i < argc; ++i) {
                const std::string flag = argv[i];
                if (flag == "--allow-remote") { route.allow_remote = true; continue; }
                if (flag == "--require-exact-tokens") { route.require_exact_tokens = true; continue; }
                if (flag == "--require-checkpoint") { route.require_checkpoint = true; continue; }
                if (flag == "--require-cancellation") { route.require_cancellation = true; continue; }
                if (++i >= argc) throw cogg::Error("missing route option value");
                if (flag == "--context") {
                    std::ifstream file(argv[i]);
                    if (!file) throw cogg::Error("cannot open admission context");
                    file >> route.context;
                } else if (flag == "--route") {
                    std::istringstream in(argv[i]); std::string id;
                    while (std::getline(in, id, ',')) route.executors.push_back(id);
                } else if (flag == "--timeout-ms") route.timeout_ms = number(argv[i]);
                else if (flag == "--attempt-timeout-ms") route.attempt_timeout_ms = number(argv[i]);
                else throw cogg::Error("unknown route option");
            }
            std::ifstream input(argv[4]); cogg::json config;
            if (!input) throw cogg::Error("cannot open executor configuration");
            input >> config;
            cogg::Registry registry; cogg::register_http(registry, config);
            std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
            route.cancelled = [] { return stopping != 0; };
            cogg::RoutedRuntime runtime(store, registry, cogg::wall_now);
            auto result = runtime.step(subject, route, cogg::wall_now());
            cogg::json output = {{"status", result.status}, {"attempts", result.attempts}, {"maintenance_error", result.maintenance_error}};
            if (result.snapshot) {
                const auto& snap = *result.snapshot;
                output["subject"] = subject; output["tick"] = snap.tick; output["head"] = snap.head;
                output["proposal"] = store.record(snap.head).at("proposal");
                output["emission"] = store.record(snap.head).at("emission");
            } else output["schedule"] = store.schedule(subject, cogg::wall_now());
            std::cout << output.dump() << std::endl;
            if (result.status == "cancelled") return 130;
            if (result.status == "abstained") return 4;
            if (result.status != "committed" && result.status != "waiting") return 3;
#else
            throw cogg::Error("run-route requires a build with -DCOGG_HTTP=ON");
#endif
        } else if (command == "run-model" && argc >= 5) {
#ifdef COGG_LLAMA
            cogg::json context = nullptr;
            cogg::LlamaOptions options;
            options.model_path = argv[4];
            std::int64_t steps = 0;
            bool release = false, once = false;
            for (int i = 5; i < argc; ++i) {
                const std::string flag = argv[i];
                if (flag == "--release-context") { release = true; continue; }
                if (flag == "--once") { once = true; continue; }
                if (flag == "--allow-abstention") { options.allow_abstention = true; continue; }
                if (flag == "--allow-actions") { options.allow_actions = true; continue; }
                if (flag == "--internal-only") { options.internal_only = true; continue; }
                if (++i >= argc) throw cogg::Error("missing value for " + flag);
                if (flag == "--n-gpu-layers") {
                    const auto layers = signed_number(argv[i]);
                    if (layers < -1 || layers > 4096) throw cogg::Error("n-gpu-layers must be -1..4096");
                    options.n_gpu_layers = static_cast<int>(layers);
                    continue;
                }
                if (flag == "--main-gpu") {
                    const auto gpu = number(argv[i]);
                    if (gpu > 64) throw cogg::Error("main-gpu must be 0..64");
                    options.main_gpu = static_cast<int>(gpu);
                    continue;
                }
                if (flag == "--context") {
                    std::ifstream file(argv[i]);
                    if (!file) throw cogg::Error("cannot open admission context");
                    file >> context; continue;
                }
                if (flag == "--template") { options.chat_template = argv[i]; continue; }
                if (flag == "--checkpoint-dir") { options.checkpoint_directory = argv[i]; continue; }
                const auto n = number(argv[i]);
                if (flag == "--steps") steps = n;
                else if (flag == "--timeout-ms") options.timeout_ms = n;
                else if (flag == "--checkpoint-mib") {
                    if (n < 1 || n > 4096) throw cogg::Error("checkpoint limit must be 1..4096 MiB");
                    options.max_checkpoint_bytes = static_cast<std::uint64_t>(n) * 1048576;
                }
                else {
                    if (n > 131072) throw cogg::Error("inference option too large");
                    if (flag == "--ctx") options.context_tokens = static_cast<std::uint32_t>(n);
                    else if (flag == "--tokens") options.max_output_tokens = static_cast<std::uint32_t>(n);
                    else if (flag == "--threads") options.threads = static_cast<int>(n);
                    else throw cogg::Error("unknown option: " + flag);
                }
            }
            if (!context.is_null() && !once) throw cogg::Error("bound context requires --once");
            cogg::validate_admission_context(context);
            store.verify(subject);
            std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
            options.cancelled = [] { return stopping != 0; };
            cogg::LlamaBackend backend(options);
            cogg::Runtime runtime(store, backend, cogg::wall_now);
            std::cerr << "backend=" << backend.name() << '\n';
            std::int64_t done = 0;
            while (!stopping && (steps == 0 || done < steps)) {
                if (auto s = runtime.step(subject, cogg::wall_now(), context)) {
                    ++done;
                    const auto stats = backend.stats();
                    std::cout << cogg::json({{"subject", subject}, {"tick", s->tick}, {"head", s->head},
                        {"lifecycle", s->lifecycle}, {"memory", s->memory},
                        {"proposal", store.record(s->head).at("proposal")},
                        {"wake_plan", store.record(s->head).at("wake_plan")},
                        {"wake_at", s->wake_at ? cogg::json(*s->wake_at) : cogg::json(nullptr)},
                        {"inference", {{"prompt_tokens", stats.prompt_tokens},
                            {"reused_tokens", stats.reused_tokens}, {"generated_tokens", stats.generated_tokens}}},
                        {"checkpoint", {{"read", stats.checkpoint_read}, {"write", stats.checkpoint_write},
                            {"detail", stats.checkpoint_detail}}},
                        {"maintenance_error", runtime.maintenance_error()}}).dump() << std::endl;
                    if (release) backend.release_context();
                } else if (runtime.last_abstention()) {
                    std::cout << cogg::json({{"status", "abstained"}, {"subject", subject},
                        {"outcome", cogg::outcome_json(*runtime.last_abstention())}}).dump() << std::endl;
                    return 4;
                } else if (!once) std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                if (once) break;
            }
#else
            throw cogg::Error("run-model requires a build with -DCOGG_LLAMA=ON");
#endif
        } else if (command == "run" && argc >= 4 && argc <= 6) {
            const auto steps = argc >= 5 ? number(argv[4]) : 0;
            const auto interval = argc >= 6 ? number(argv[5]) : 0;
            if (interval > 86400000) throw cogg::Error("demo interval exceeds one day");
            store.verify(subject); // Refuse corrupt history before admission or inference.
            Counter backend(interval);
            cogg::Runtime runtime(store, backend, cogg::wall_now);
            std::signal(SIGINT, stop); std::signal(SIGTERM, stop);
            std::int64_t done = 0;
            while (!stopping && (steps == 0 || done < steps)) {
                if (auto s = runtime.step(subject, cogg::wall_now())) {
                    ++done;
                    std::cout << cogg::json({{"subject", subject}, {"tick", s->tick}, {"head", s->head},
                        {"lifecycle", s->lifecycle}, {"memory", s->memory}}).dump() << std::endl;
                } else std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            }
        } else { usage(); return 2; }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "cogg: " << e.what() << '\n'; return 1;
    }
}

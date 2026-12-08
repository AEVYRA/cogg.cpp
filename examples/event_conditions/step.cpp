#include "cogg/kernel.hpp"
#include <iostream>

using namespace cogg;

// One process, one admitted decision. The host translates the model's bounded
// answer into a proposal; Store still owns commit, conflict and recovery.
class StdioBackend final : public Backend {
public:
    explicit StdioBackend(std::string executor) : executor_(std::move(executor)) {}
    std::string name() const override { return executor_; }
    std::optional<MemoryPolicy> memory_policy() const override { return MemoryPolicy{}; }
    Proposal propose(const Present &p) override {
        std::cout << json({{"occasion", p.occasion.kind}, {"payload", p.occasion.payload},
                           {"memory", p.working_memory}}).dump() << std::endl;
        std::string answer;
        if (!std::getline(std::cin, answer))
            throw Error("decision interrupted");
        return parse_proposal(json::parse(answer));
    }
private:
    std::string executor_;
};

int main(int argc, char **argv) {
    try {
        if (argc != 4) throw Error("usage: cogg-event-step DB SUBJECT EXECUTOR");
        Store store(argv[1]);
        StdioBackend backend(argv[3]);
        Runtime runtime(store, backend, wall_now);
        auto result = runtime.step_result(argv[2], wall_now());
        if (result.exception) std::rethrow_exception(result.exception);
        if (!result.snapshot || result.status != "committed") throw Error(result.status);
        std::cout << json({{"head", result.snapshot->head}, {"tick", result.snapshot->tick}}).dump() << std::endl;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

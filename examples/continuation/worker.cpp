#include "cogg/kernel.hpp"
#include <iostream>

using namespace cogg;

namespace {
const std::string subject = "filing-desk";
const std::string permit = "filing-permit";
const std::string job = "pending-card";
const std::string wake_cue = "on-desk-open";

Attempt admit(Store &store, const std::string &executor) {
    auto attempt = store.admit(subject, executor, wall_now(), MemoryPolicy{});
    if (!attempt)
        throw Error("no eligible occasion");
    return std::move(*attempt);
}

void setup(Store &store, const std::string &tray) {
    if (tray != "BLUE" && tray != "GREEN")
        throw Error("unknown tray");
    store.create(subject, {1, 100, 60000}, wall_now());
    auto created = admit(store, "desk-feed");
    Proposal initial;
    initial.notes = {{"desk", "CLOSED", "fact"}, {permit, "Filing is authorized.", "fact"}};
    store.commit(created.id, initial, wall_now());
    store.submit(subject, "card-request", {{"task", "File card 27 in the " + tray + " tray."}}, wall_now());
}

void bulletin(Store &store, const std::string &mode) {
    if (mode != "open" && mode != "withdraw")
        throw Error("unknown bulletin");
    store.submit(subject, "desk-opening", {{"desk", "OPEN"}, {"withdraw_permit", mode == "withdraw"}}, wall_now());
    auto event = admit(store, "desk-feed");
    const auto &payload = event.present.occasion.payload;
    Proposal update;
    update.notes = {{"desk", payload.at("desk").get<std::string>(), "fact"}};
    if (payload.at("withdraw_permit").get<bool>())
        update.notes.push_back({permit, "Filing permission withdrawn.", "fact", "retracted"});
    for (const auto &note : event.present.memory_view.at("items")) {
        if (note.at("key") == wake_cue && note.at("status") == "active" && payload.at("desk") == "OPEN") {
            update.wake_after_ms = 1;
            update.notes.push_back({wake_cue, "Opening observed.", "prospective", "retracted"});
        }
    }
    store.commit(event.id, update, wall_now());
}

void decide(Store &store, const std::string &executor) {
    auto attempt = admit(store, executor);
    try {
        const auto &present = attempt.present;
        const auto &items = present.memory_view.at("items");
        const auto &event = present.occasion;
        json frame = {{"event", event.kind}, {"payload", event.payload}, {"items", items}};
        std::cout << frame.dump() << std::endl;
        std::string action;
        if (!std::getline(std::cin, action))
            throw Error("executor disconnected before selecting an action");

        std::string task = event.payload.value("task", std::string{});
        std::vector<std::string> evidence;
        for (const auto &note : items) {
            if (note.at("key") == job && note.at("status") == "open")
                task = note.at("text").get<std::string>();
            if (note.at("key") == permit)
                evidence.push_back(note.at("id").get<std::string>());
        }
        if (task.empty())
            throw Error("no task in this occasion or admitted memory");

        Proposal next;
        if (action == "WAIT") {
            if (event.payload.contains("task")) {
                next.notes = {{job, task, "task", "open"},
                              {wake_cue, "Reassess the pending card when the desk opens.", "prospective"},
                              {"filing-rule", "File only while the cited permission is valid.",
                               "procedure", "active", evidence}};
            }
        } else if (action == "FILE_BLUE" || action == "FILE_GREEN") {
            next.notes = {{job, task, "task", "closed"},
                          {"filed-card", action == "FILE_BLUE" ? "BLUE" : "GREEN", "fact"}};
        } else if (action == "STOP_REVOKED") {
            next.notes = {{job, task, "task", "retracted"}, {"stop-reason", "Permission withdrawn.", "episode"}};
        } else {
            throw Error("unknown action");
        }
        auto state = store.commit(attempt.id, next, wall_now());
        std::cout << json({{"head", state.head}, {"parent", present.state.head}, {"action", action},
                           {"executor", executor}, {"tick", state.tick}}).dump() << std::endl;
    } catch (const std::exception &) {
        store.fail(attempt.id, "filing decision failed");
        throw;
    }
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc != 4)
            throw Error("usage: cogg-continuation-worker DATABASE setup|bulletin|decide ARG");
        Store store(argv[1]);
        std::string command = argv[2];
        if (command == "setup") setup(store, argv[3]);
        else if (command == "bulletin") bulletin(store, argv[3]);
        else if (command == "decide") decide(store, argv[3]);
        else throw Error("unknown command");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

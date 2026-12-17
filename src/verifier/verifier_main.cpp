#include "protocol.hpp"
#include "scenario.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using namespace roborace::protocol;

struct LogEntry {
    int line_no = 0;
    int tick_num = -1;
    std::string tick;
    std::string actor;
    std::string event;
    std::string resource;
    std::string result;
    std::string req;
};

bool parse_kv(const std::string &token, const std::string &expected_key, std::string &out_val) {
    std::string prefix = expected_key + "=";
    if (token.rfind(prefix, 0) != 0) {
        return false;
    }
    out_val = token.substr(prefix.size());
    return !out_val.empty();
}

bool parse_int(const std::string &s, int &out) {
    if (s.empty()) {
        return false;
    }
    char *end = nullptr;
    long val = std::strtol(s.c_str(), &end, 10);
    if (*end != '\0') {
        return false;
    }
    out = static_cast<int>(val);
    return true;
}

bool parse_events_log(
    const std::string &path, std::vector<LogEntry> &out, int phase, std::string &err
) {
    std::ifstream file(path);
    if (!file.is_open()) {
        err = "failed to open log file: " + path;
        return false;
    }

    std::string line;
    int line_no = 0;
    while (std::getline(file, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        std::istringstream iss(line);
        std::vector<std::string> tokens;
        std::string tok;
        while (iss >> tok) {
            tokens.push_back(tok);
        }

        if (tokens.size() != 6) {
            err = "line " + std::to_string(line_no) + ": expected exactly 6 key=value fields";
            return false;
        }

        LogEntry e;
        e.line_no = line_no;
        if (!parse_kv(tokens[0], "tick", e.tick) || !parse_kv(tokens[1], "actor", e.actor) ||
            !parse_kv(tokens[2], "event", e.event) ||
            !parse_kv(tokens[3], "resource", e.resource) ||
            !parse_kv(tokens[4], "result", e.result) || !parse_kv(tokens[5], "req", e.req)) {
            err = "line " + std::to_string(line_no) + ": invalid field names or order";
            return false;
        }

        if (!parse_int(e.tick, e.tick_num) || e.tick_num < -1) {
            err = "line " + std::to_string(line_no) + ": invalid tick value: " + e.tick;
            return false;
        }

        if (phase == 1 && e.tick != "-1") {
            err = "line " + std::to_string(line_no) + ": Phase 1 requires tick=-1";
            return false;
        }

        out.push_back(std::move(e));
    }

    if (out.empty()) {
        err = "events.log is empty";
        return false;
    }
    return true;
}

bool is_request_event(const std::string &ev) {
    return ev == "UPLOAD" || ev == "REGISTER" || ev == "READY" || ev == "RECEIVE" || ev == "DONE";
}

bool has_disconnect(const std::vector<LogEntry> &entries) {
    for (const auto &e : entries) {
        if (e.event == "DISCONNECT") {
            return true;
        }
    }
    return false;
}

bool check_unique_registration(
    const std::vector<LogEntry> &entries, const std::unordered_set<std::string> &expected_robots
) {
    std::unordered_map<std::string, int> reg_count;
    std::unordered_map<std::string, std::string> req_to_robot;
    std::unordered_map<std::string, int> resp_count;
    std::unordered_map<std::string, int> cancel_count;

    for (const auto &e : entries) {
        if (e.event == "REGISTER" && e.result == "OK") {
            if (expected_robots.find(e.actor) == expected_robots.end() || e.req == "-") {
                return false;
            }
            if (++reg_count[e.actor] > 1) {
                return false;
            }
            req_to_robot[e.req] = e.actor;
        } else if (e.event == "RESPOND" && e.actor == ACTOR_SERVER && e.result == "REGISTERED") {
            auto it = req_to_robot.find(e.req);
            if (it == req_to_robot.end()) {
                return false;
            }
            ++resp_count[it->second];
        } else if (e.event == "CANCEL" && e.result == "DISCONNECTED") {
            auto it = req_to_robot.find(e.req);
            if (it != req_to_robot.end()) {
                ++cancel_count[it->second];
            }
        }
    }

    bool disconnected = has_disconnect(entries);
    for (const auto &robot : expected_robots) {
        int regs = reg_count[robot];
        if (!disconnected) {
            if (regs != 1 || resp_count[robot] != 1) {
                return false;
            }
        } else if (regs == 1) {
            if (resp_count[robot] + cancel_count[robot] != 1) {
                return false;
            }
        }
    }
    return true;
}

bool check_ready_before_start(
    const std::vector<LogEntry> &entries, const std::unordered_set<std::string> &expected_robots
) {
    int start_idx = -1;
    int start_count = 0;

    std::unordered_map<std::string, int> ready_idx;
    std::unordered_map<std::string, std::string> ready_req;
    std::unordered_map<std::string, int> ready_resp_idx;

    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (e.event == "START" && e.actor == ACTOR_SERVER && e.result == "OK" && e.req == "-") {
            ++start_count;
            start_idx = i;
        } else if (e.event == "READY" && e.result == "OK") {
            if (expected_robots.find(e.actor) == expected_robots.end() || e.req == "-") {
                return false;
            }
            if (ready_idx.count(e.actor)) {
                return false;
            }
            ready_idx[e.actor] = i;
            ready_req[e.req] = e.actor;
        } else if (
            e.event == "RESPOND" && e.actor == ACTOR_SERVER && e.result == "READY_ACCEPTED"
        ) {
            auto it = ready_req.find(e.req);
            if (it == ready_req.end()) {
                return false;
            }
            ready_resp_idx[it->second] = i;
        }
    }

    if (start_count > 1) {
        return false;
    }
    if (start_count == 0) {
        return has_disconnect(entries);
    }

    for (const auto &robot : expected_robots) {
        if (!ready_idx.count(robot) || !ready_resp_idx.count(robot)) {
            return false;
        }
        if (!(ready_idx[robot] < ready_resp_idx[robot] && ready_resp_idx[robot] < start_idx)) {
            return false;
        }
    }
    return true;
}

bool check_one_response_per_request(const std::vector<LogEntry> &entries) {
    std::unordered_map<std::string, int> req_idx;
    std::unordered_map<std::string, int> resp_count;
    std::unordered_map<std::string, int> cancel_count;
    std::unordered_set<std::string> error_reqs;

    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (is_request_event(e.event)) {
            if (e.req == "-" || req_idx.count(e.req)) {
                return false;
            }
            req_idx[e.req] = i;
        } else if (e.event == "ERROR") {
            if (e.req != "-") {
                error_reqs.insert(e.req);
            }
        } else if (e.event == "RESPOND" && e.actor == ACTOR_SERVER) {
            if (e.req == "-") {
                if (e.result != "ERROR") {
                    return false;
                }
                continue;
            }
            if (req_idx.count(e.req)) {
                if (i <= req_idx[e.req]) {
                    return false;
                }
                ++resp_count[e.req];
            } else if (e.result == "ERROR" && error_reqs.count(e.req)) {
                continue;
            } else {
                return false;
            }
        } else if (e.event == "CANCEL" && e.result == "DISCONNECTED") {
            if (!req_idx.count(e.req) || i <= req_idx[e.req]) {
                return false;
            }
            ++cancel_count[e.req];
        }
    }

    bool disconnected = has_disconnect(entries);
    for (const auto &kv : req_idx) {
        const std::string &req = kv.first;
        int r = resp_count[req];
        int c = cancel_count[req];
        if (!disconnected) {
            if (r != 1 || c != 0) {
                return false;
            }
        } else {
            if (r + c != 1) {
                return false;
            }
        }
    }
    return true;
}

bool check_no_action_before_start(const std::vector<LogEntry> &entries) {
    bool seen_start = false;
    for (const auto &e : entries) {
        if (e.event == "START" && e.actor == ACTOR_SERVER && e.result == "OK") {
            seen_start = true;
        } else if (e.event == "RECEIVE" && !seen_start) {
            return false;
        }
    }
    return true;
}

bool check_clean_session_end(
    const std::vector<LogEntry> &entries,
    const std::unordered_set<std::string> &expected_robots,
    int phase
) {
    int end_idx = -1;
    int end_count = 0;
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        if (entries[static_cast<std::size_t>(i)].event == "SESSION_END") {
            ++end_count;
            end_idx = i;
        }
    }
    if (end_count != 1) {
        return false;
    }

    const auto &se = entries[static_cast<std::size_t>(end_idx)];
    if (se.actor != ACTOR_SERVER || se.req != "-") {
        return false;
    }

    if (phase == 1) {
        if (end_idx != static_cast<int>(entries.size()) - 1) {
            return false;
        }
        bool disconnected = has_disconnect(entries);
        if (se.result == "OK") {
            if (disconnected) {
                return false;
            }
            std::unordered_map<std::string, std::string> done_req;
            std::unordered_set<std::string> done_acked;
            for (const auto &e : entries) {
                if (e.event == "DONE" && e.result == "OK" && e.req != "-") {
                    done_req[e.req] = e.actor;
                } else if (
                    e.event == "RESPOND" && e.actor == ACTOR_SERVER && e.result == "DONE_ACCEPTED"
                ) {
                    auto it = done_req.find(e.req);
                    if (it != done_req.end()) {
                        done_acked.insert(it->second);
                    }
                }
            }
            return done_acked.size() == expected_robots.size();
        }
        return se.result == "ABORTED";
    }

    // Phase 2: only H_CONTROLLER THREAD_END/JOIN may appear after SESSION_END
    for (int i = end_idx + 1; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (!(e.actor == ACTOR_SERVER && e.resource == "H_CONTROLLER" &&
              (e.event == "THREAD_END" || e.event == "JOIN"))) {
            return false;
        }
    }

    if (se.result == "OK") {
        bool seen_race_end = false;
        for (const auto &e : entries) {
            if (e.event == "RACE_END" && e.actor == ACTOR_SERVER) {
                seen_race_end = true;
            }
        }
        return seen_race_end;
    }
    return se.result == "ABORTED" && has_disconnect(entries);
}

bool check_single_chest_owner(const std::vector<LogEntry> &entries, const Scenario &scenario) {
    std::unordered_map<std::string, ChestSpec> chests;
    for (const auto &c : scenario.chests) {
        chests[c.id] = c;
    }
    std::unordered_map<std::string, std::string> chest_owner;
    std::unordered_map<std::string, int> pos;

    for (const auto &e : entries) {
        if (e.event == "MOVE" && e.result == "SUCCESS") {
            int p = 0;
            if (!parse_int(e.resource, p)) {
                return false;
            }
            pos[e.actor] = p;
        } else if (e.event == "OPEN") {
            auto it = chests.find(e.resource);
            if (it == chests.end()) {
                return false;
            }
            if (e.result == "SUCCESS") {
                if (e.tick_num < 1 || e.tick_num > scenario.max_ticks) {
                    return false;
                }
                if (!chest_owner[e.resource].empty()) {
                    return false;
                }
                if (pos[e.actor] != it->second.position) {
                    return false;
                }
                chest_owner[e.resource] = e.actor;
            } else if (e.result == "FAILED") {
                bool wrong_pos = (pos[e.actor] != it->second.position);
                bool already_owned = !chest_owner[e.resource].empty();
                if (!wrong_pos && !already_owned) {
                    return false;
                }
            } else if (e.result != "CANCELLED") {
                return false;
            }
        }
    }
    return true;
}

bool check_valid_movement(const std::vector<LogEntry> &entries, const Scenario &scenario) {
    std::unordered_map<std::string, ChestSpec> chests;
    for (const auto &c : scenario.chests) {
        chests[c.id] = c;
    }
    std::unordered_map<std::string, BridgeSpec> bridges;
    for (const auto &b : scenario.bridges) {
        bridges[b.id] = b;
    }

    std::unordered_map<std::string, int> pos;
    std::unordered_map<std::string, int> boost;
    std::unordered_map<std::string, int> bridge_occ;
    bool seen_race_end = false;

    for (const auto &e : entries) {
        if (e.event == "BRIDGE_ENTER" && e.result == "OK") {
            ++bridge_occ[e.resource];
        } else if (e.event == "BRIDGE_EXIT") {
            if (bridge_occ[e.resource] > 0) {
                --bridge_occ[e.resource];
            }
        } else if (e.event == "OPEN" && e.result == "SUCCESS") {
            auto it = chests.find(e.resource);
            if (it == chests.end()) {
                return false;
            }
            boost[e.actor] = it->second.boost_moves;
        } else if (e.event == "RACE_END") {
            seen_race_end = true;
        } else if (e.event == "MOVE") {
            int new_pos = 0;
            if (!parse_int(e.resource, new_pos) || new_pos < 0 || new_pos > scenario.track_length) {
                return false;
            }
            int p = pos[e.actor];
            int step = (boost[e.actor] > 0) ? 2 : 1;
            int expected_q = std::min(p + step, scenario.track_length);

            if (e.result == "SUCCESS") {
                if (seen_race_end || e.tick_num < 1 || e.tick_num > scenario.max_ticks) {
                    return false;
                }
                if (new_pos != expected_q) {
                    return false;
                }
                if (boost[e.actor] > 0) {
                    --boost[e.actor];
                }
                pos[e.actor] = new_pos;
            } else if (e.result == "BLOCKED") {
                if (new_pos != p) {
                    return false;
                }
                bool any_full = false;
                for (const auto &kv : bridges) {
                    const auto &b = kv.second;
                    if (p < b.start && b.start <= expected_q && bridge_occ[b.id] >= b.capacity) {
                        any_full = true;
                        break;
                    }
                }
                if (!any_full) {
                    return false;
                }
            } else if (e.result == "CANCELLED") {
                if (new_pos != p) {
                    return false;
                }
            } else {
                return false;
            }
        }
    }
    return true;
}

bool check_bridge_capacity(const std::vector<LogEntry> &entries, const Scenario &scenario) {
    std::unordered_map<std::string, BridgeSpec> bridges;
    for (const auto &b : scenario.bridges) {
        bridges[b.id] = b;
    }

    std::unordered_map<std::string, std::unordered_set<std::string>> inside;
    for (const auto &e : entries) {
        if (e.event == "BRIDGE_ENTER") {
            auto it = bridges.find(e.resource);
            if (it == bridges.end() || e.result != "OK") {
                return false;
            }
            if (!inside[e.resource].insert(e.actor).second) {
                return false;
            }
            if (static_cast<int>(inside[e.resource].size()) > it->second.capacity) {
                return false;
            }
        } else if (e.event == "BRIDGE_EXIT") {
            auto it = bridges.find(e.resource);
            if (it == bridges.end()) {
                return false;
            }
            if (inside[e.resource].erase(e.actor) != 1) {
                return false;
            }
        }
    }
    return true;
}

bool check_one_winner(const std::vector<LogEntry> &entries, const Scenario &scenario) {
    std::unordered_map<std::string, int> pos;
    int finish_count = 0;
    int finish_idx = -1;
    std::string finish_actor;

    int race_end_count = 0;
    int race_end_idx = -1;
    std::string race_end_res;
    std::string race_end_reason;

    bool seen_start = false;
    bool aborted_end = false;

    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (e.event == "START" && e.actor == ACTOR_SERVER) {
            seen_start = true;
        } else if (e.event == "MOVE" && e.result == "SUCCESS") {
            int p = 0;
            if (parse_int(e.resource, p)) {
                pos[e.actor] = p;
            }
        } else if (e.event == "FINISH" && e.resource == "TRACK" && e.result == "SUCCESS") {
            ++finish_count;
            finish_idx = i;
            finish_actor = e.actor;
            if (pos[e.actor] != scenario.track_length) {
                return false;
            }
        } else if (e.event == "RACE_END" && e.actor == ACTOR_SERVER) {
            ++race_end_count;
            race_end_idx = i;
            race_end_res = e.resource;
            race_end_reason = e.result;
        } else if (e.event == "SESSION_END" && e.result == "ABORTED") {
            aborted_end = true;
        }
    }

    if (!seen_start && aborted_end) {
        return finish_count == 0 && race_end_count == 0;
    }

    if (finish_count > 1 || race_end_count != 1) {
        return false;
    }

    if (finish_count == 1) {
        return race_end_reason == "WINNER" && race_end_res == finish_actor &&
               finish_idx < race_end_idx;
    }
    return (race_end_reason == "MAX_TICKS" || race_end_reason == "NO_ACTIVE_ROBOTS") &&
           race_end_res == "-";
}

bool check_request_completion(const std::vector<LogEntry> &entries) {
    struct ReqInfo {
        int receive_idx = -1;
        bool has_op_result = false;
        std::string op_result;
        bool has_respond = false;
        std::string resp_result;
        bool has_cancel = false;
    };

    std::unordered_map<std::string, ReqInfo> reqs;
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (e.event == "RECEIVE") {
            if (e.req == "-" || reqs.count(e.req)) {
                return false;
            }
            reqs[e.req].receive_idx = i;
        } else if ((e.event == "MOVE" || e.event == "OPEN") && e.req != "-") {
            auto it = reqs.find(e.req);
            if (it == reqs.end() || i <= it->second.receive_idx || it->second.has_op_result) {
                return false;
            }
            it->second.has_op_result = true;
            it->second.op_result = e.result;
        } else if (e.event == "RESPOND" && e.actor == ACTOR_SERVER && e.req != "-") {
            auto it = reqs.find(e.req);
            if (it != reqs.end()) {
                if (i <= it->second.receive_idx || it->second.has_respond) {
                    return false;
                }
                it->second.has_respond = true;
                it->second.resp_result = e.result;
            }
        } else if (e.event == "CANCEL" && e.result == "DISCONNECTED" && e.req != "-") {
            auto it = reqs.find(e.req);
            if (it != reqs.end()) {
                if (i <= it->second.receive_idx || it->second.has_cancel) {
                    return false;
                }
                it->second.has_cancel = true;
            }
        }
    }

    for (const auto &kv : reqs) {
        const auto &info = kv.second;
        if (info.has_cancel) {
            if (info.has_op_result || info.has_respond) {
                return false;
            }
        } else {
            if (!info.has_op_result || !info.has_respond || info.op_result != info.resp_result) {
                return false;
            }
        }
    }
    return true;
}

bool check_resource_cleanup(const std::vector<LogEntry> &entries, const Scenario &scenario) {
    std::unordered_map<std::string, std::unordered_set<std::string>> inside;
    for (const auto &b : scenario.bridges) {
        inside[b.id];
    }

    for (const auto &e : entries) {
        if (e.event == "BRIDGE_ENTER" && e.result == "OK") {
            inside[e.resource].insert(e.actor);
        } else if (e.event == "BRIDGE_EXIT") {
            inside[e.resource].erase(e.actor);
        }
    }

    for (const auto &kv : inside) {
        if (!kv.second.empty()) {
            return false;
        }
    }
    return true;
}

bool check_thread_lifecycle(
    const std::vector<LogEntry> &entries, const std::unordered_set<std::string> &expected_robots
) {
    struct ThreadInfo {
        int start_idx = -1;
        int end_idx = -1;
        int join_idx = -1;
    };

    std::unordered_map<std::string, ThreadInfo> threads;
    int session_end_idx = -1;

    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto &e = entries[static_cast<std::size_t>(i)];
        if (e.event == "SESSION_END") {
            session_end_idx = i;
        } else if (e.actor == ACTOR_SERVER && e.event == "THREAD_START" && e.result == "OK") {
            if (threads[e.resource].start_idx != -1) {
                return false;
            }
            threads[e.resource].start_idx = i;
        } else if (e.actor == ACTOR_SERVER && e.event == "THREAD_END" && e.result == "OK") {
            if (threads[e.resource].end_idx != -1) {
                return false;
            }
            threads[e.resource].end_idx = i;
        } else if (e.actor == ACTOR_SERVER && e.event == "JOIN" && e.result == "OK") {
            if (threads[e.resource].join_idx != -1) {
                return false;
            }
            threads[e.resource].join_idx = i;
        }
    }

    // Check H_CONTROLLER
    auto ctrl_it = threads.find("H_CONTROLLER");
    if (ctrl_it == threads.end() || ctrl_it->second.start_idx < 0 || ctrl_it->second.end_idx < 0 ||
        ctrl_it->second.start_idx >= ctrl_it->second.end_idx ||
        (session_end_idx >= 0 && ctrl_it->second.end_idx <= session_end_idx)) {
        return false;
    }

    // Check at least 2 workers W_1, W_2
    int worker_count = 0;
    for (const auto &kv : threads) {
        if (kv.first.rfind("W_", 0) == 0) {
            const auto &ti = kv.second;
            if (ti.start_idx < 0 || ti.end_idx < 0 || ti.join_idx < 0 ||
                !(ti.start_idx < ti.end_idx && ti.end_idx < ti.join_idx)) {
                return false;
            }
            ++worker_count;
        }
    }
    if (worker_count < 2) {
        return false;
    }

    // Check robot handler threads
    for (const auto &r : expected_robots) {
        std::string hname = "H_" + r;
        auto it = threads.find(hname);
        if (it == threads.end()) {
            return false;
        }
        const auto &ti = it->second;
        if (ti.start_idx < 0 || ti.end_idx < 0 || ti.join_idx < 0 ||
            !(ti.start_idx < ti.end_idx && ti.end_idx < ti.join_idx)) {
            return false;
        }
    }

    return true;
}

const char *pf(bool ok) {
    return ok ? "PASS" : "FAIL";
}

} // namespace

int main(int argc, char *argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0]
                  << " <scenario.race> <events.log> [--phase=1|--phase=2]\n";
        return 1;
    }

    std::string scenario_path = argv[1];
    std::string log_path = argv[2];
    int phase = 2;
    if (argc >= 4) {
        std::string arg3 = argv[3];
        if (arg3 == "--phase=1") {
            phase = 1;
        } else if (arg3 == "--phase=2") {
            phase = 2;
        } else {
            std::cerr << "Unsupported phase argument: " << arg3
                      << " (expected --phase=1 or --phase=2)\n";
            return 1;
        }
    }

    Scenario scenario;
    std::string err;
    if (!parse_scenario_file(scenario_path, scenario, &err)) {
        std::cerr << "[verifier] scenario error: " << err << '\n';
        return 1;
    }

    std::unordered_set<std::string> expected_robots;
    for (const auto &r : scenario.robots) {
        expected_robots.insert(r.id);
    }

    std::vector<LogEntry> entries;
    bool format_ok = parse_events_log(log_path, entries, phase, err);
    if (!format_ok) {
        std::cerr << "[verifier] log format error: " << err << '\n';
    }

    bool c_unique_reg = format_ok && check_unique_registration(entries, expected_robots);
    bool c_ready_start = format_ok && check_ready_before_start(entries, expected_robots);
    bool c_one_resp = format_ok && check_one_response_per_request(entries);
    bool c_no_action = format_ok && check_no_action_before_start(entries);
    bool c_clean_end = format_ok && check_clean_session_end(entries, expected_robots, phase);

    std::ostringstream report;
    bool all_pass = c_unique_reg && c_ready_start && c_one_resp && c_no_action && c_clean_end;

    if (phase == 1) {
        report << "schema=1 race_id=" << scenario.race_id << " phase=1 status=" << pf(all_pass)
               << '\n'
               << "check=unique_registration result=" << pf(c_unique_reg) << '\n'
               << "check=ready_before_start result=" << pf(c_ready_start) << '\n'
               << "check=one_response_per_request result=" << pf(c_one_resp) << '\n'
               << "check=no_action_before_start result=" << pf(c_no_action) << '\n'
               << "check=clean_session_end result=" << pf(c_clean_end) << '\n';
    } else {
        bool c_single_chest = format_ok && check_single_chest_owner(entries, scenario);
        bool c_valid_move = format_ok && check_valid_movement(entries, scenario);
        bool c_bridge_cap = format_ok && check_bridge_capacity(entries, scenario);
        bool c_one_winner = format_ok && check_one_winner(entries, scenario);
        bool c_req_comp = format_ok && check_request_completion(entries);
        bool c_res_clean = format_ok && check_resource_cleanup(entries, scenario);
        bool c_thread_life = format_ok && check_thread_lifecycle(entries, expected_robots);

        all_pass = all_pass && c_single_chest && c_valid_move && c_bridge_cap && c_one_winner &&
                   c_req_comp && c_res_clean && c_thread_life;

        report << "schema=1 race_id=" << scenario.race_id << " phase=2 status=" << pf(all_pass)
               << '\n'
               << "check=unique_registration result=" << pf(c_unique_reg) << '\n'
               << "check=ready_before_start result=" << pf(c_ready_start) << '\n'
               << "check=one_response_per_request result=" << pf(c_one_resp) << '\n'
               << "check=no_action_before_start result=" << pf(c_no_action) << '\n'
               << "check=clean_session_end result=" << pf(c_clean_end) << '\n'
               << "check=single_chest_owner result=" << pf(c_single_chest) << '\n'
               << "check=valid_movement result=" << pf(c_valid_move) << '\n'
               << "check=bridge_capacity result=" << pf(c_bridge_cap) << '\n'
               << "check=one_winner result=" << pf(c_one_winner) << '\n'
               << "check=request_completion result=" << pf(c_req_comp) << '\n'
               << "check=resource_cleanup result=" << pf(c_res_clean) << '\n'
               << "check=thread_lifecycle result=" << pf(c_thread_life) << '\n';
    }

    std::string report_str = report.str();
    std::cout << report_str;

    std::ofstream out_file("verify_report.txt", std::ios::out | std::ios::trunc);
    if (!out_file.is_open()) {
        std::cerr << "[verifier] failed to write verify_report.txt\n";
        return 1;
    }
    out_file << report_str;
    out_file.close();

    return all_pass ? 0 : 1;
}

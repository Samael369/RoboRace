#include "server_logic.hpp"
#include "cJSON.h"
#include "protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <utility>

namespace {

namespace proto = roborace::protocol;

bool extract_nonempty_string(const cJSON *obj, const char *key, std::string &out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr || item->valuestring[0] == '\0') {
        return false;
    }
    out = item->valuestring;
    return true;
}

std::string serialize_and_free(cJSON *obj) {
    if (obj == nullptr) {
        return "{}";
    }
    char *raw = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (raw == nullptr) {
        return "{}";
    }
    std::string result(raw);
    std::free(raw);
    return result;
}

timespec make_realtime_deadline(std::chrono::steady_clock::time_point target) {
    auto now_steady = std::chrono::steady_clock::now();
    auto delta = target - now_steady;
    if (delta < std::chrono::nanoseconds(0)) {
        delta = std::chrono::nanoseconds(0);
    }
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count();
    ts.tv_sec += static_cast<time_t>(ns / 1000000000LL);
    ts.tv_nsec += static_cast<long>(ns % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return ts;
}

} // namespace

ServerLogic::ServerLogic(ServerNet &net, Logger &logger, bool unsafe_mode)
    : net_(net), logger_(logger), unsafe_mode_(unsafe_mode) {
    pthread_mutex_init(&state_mux_, nullptr);
    pthread_cond_init(&collect_cond_, nullptr);
    pthread_mutex_init(&queue_mux_, nullptr);
    pthread_cond_init(&queue_cond_, nullptr);
    pthread_cond_init(&tick_done_cond_, nullptr);
}

ServerLogic::~ServerLogic() {
    {
        pthread_mutex_lock(&state_mux_);
        abort_requested_ = true;
        pthread_cond_broadcast(&collect_cond_);
        pthread_mutex_unlock(&state_mux_);
    }

    if (tick_thread_.joinable()) {
        tick_thread_.join();
    }
    stop_and_join_workers();

    for (auto &chest : chests_) {
        if (chest.barrier_initialized) {
            pthread_barrier_destroy(&chest.unsafe_barrier);
            chest.barrier_initialized = false;
        }
    }

    pthread_cond_destroy(&tick_done_cond_);
    pthread_cond_destroy(&queue_cond_);
    pthread_mutex_destroy(&queue_mux_);
    pthread_cond_destroy(&collect_cond_);
    pthread_mutex_destroy(&state_mux_);
}

void ServerLogic::send_response(
    int fd, const std::string &type, const std::string &req_id, const std::string &payload_json
) {
    cJSON *msg = cJSON_CreateObject();
    if (msg == nullptr) {
        return;
    }
    cJSON_AddStringToObject(msg, "type", type.c_str());
    cJSON_AddStringToObject(msg, "race_id", scenario_.race_id.c_str());
    cJSON_AddStringToObject(msg, "sender", std::string(proto::ACTOR_SERVER).c_str());
    if (req_id.empty()) {
        cJSON_AddNullToObject(msg, "reply_to");
    } else {
        cJSON_AddStringToObject(msg, "reply_to", req_id.c_str());
    }
    cJSON_AddRawToObject(msg, "payload", payload_json.c_str());

    net_.send_line(fd, serialize_and_free(msg));
}

void ServerLogic::send_error(
    int fd, const std::string &req_id, const std::string &code, const std::string &msg
) {
    cJSON *payload = cJSON_CreateObject();
    if (payload == nullptr) {
        return;
    }
    cJSON_AddStringToObject(payload, "code", code.c_str());
    cJSON_AddStringToObject(payload, "message", msg.c_str());
    std::string payload_str = serialize_and_free(payload);

    send_response(fd, std::string(proto::MSG_ERROR), req_id, payload_str);
    logger_.log(log_tick(), std::string(proto::ACTOR_SERVER), "RESPOND", "-", "ERROR", req_id);
}

void ServerLogic::broadcast_locked(const std::string &type, const std::string &payload_json) {
    cJSON *msg = cJSON_CreateObject();
    if (msg == nullptr) {
        return;
    }
    cJSON_AddStringToObject(msg, "type", type.c_str());
    cJSON_AddStringToObject(msg, "race_id", scenario_.race_id.c_str());
    cJSON_AddStringToObject(msg, "sender", std::string(proto::ACTOR_SERVER).c_str());
    cJSON_AddRawToObject(msg, "payload", payload_json.c_str());

    std::string serialized = serialize_and_free(msg);
    if (controller_fd_ >= 0) {
        net_.send_line(controller_fd_, serialized);
    }
    for (const auto &r : robots_) {
        if (r.connected && r.fd >= 0) {
            net_.send_line(r.fd, serialized);
        }
    }
}

void ServerLogic::spawn_workers_locked() {
    if (workers_spawned_) {
        return;
    }
    workers_spawned_ = true;
    constexpr int kNumWorkers = 2;
    for (int i = 1; i <= kNumWorkers; ++i) {
        logger_.log(
            -1, std::string(proto::ACTOR_SERVER), "THREAD_START", "W_" + std::to_string(i), "OK",
            "-"
        );
        worker_threads_.emplace_back(&ServerLogic::worker_loop, this, i);
    }
}

void ServerLogic::stop_and_join_workers() {
    {
        pthread_mutex_lock(&queue_mux_);
        workers_shutdown_ = true;
        pthread_cond_broadcast(&queue_cond_);
        pthread_mutex_unlock(&queue_mux_);
    }

    for (std::size_t i = 0; i < worker_threads_.size(); ++i) {
        if (worker_threads_[i].joinable()) {
            worker_threads_[i].join();
            logger_.log(
                log_tick(), std::string(proto::ACTOR_SERVER), "JOIN", "W_" + std::to_string(i + 1),
                "OK", "-"
            );
        }
    }
    worker_threads_.clear();
}

void ServerLogic::on_line(int client_fd, const std::string &line) {
    pthread_mutex_lock(&state_mux_);

    if (phase_ == SessionPhase::FINISHED || phase_ == SessionPhase::ABORTED) {
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    auto &session = sessions_[client_fd];
    session.fd = client_fd;

    const char *parse_end = nullptr;
    cJSON *root = cJSON_ParseWithOpts(line.c_str(), &parse_end, 1);
    if (root == nullptr || parse_end != line.c_str() + line.size() || !cJSON_IsObject(root)) {
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        std::string actor = session.actor_id.empty() ? "-" : session.actor_id;
        std::string code(proto::ERR_INVALID_JSON);
        logger_.log(log_tick(), actor, "ERROR", "-", code, "-");
        send_error(client_fd, "", code, "Malformed JSON message");
        bool was_registered = session.registered;
        net_.close_client(client_fd);
        if (was_registered && !started_) {
            abort_before_start_locked();
        }
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    std::string req_id;
    bool has_req_id = extract_nonempty_string(root, "request_id", req_id);

    std::string sender;
    bool has_sender = extract_nonempty_string(root, "sender", sender);
    std::string err_actor =
        has_sender ? sender : (session.actor_id.empty() ? "-" : session.actor_id);

    std::string type;
    std::string race_id;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");

    if (!extract_nonempty_string(root, "type", type) ||
        !extract_nonempty_string(root, "race_id", race_id) || !has_sender || !has_req_id ||
        !cJSON_IsObject(payload)) {
        cJSON_Delete(root);
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
        send_error(client_fd, req_id, code, "Missing or invalid message envelope fields");
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (!used_req_ids_.insert(req_id).second) {
        cJSON_Delete(root);
        std::string code(proto::ERR_DUPLICATE_ID);
        logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
        send_error(client_fd, req_id, code, "Duplicate request_id: " + req_id);
        bool was_registered = session.registered;
        net_.close_client(client_fd);
        if (was_registered && !started_) {
            abort_before_start_locked();
        }
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (session.registered && sender != session.actor_id) {
        cJSON_Delete(root);
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), session.actor_id, "ERROR", "-", code, req_id);
        send_error(client_fd, req_id, code, "Sender does not match registered connection identity");
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (phase_ != SessionPhase::WAIT_SCENARIO && race_id != scenario_.race_id) {
        cJSON_Delete(root);
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
        send_error(client_fd, req_id, code, "race_id does not match active scenario");
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (type == proto::MSG_SCENARIO_UPLOAD) {
        const cJSON *scenario_obj = cJSON_GetObjectItemCaseSensitive(payload, "scenario");
        if (!cJSON_IsObject(scenario_obj)) {
            cJSON_Delete(root);
            std::string code(proto::ERR_INVALID_SCENARIO);
            logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
            send_error(
                client_fd, req_id, code, "SCENARIO_UPLOAD payload must contain scenario object"
            );
            pthread_mutex_unlock(&state_mux_);
            return;
        }
        std::string scenario_race_id;
        if (extract_nonempty_string(scenario_obj, "race_id", scenario_race_id) &&
            scenario_race_id != race_id) {
            cJSON_Delete(root);
            std::string code(proto::ERR_INVALID_SCENARIO);
            logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
            send_error(client_fd, req_id, code, "Envelope race_id does not match scenario.race_id");
            pthread_mutex_unlock(&state_mux_);
            return;
        }
        char *scenario_raw = cJSON_PrintUnformatted(scenario_obj);
        cJSON_Delete(root);
        if (scenario_raw == nullptr) {
            std::string code(proto::ERR_INVALID_SCENARIO);
            logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
            send_error(client_fd, req_id, code, "Failed to serialize scenario object");
            pthread_mutex_unlock(&state_mux_);
            return;
        }
        std::string scenario_str(scenario_raw);
        std::free(scenario_raw);
        handle_scenario_upload(client_fd, sender, req_id, scenario_str);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (type == proto::MSG_REGISTER_ROBOT) {
        std::string robot_id;
        if (!extract_nonempty_string(payload, "robot_id", robot_id) || robot_id != sender) {
            cJSON_Delete(root);
            std::string code(proto::ERR_INVALID_MESSAGE);
            logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
            send_error(
                client_fd, req_id, code, "REGISTER_ROBOT payload.robot_id must match sender"
            );
            pthread_mutex_unlock(&state_mux_);
            return;
        }
        cJSON_Delete(root);
        handle_register_robot(client_fd, sender, req_id);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (type == proto::MSG_READY) {
        cJSON_Delete(root);
        handle_ready(client_fd, sender, req_id);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (type == proto::MSG_ACTION_REQUEST) {
        std::string action;
        std::string resource;
        if (!extract_nonempty_string(payload, "action", action)) {
            cJSON_Delete(root);
            std::string code(proto::ERR_INVALID_MESSAGE);
            logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
            send_error(client_fd, req_id, code, "ACTION_REQUEST missing action field");
            pthread_mutex_unlock(&state_mux_);
            return;
        }
        extract_nonempty_string(payload, "resource", resource);
        cJSON_Delete(root);
        handle_action_request(client_fd, sender, req_id, action, resource);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (type == proto::MSG_CLIENT_DONE) {
        cJSON_Delete(root);
        handle_client_done(client_fd, sender, req_id);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    cJSON_Delete(root);
    std::string code(proto::ERR_INVALID_MESSAGE);
    logger_.log(log_tick(), err_actor, "ERROR", "-", code, req_id);
    send_error(client_fd, req_id, code, "Unknown or unsupported message type: " + type);
    pthread_mutex_unlock(&state_mux_);
}

void ServerLogic::handle_scenario_upload(
    int fd, const std::string &sender, const std::string &req_id, const std::string &payload_str
) {
    if (phase_ != SessionPhase::WAIT_SCENARIO) {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Scenario already uploaded");
        return;
    }
    if (sender != proto::ACTOR_CONTROLLER) {
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Only CONTROLLER may upload scenario");
        return;
    }

    Scenario parsed;
    std::string parse_err;
    if (!parse_scenario_json(payload_str, parsed, &parse_err)) {
        std::string code(proto::ERR_INVALID_SCENARIO);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, parse_err);
        return;
    }

    scenario_ = std::move(parsed);
    robots_.resize(scenario_.robots.size());
    for (std::size_t i = 0; i < scenario_.robots.size(); ++i) {
        robots_[i].id = scenario_.robots[i].id;
        robot_idx_[robots_[i].id] = i;
    }
    chests_.clear();
    chests_.reserve(scenario_.chests.size());
    for (std::size_t i = 0; i < scenario_.chests.size(); ++i) {
        ChestRuntime cr;
        cr.id = scenario_.chests[i].id;
        cr.position = scenario_.chests[i].position;
        cr.boost_moves = scenario_.chests[i].boost_moves;
        chests_.push_back(std::move(cr));
        chest_idx_[scenario_.chests[i].id] = i;
    }
    bridges_.clear();
    for (const auto &b : scenario_.bridges) {
        BridgeRuntime br;
        br.id = b.id;
        br.start = b.start;
        br.end = b.end;
        br.capacity = b.capacity;
        bridges_.push_back(std::move(br));
    }
    std::sort(bridges_.begin(), bridges_.end(), [](const BridgeRuntime &a, const BridgeRuntime &b) {
        return a.start < b.start;
    });

    auto &session = sessions_[fd];
    session.actor_id = std::string(proto::ACTOR_CONTROLLER);
    session.is_controller = true;
    session.registered = true;
    session.thread_started = true;
    controller_fd_ = fd;
    phase_ = SessionPhase::WAIT_ROBOTS;

    logger_.log(-1, session.actor_id, "UPLOAD", "-", "OK", req_id);
    send_response(fd, std::string(proto::MSG_SCENARIO_ACCEPTED), req_id, "{}");
    logger_.log(
        -1, std::string(proto::ACTOR_SERVER), "RESPOND", "-",
        std::string(proto::MSG_SCENARIO_ACCEPTED), req_id
    );
    logger_.log(-1, std::string(proto::ACTOR_SERVER), "THREAD_START", "H_CONTROLLER", "OK", "-");

    spawn_workers_locked();
}

void ServerLogic::handle_register_robot(
    int fd, const std::string &sender, const std::string &req_id
) {
    if (phase_ != SessionPhase::WAIT_ROBOTS) {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "REGISTER_ROBOT is only allowed in WAIT_ROBOTS phase");
        return;
    }

    auto &session = sessions_[fd];
    if (session.registered) {
        std::string code(proto::ERR_DUPLICATE_ID);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Connection already registered");
        net_.close_client(fd);
        return;
    }

    auto r_it = robot_idx_.find(sender);
    if (r_it == robot_idx_.end()) {
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Unknown robot_id: " + sender);
        return;
    }

    if (!registered_robots_.insert(sender).second) {
        std::string code(proto::ERR_DUPLICATE_ID);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Duplicate robot_id: " + sender);
        net_.close_client(fd);
        return;
    }

    session.actor_id = sender;
    session.is_controller = false;
    session.registered = true;
    session.thread_started = true;

    RobotRuntime &robot = robots_[r_it->second];
    robot.fd = fd;
    robot.orig_fd = fd;
    robot.connected = true;

    logger_.log(-1, std::string(proto::ACTOR_SERVER), "THREAD_START", "H_" + sender, "OK", "-");
    logger_.log(-1, sender, "REGISTER", "-", "OK", req_id);
    send_response(fd, std::string(proto::MSG_REGISTERED), req_id, "{}");
    logger_.log(
        -1, std::string(proto::ACTOR_SERVER), "RESPOND", "-", std::string(proto::MSG_REGISTERED),
        req_id
    );
}

void ServerLogic::handle_ready(int fd, const std::string &sender, const std::string &req_id) {
    auto &session = sessions_[fd];
    if (phase_ != SessionPhase::WAIT_ROBOTS || !session.registered || session.is_controller ||
        session.ready) {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "READY is not valid in current state");
        return;
    }

    session.ready = true;
    RobotRuntime &robot = robots_[robot_idx_[sender]];
    robot.ready = true;

    logger_.log(-1, session.actor_id, "READY", "-", "OK", req_id);
    send_response(fd, std::string(proto::MSG_READY_ACCEPTED), req_id, "{}");
    logger_.log(
        -1, std::string(proto::ACTOR_SERVER), "RESPOND", "-",
        std::string(proto::MSG_READY_ACCEPTED), req_id
    );

    std::size_t ready_count = 0;
    for (const auto &r : robots_) {
        if (r.connected && r.ready) {
            ++ready_count;
        }
    }

    if (ready_count == robots_.size()) {
        phase_ = SessionPhase::RUNNING;
        started_ = true;
        current_tick_ = 0;
        logger_.log(0, std::string(proto::ACTOR_SERVER), "START", "-", "OK", "-");
        broadcast_locked(std::string(proto::MSG_START), "{\"tick\":0}");
        tick_thread_ = std::thread(&ServerLogic::tick_loop, this);
    }
}

void ServerLogic::handle_action_request(
    int fd,
    const std::string &sender,
    const std::string &req_id,
    const std::string &action,
    const std::string &resource
) {
    auto &session = sessions_[fd];
    if (race_finished_) {
        return;
    }
    if (phase_ != SessionPhase::RUNNING || !session.registered || session.is_controller ||
        session.done) {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "ACTION_REQUEST is only allowed while RUNNING");
        return;
    }

    std::string log_resource;
    if (action == "MOVE") {
        if (!resource.empty()) {
            std::string code(proto::ERR_INVALID_MESSAGE);
            logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
            send_error(fd, req_id, code, "MOVE action must not specify a resource");
            return;
        }
        log_resource = "TRACK";
    } else if (action == "OPEN") {
        if (resource.empty() || chest_idx_.find(resource) == chest_idx_.end()) {
            std::string code(proto::ERR_INVALID_MESSAGE);
            logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
            send_error(fd, req_id, code, "OPEN action references unknown chest: " + resource);
            return;
        }
        log_resource = resource;
    } else {
        std::string code(proto::ERR_INVALID_MESSAGE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Unsupported action: " + action);
        return;
    }

    RobotRuntime &robot = robots_[robot_idx_[sender]];
    if (collecting_ && !robot.submitted_this_tick) {
        robot.submitted_this_tick = true;
        robot.active_req_id = req_id;
        robot.active_resource = log_resource;
        robot.req_status = ReqStatus::PENDING;

        logger_.log(current_tick_, sender, "RECEIVE", log_resource, action, req_id);

        {
            pthread_mutex_lock(&queue_mux_);
            active_queue_.push_back(
                ActionTask{sender, fd, req_id, action, resource, current_tick_}
            );
            pthread_mutex_unlock(&queue_mux_);
        }
        pthread_cond_broadcast(&collect_cond_);
    } else if (!robot.has_buffered_msg) {
        robot.has_buffered_msg = true;
        robot.buffered_is_done = false;
        robot.buffered_req_id = req_id;
        robot.buffered_action = action;
        robot.buffered_resource = resource;
    } else {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Too many pipelined requests");
    }
}

void ServerLogic::handle_client_done(int fd, const std::string &sender, const std::string &req_id) {
    auto &session = sessions_[fd];
    if (race_finished_) {
        return;
    }
    if (phase_ != SessionPhase::RUNNING || !session.registered || session.is_controller ||
        session.done) {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "CLIENT_DONE is not valid in current state");
        return;
    }

    RobotRuntime &robot = robots_[robot_idx_[sender]];
    if (collecting_ && !robot.submitted_this_tick) {
        robot.submitted_this_tick = true;
        robot.done = true;
        session.done = true;
        logger_.log(current_tick_, sender, "DONE", "-", "OK", req_id);
        send_response(fd, std::string(proto::MSG_DONE_ACCEPTED), req_id, "{}");
        logger_.log(
            current_tick_, std::string(proto::ACTOR_SERVER), "RESPOND", "-",
            std::string(proto::MSG_DONE_ACCEPTED), req_id
        );
        pthread_cond_broadcast(&collect_cond_);
    } else if (!robot.has_buffered_msg) {
        robot.has_buffered_msg = true;
        robot.buffered_is_done = true;
        robot.buffered_req_id = req_id;
    } else {
        std::string code(proto::ERR_INVALID_STATE);
        logger_.log(log_tick(), sender, "ERROR", "-", code, req_id);
        send_error(fd, req_id, code, "Too many pipelined requests");
    }
}

void ServerLogic::release_robot_bridges_locked(
    const std::string &robot_id, const std::string &reason_result
) {
    for (auto &b : bridges_) {
        auto it = b.inside_robots.find(robot_id);
        if (it != b.inside_robots.end()) {
            b.inside_robots.erase(it);
            if (b.occupancy > 0) {
                --b.occupancy;
            }
            logger_.log(log_tick(), robot_id, "BRIDGE_EXIT", b.id, reason_result, "-");
        }
    }
}

void ServerLogic::abort_before_start_locked() {
    if (phase_ == SessionPhase::ABORTED || phase_ == SessionPhase::FINISHED) {
        return;
    }
    phase_ = SessionPhase::ABORTED;
    abort_requested_ = true;
    logger_.log(-1, std::string(proto::ACTOR_SERVER), "SESSION_END", "-", "ABORTED", "-");
    net_.stop();
}

void ServerLogic::on_disconnect(int client_fd) {
    pthread_mutex_lock(&state_mux_);

    auto it = sessions_.find(client_fd);
    if (it == sessions_.end()) {
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    ClientSession &session = it->second;
    if (phase_ == SessionPhase::FINISHED || phase_ == SessionPhase::ABORTED || race_finished_) {
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (!session.registered) {
        logger_.log(log_tick(), "-", "DISCONNECT", "-", "EOF", "-");
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    logger_.log(log_tick(), session.actor_id, "DISCONNECT", "-", "EOF", "-");

    if (session.is_controller) {
        controller_fd_ = -1;
        if (!started_) {
            abort_before_start_locked();
        }
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    auto r_it = robot_idx_.find(session.actor_id);
    if (r_it != robot_idx_.end()) {
        RobotRuntime &robot = robots_[r_it->second];
        robot.connected = false;
        robot.fd = -1;

        release_robot_bridges_locked(robot.id, "DISCONNECTED");

        if (robot.req_status == ReqStatus::PENDING) {
            robot.req_status = ReqStatus::CANCELLED;
            std::string res = robot.active_resource.empty() ? "-" : robot.active_resource;
            logger_.log(log_tick(), robot.id, "CANCEL", res, "DISCONNECTED", robot.active_req_id);
            robot.active_req_id.clear();
            robot.active_resource.clear();
        }
    }

    if (!started_) {
        abort_before_start_locked();
    } else {
        pthread_cond_broadcast(&collect_cond_);
    }

    pthread_mutex_unlock(&state_mux_);
}

void ServerLogic::on_handler_exit(int client_fd) {
    pthread_mutex_lock(&state_mux_);
    auto it = sessions_.find(client_fd);
    if (it != sessions_.end()) {
        ClientSession &session = it->second;
        if (session.thread_started && !session.thread_ended) {
            session.thread_ended = true;
            std::string res = session.is_controller ? "H_CONTROLLER" : ("H_" + session.actor_id);
            logger_.log(log_tick(), std::string(proto::ACTOR_SERVER), "THREAD_END", res, "OK", "-");
        }
    }
    pthread_mutex_unlock(&state_mux_);
}

void ServerLogic::tick_loop() {
    for (int t = 1; t <= scenario_.max_ticks; ++t) {
        pthread_mutex_lock(&state_mux_);
        if (race_finished_ || abort_requested_) {
            pthread_mutex_unlock(&state_mux_);
            break;
        }

        current_tick_ = t;
        collecting_ = true;

        int active_count = 0;
        for (auto &r : robots_) {
            r.submitted_this_tick = false;
            if (!r.connected || r.done) {
                continue;
            }
            ++active_count;
            if (r.has_buffered_msg) {
                r.has_buffered_msg = false;
                r.submitted_this_tick = true;
                if (r.buffered_is_done) {
                    r.done = true;
                    sessions_[r.fd].done = true;
                    logger_.log(t, r.id, "DONE", "-", "OK", r.buffered_req_id);
                    send_response(
                        r.fd, std::string(proto::MSG_DONE_ACCEPTED), r.buffered_req_id, "{}"
                    );
                    logger_.log(
                        t, std::string(proto::ACTOR_SERVER), "RESPOND", "-",
                        std::string(proto::MSG_DONE_ACCEPTED), r.buffered_req_id
                    );
                } else {
                    std::string log_res =
                        (r.buffered_action == "MOVE") ? "TRACK" : r.buffered_resource;
                    r.active_req_id = r.buffered_req_id;
                    r.active_resource = log_res;
                    r.req_status = ReqStatus::PENDING;
                    logger_.log(t, r.id, "RECEIVE", log_res, r.buffered_action, r.buffered_req_id);
                    pthread_mutex_lock(&queue_mux_);
                    active_queue_.push_back(
                        ActionTask{
                            r.id, r.fd, r.buffered_req_id, r.buffered_action, r.buffered_resource, t
                        }
                    );
                    pthread_mutex_unlock(&queue_mux_);
                }
            }
        }

        if (active_count == 0) {
            collecting_ = false;
            finish_reason_ = std::string(proto::REASON_NO_ACTIVE_ROBOTS);
            finish_tick_ = t;
            pthread_mutex_unlock(&state_mux_);
            break;
        }

        auto start_time = std::chrono::steady_clock::now();
        auto min_deadline = start_time + std::chrono::milliseconds(scenario_.tick_ms);
        int timeout_ms = std::max(5000, 2 * scenario_.tick_ms);
        auto max_deadline = start_time + std::chrono::milliseconds(timeout_ms);

        while (!abort_requested_ && !race_finished_) {
            bool all_submitted = true;
            for (const auto &r : robots_) {
                if (r.connected && !r.done && !r.submitted_this_tick) {
                    all_submitted = false;
                    break;
                }
            }

            auto now = std::chrono::steady_clock::now();
            if (now >= max_deadline) {
                break;
            }
            if (all_submitted && now >= min_deadline) {
                break;
            }

            auto wait_until = all_submitted ? min_deadline : max_deadline;
            timespec ts = make_realtime_deadline(wait_until);
            pthread_cond_timedwait(&collect_cond_, &state_mux_, &ts);
        }

        collecting_ = false;
        if (abort_requested_) {
            pthread_mutex_unlock(&state_mux_);
            break;
        }

        // Handle any timed-out robots
        for (auto &r : robots_) {
            if (r.connected && !r.done && !r.submitted_this_tick) {
                int old_fd = r.fd;
                r.connected = false;
                r.fd = -1;
                logger_.log(t, r.id, "DISCONNECT", "-", "TIMEOUT", "-");
                release_robot_bridges_locked(r.id, "DISCONNECTED");
                if (old_fd >= 0) {
                    net_.close_client(old_fd);
                }
            }
        }

        if (unsafe_mode_) {
            pthread_mutex_lock(&queue_mux_);
            std::unordered_map<std::string, int> open_counts;
            for (const auto &task : active_queue_) {
                if (task.action == "OPEN") {
                    ++open_counts[task.resource];
                }
            }
            pthread_mutex_unlock(&queue_mux_);

            for (auto &chest : chests_) {
                if (!chest.unsafe_barrier_used && chest.owner.empty() &&
                    open_counts[chest.id] >= 2) {
                    if (chest.barrier_initialized) {
                        pthread_barrier_destroy(&chest.unsafe_barrier);
                    }
                    pthread_barrier_init(&chest.unsafe_barrier, nullptr, 2);
                    chest.barrier_initialized = true;
                    chest.unsafe_barrier_armed = true;
                }
            }
        }

        int batch_size = 0;
        {
            pthread_mutex_lock(&queue_mux_);
            batch_size = static_cast<int>(active_queue_.size());
            if (batch_size > 0) {
                pending_tasks_ = batch_size;
                workers_can_pop_ = true;
                pthread_cond_broadcast(&queue_cond_);
            }
            pthread_mutex_unlock(&queue_mux_);
        }
        pthread_mutex_unlock(&state_mux_);

        if (batch_size > 0) {
            pthread_mutex_lock(&queue_mux_);
            while (pending_tasks_ > 0 && !workers_shutdown_) {
                pthread_cond_wait(&tick_done_cond_, &queue_mux_);
            }
            workers_can_pop_ = false;
            pthread_mutex_unlock(&queue_mux_);
        }

        pthread_mutex_lock(&state_mux_);
        if (race_finished_) {
            pthread_mutex_unlock(&state_mux_);
            break;
        }
        bool any_active = false;
        for (const auto &r : robots_) {
            if (r.connected && !r.done) {
                any_active = true;
                break;
            }
        }
        if (!any_active) {
            finish_reason_ = std::string(proto::REASON_NO_ACTIVE_ROBOTS);
            finish_tick_ = t;
            pthread_mutex_unlock(&state_mux_);
            break;
        }
        if (t == scenario_.max_ticks) {
            finish_reason_ = std::string(proto::REASON_MAX_TICKS);
            finish_tick_ = t;
            pthread_mutex_unlock(&state_mux_);
            break;
        }
        pthread_mutex_unlock(&state_mux_);
    }

    // End of race sequence
    int ctrl_fd_copy = -1;
    std::vector<std::pair<std::string, int>> robot_joins;
    {
        pthread_mutex_lock(&state_mux_);
        race_finished_ = true;
        if (finish_reason_.empty()) {
            finish_reason_ = std::string(proto::REASON_MAX_TICKS);
            finish_tick_ = std::max(0, current_tick_);
        }
        if (finish_reason_ != proto::REASON_WINNER) {
            logger_.log(
                finish_tick_, std::string(proto::ACTOR_SERVER), "RACE_END", "-", finish_reason_, "-"
            );
        }

        for (const auto &r : robots_) {
            if (r.connected) {
                release_robot_bridges_locked(r.id, "SHUTDOWN");
            }
            if (r.orig_fd >= 0) {
                robot_joins.emplace_back(r.id, r.orig_fd);
            }
        }

        cJSON *payload = cJSON_CreateObject();
        if (winner_id_.empty()) {
            cJSON_AddNullToObject(payload, "winner");
        } else {
            cJSON_AddStringToObject(payload, "winner", winner_id_.c_str());
        }
        cJSON_AddNumberToObject(payload, "tick", finish_tick_);
        cJSON_AddStringToObject(payload, "reason", finish_reason_.c_str());
        broadcast_locked(std::string(proto::MSG_RACE_FINISHED), serialize_and_free(payload));

        ctrl_fd_copy = controller_fd_;
        pthread_mutex_unlock(&state_mux_);
    }

    // Join all robot handler threads
    for (const auto &rj : robot_joins) {
        net_.join_client_thread(rj.second);
        logger_.log(
            finish_tick_, std::string(proto::ACTOR_SERVER), "JOIN", "H_" + rj.first, "OK", "-"
        );
    }

    // Stop and join all worker threads
    stop_and_join_workers();

    // Send SESSION_FINISHED to Controller and log SESSION_END
    if (ctrl_fd_copy >= 0) {
        cJSON *msg = cJSON_CreateObject();
        cJSON_AddStringToObject(msg, "type", std::string(proto::MSG_SESSION_FINISHED).c_str());
        cJSON_AddStringToObject(msg, "race_id", scenario_.race_id.c_str());
        cJSON_AddStringToObject(msg, "sender", std::string(proto::ACTOR_SERVER).c_str());
        cJSON_AddRawToObject(msg, "payload", "{}");
        net_.send_line(ctrl_fd_copy, serialize_and_free(msg));
    }

    {
        pthread_mutex_lock(&state_mux_);
        phase_ = SessionPhase::FINISHED;
        logger_.log(finish_tick_, std::string(proto::ACTOR_SERVER), "SESSION_END", "-", "OK", "-");
        pthread_mutex_unlock(&state_mux_);
    }

    if (ctrl_fd_copy >= 0) {
        net_.join_client_thread(ctrl_fd_copy);
    }
    net_.stop();
}

void ServerLogic::worker_loop(int worker_num) {
    while (true) {
        ActionTask task;
        {
            pthread_mutex_lock(&queue_mux_);
            while (!workers_shutdown_ && (!workers_can_pop_ || active_queue_.empty())) {
                pthread_cond_wait(&queue_cond_, &queue_mux_);
            }
            if (workers_shutdown_) {
                pthread_mutex_unlock(&queue_mux_);
                break;
            }
            task = std::move(active_queue_.front());
            active_queue_.pop_front();
            pthread_mutex_unlock(&queue_mux_);
        }

        execute_task(task);

        {
            pthread_mutex_lock(&queue_mux_);
            if (pending_tasks_ > 0) {
                --pending_tasks_;
                if (pending_tasks_ == 0) {
                    pthread_cond_broadcast(&tick_done_cond_);
                }
            }
            pthread_mutex_unlock(&queue_mux_);
        }
    }

    logger_.log(
        log_tick(), std::string(proto::ACTOR_SERVER), "THREAD_END",
        "W_" + std::to_string(worker_num), "OK", "-"
    );
}

void ServerLogic::execute_task(const ActionTask &task) {
    if (task.action == "OPEN" && unsafe_mode_) {
        pthread_mutex_lock(&state_mux_);
        RobotRuntime &robot = robots_[robot_idx_[task.robot_id]];
        execute_open(robot, task);
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    pthread_mutex_lock(&state_mux_);
    RobotRuntime &robot = robots_[robot_idx_[task.robot_id]];

    if (!robot.connected || robot.req_status == ReqStatus::CANCELLED) {
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (race_finished_) {
        robot.req_status = ReqStatus::COMPLETED;
        robot.active_req_id.clear();
        robot.active_resource.clear();

        if (task.action == "MOVE") {
            logger_.log(
                task.tick, robot.id, "MOVE", std::to_string(robot.position),
                std::string(proto::STATUS_CANCELLED), task.req_id
            );
            logger_.log(
                task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", "TRACK",
                std::string(proto::STATUS_CANCELLED), task.req_id
            );
        } else {
            logger_.log(
                task.tick, robot.id, "OPEN", task.resource, std::string(proto::STATUS_CANCELLED),
                task.req_id
            );
            logger_.log(
                task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", task.resource,
                std::string(proto::STATUS_CANCELLED), task.req_id
            );
        }

        cJSON *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "status", std::string(proto::STATUS_CANCELLED).c_str());
        cJSON_AddNumberToObject(payload, "position", robot.position);
        cJSON_AddNumberToObject(payload, "tick", task.tick);
        cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
        send_response(
            task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
        );
        pthread_mutex_unlock(&state_mux_);
        return;
    }

    if (task.action == "MOVE") {
        execute_move(robot, task);
    } else if (task.action == "OPEN") {
        execute_open(robot, task);
    }

    pthread_mutex_unlock(&state_mux_);
}

void ServerLogic::execute_move(RobotRuntime &robot, const ActionTask &task) {
    int p = robot.position;
    int step = (robot.boost_remaining > 0) ? 2 : 1;
    int q = std::min(p + step, scenario_.track_length);

    // Check bridge capacity for any bridge that (p, q] enters
    bool blocked = false;
    for (const auto &b : bridges_) {
        if (p < b.start && b.start <= q) {
            if (b.occupancy >= b.capacity) {
                blocked = true;
                break;
            }
        }
    }

    robot.req_status = ReqStatus::COMPLETED;
    robot.active_req_id.clear();
    robot.active_resource.clear();

    if (blocked) {
        logger_.log(
            task.tick, robot.id, "MOVE", std::to_string(p), std::string(proto::STATUS_BLOCKED),
            task.req_id
        );
        logger_.log(
            task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", "TRACK",
            std::string(proto::STATUS_BLOCKED), task.req_id
        );

        cJSON *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "status", std::string(proto::STATUS_BLOCKED).c_str());
        cJSON_AddNumberToObject(payload, "position", p);
        cJSON_AddNumberToObject(payload, "tick", task.tick);
        cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
        send_response(
            task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
        );
        return;
    }

    // Apply bridge transitions in track order
    for (auto &b : bridges_) {
        if (p < b.start && b.start <= q) {
            ++b.occupancy;
            b.inside_robots.insert(robot.id);
            logger_.log(task.tick, robot.id, "BRIDGE_ENTER", b.id, "OK", task.req_id);
        }
        if (p <= b.end && q > b.end && b.inside_robots.count(robot.id)) {
            b.inside_robots.erase(robot.id);
            if (b.occupancy > 0) {
                --b.occupancy;
            }
            logger_.log(task.tick, robot.id, "BRIDGE_EXIT", b.id, "OK", task.req_id);
        }
    }

    robot.position = q;
    if (robot.boost_remaining > 0) {
        --robot.boost_remaining;
    }

    logger_.log(
        task.tick, robot.id, "MOVE", std::to_string(q), std::string(proto::STATUS_SUCCESS),
        task.req_id
    );
    logger_.log(
        task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", "TRACK",
        std::string(proto::STATUS_SUCCESS), task.req_id
    );

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "status", std::string(proto::STATUS_SUCCESS).c_str());
    cJSON_AddNumberToObject(payload, "position", robot.position);
    cJSON_AddNumberToObject(payload, "tick", task.tick);
    cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
    send_response(
        task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
    );

    if (robot.position == scenario_.track_length && !race_finished_) {
        race_finished_ = true;
        winner_id_ = robot.id;
        finish_reason_ = std::string(proto::REASON_WINNER);
        finish_tick_ = task.tick;
        logger_.log(task.tick, robot.id, "FINISH", "TRACK", "SUCCESS", "-");
        logger_.log(
            task.tick, std::string(proto::ACTOR_SERVER), "RACE_END", robot.id,
            std::string(proto::REASON_WINNER), "-"
        );
    }
}

void ServerLogic::execute_open(RobotRuntime &robot, const ActionTask &task) {
    // Note: in unsafe_mode_, state_mux_ is held upon entry, and we must release it before waiting
    // on the experimental barrier!
    ChestRuntime &chest = chests_[chest_idx_[task.resource]];

    if (!unsafe_mode_) {
        robot.req_status = ReqStatus::COMPLETED;
        robot.active_req_id.clear();
        robot.active_resource.clear();

        bool success = (robot.position == chest.position && chest.owner.empty());
        if (success) {
            chest.owner = robot.id;
            chest.unsafe_claimed.store(true, std::memory_order_release);
            robot.boost_remaining = chest.boost_moves;
        }

        std::string status =
            success ? std::string(proto::STATUS_SUCCESS) : std::string(proto::STATUS_FAILED);
        logger_.log(task.tick, robot.id, "OPEN", chest.id, status, task.req_id);
        logger_.log(
            task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", chest.id, status, task.req_id
        );

        cJSON *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "status", status.c_str());
        cJSON_AddNumberToObject(payload, "position", robot.position);
        cJSON_AddNumberToObject(payload, "tick", task.tick);
        cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
        send_response(
            task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
        );
        return;
    }

    // UNSAFE MODE:
    if (!robot.connected || robot.req_status == ReqStatus::CANCELLED) {
        return;
    }
    if (race_finished_) {
        robot.req_status = ReqStatus::COMPLETED;
        robot.active_req_id.clear();
        robot.active_resource.clear();
        logger_.log(
            task.tick, robot.id, "OPEN", chest.id, std::string(proto::STATUS_CANCELLED), task.req_id
        );
        logger_.log(
            task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", chest.id,
            std::string(proto::STATUS_CANCELLED), task.req_id
        );
        cJSON *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "status", std::string(proto::STATUS_CANCELLED).c_str());
        cJSON_AddNumberToObject(payload, "position", robot.position);
        cJSON_AddNumberToObject(payload, "tick", task.tick);
        cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
        send_response(
            task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
        );
        return;
    }

    bool pos_ok = (robot.position == chest.position);
    // Separate atomic read of owner flag
    bool is_free = !chest.unsafe_claimed.load(std::memory_order_acquire);
    bool use_barrier =
        (pos_ok && is_free && chest.unsafe_barrier_armed && !chest.unsafe_barrier_used);
    pthread_barrier_t *barrier_ptr = use_barrier ? &chest.unsafe_barrier : nullptr;

    // Release state_mux_ BEFORE waiting on the experimental barrier!
    pthread_mutex_unlock(&state_mux_);

    if (barrier_ptr != nullptr) {
        pthread_barrier_wait(barrier_ptr);
    }

    if (pos_ok && is_free) {
        // Separate atomic write of owner flag (TOCTOU race!)
        chest.unsafe_claimed.store(true, std::memory_order_release);
    }

    // Re-acquire state_mux_ to update robot boost & log atomically
    pthread_mutex_lock(&state_mux_);
    if (use_barrier) {
        chest.unsafe_barrier_used = true;
        chest.unsafe_barrier_armed = false;
    }

    if (!robot.connected || robot.req_status == ReqStatus::CANCELLED) {
        return;
    }

    robot.req_status = ReqStatus::COMPLETED;
    robot.active_req_id.clear();
    robot.active_resource.clear();

    if (race_finished_) {
        logger_.log(
            task.tick, robot.id, "OPEN", chest.id, std::string(proto::STATUS_CANCELLED), task.req_id
        );
        logger_.log(
            task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", chest.id,
            std::string(proto::STATUS_CANCELLED), task.req_id
        );
        cJSON *payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "status", std::string(proto::STATUS_CANCELLED).c_str());
        cJSON_AddNumberToObject(payload, "position", robot.position);
        cJSON_AddNumberToObject(payload, "tick", task.tick);
        cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
        send_response(
            task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
        );
        return;
    }

    bool success = (pos_ok && is_free);
    if (success) {
        chest.owner = robot.id;
        robot.boost_remaining = chest.boost_moves;
    }

    std::string status =
        success ? std::string(proto::STATUS_SUCCESS) : std::string(proto::STATUS_FAILED);
    logger_.log(task.tick, robot.id, "OPEN", chest.id, status, task.req_id);
    logger_.log(
        task.tick, std::string(proto::ACTOR_SERVER), "RESPOND", chest.id, status, task.req_id
    );

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "status", status.c_str());
    cJSON_AddNumberToObject(payload, "position", robot.position);
    cJSON_AddNumberToObject(payload, "tick", task.tick);
    cJSON_AddNumberToObject(payload, "boost_remaining", robot.boost_remaining);
    send_response(
        task.fd, std::string(proto::MSG_STATE_UPDATE), task.req_id, serialize_and_free(payload)
    );
}

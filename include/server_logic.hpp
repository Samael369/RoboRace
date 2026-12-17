#pragma once

#include "logger.hpp"
#include "scenario.hpp"
#include "server_net.hpp"

#include <atomic>
#include <deque>
#include <pthread.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class SessionPhase { WAIT_SCENARIO, WAIT_ROBOTS, RUNNING, FINISHED, ABORTED };

enum class ReqStatus { NONE, PENDING, COMPLETED, CANCELLED };

struct ClientSession {
    int fd = -1;
    std::string actor_id;
    bool is_controller = false;
    bool registered = false;
    bool ready = false;
    bool done = false;
    bool thread_started = false;
    bool thread_ended = false;
};

struct RobotRuntime {
    std::string id;
    int fd = -1;
    int orig_fd = -1;
    bool connected = false;
    bool ready = false;
    bool done = false;
    int position = 0;
    int boost_remaining = 0;

    bool submitted_this_tick = false;
    std::string active_req_id;
    std::string active_resource;
    ReqStatus req_status = ReqStatus::NONE;

    bool has_buffered_msg = false;
    bool buffered_is_done = false;
    std::string buffered_req_id;
    std::string buffered_action;
    std::string buffered_resource;
};

struct ChestRuntime {
    std::string id;
    int position = 0;
    int boost_moves = 0;
    std::string owner;
    std::atomic<bool> unsafe_claimed{false};
    bool unsafe_barrier_armed = false;
    bool unsafe_barrier_used = false;
    pthread_barrier_t unsafe_barrier{};
    bool barrier_initialized = false;

    ChestRuntime() = default;
    ChestRuntime(const ChestRuntime &) = delete;
    ChestRuntime &operator=(const ChestRuntime &) = delete;
    ChestRuntime(ChestRuntime &&other) noexcept
        : id(std::move(other.id)), position(other.position), boost_moves(other.boost_moves),
          owner(std::move(other.owner)), unsafe_claimed(other.unsafe_claimed.load()),
          unsafe_barrier_armed(other.unsafe_barrier_armed),
          unsafe_barrier_used(other.unsafe_barrier_used),
          barrier_initialized(other.barrier_initialized) {
        other.barrier_initialized = false;
    }
};

struct BridgeRuntime {
    std::string id;
    int start = 0;
    int end = 0;
    int capacity = 1;
    int occupancy = 0;
    std::unordered_set<std::string> inside_robots;
};

struct ActionTask {
    std::string robot_id;
    int fd = -1;
    std::string req_id;
    std::string action;
    std::string resource;
    int tick = 0;
};

class ServerLogic {
  public:
    ServerLogic(ServerNet &net, Logger &logger, bool unsafe_mode = false);
    ~ServerLogic();

    void on_line(int client_fd, const std::string &line);
    void on_disconnect(int client_fd);
    void on_handler_exit(int client_fd);

  private:
    ServerNet &net_;
    Logger &logger_;
    bool unsafe_mode_ = false;

    pthread_mutex_t state_mux_;
    pthread_cond_t collect_cond_;

    pthread_mutex_t queue_mux_;
    pthread_cond_t queue_cond_;
    pthread_cond_t tick_done_cond_;

    SessionPhase phase_ = SessionPhase::WAIT_SCENARIO;
    Scenario scenario_;
    std::unordered_map<int, ClientSession> sessions_;
    std::unordered_set<std::string> registered_robots_;
    std::unordered_set<std::string> used_req_ids_;

    int controller_fd_ = -1;
    std::vector<RobotRuntime> robots_;
    std::unordered_map<std::string, std::size_t> robot_idx_;
    std::vector<ChestRuntime> chests_;
    std::unordered_map<std::string, std::size_t> chest_idx_;
    std::vector<BridgeRuntime> bridges_;

    bool started_ = false;
    bool collecting_ = false;
    int current_tick_ = -1;
    bool race_finished_ = false;
    bool abort_requested_ = false;
    std::string winner_id_;
    std::string finish_reason_;
    int finish_tick_ = 0;

    std::deque<ActionTask> active_queue_;
    bool workers_can_pop_ = false;
    int pending_tasks_ = 0;
    bool workers_shutdown_ = false;
    bool workers_spawned_ = false;

    std::vector<std::thread> worker_threads_;
    std::thread tick_thread_;

    int log_tick() const {
        return started_ ? current_tick_ : -1;
    }

    void send_response(
        int fd, const std::string &type, const std::string &req_id, const std::string &payload_json
    );
    void
    send_error(int fd, const std::string &req_id, const std::string &code, const std::string &msg);
    void broadcast_locked(const std::string &type, const std::string &payload_json);

    void handle_scenario_upload(
        int fd, const std::string &sender, const std::string &req_id, const std::string &payload_str
    );
    void handle_register_robot(int fd, const std::string &sender, const std::string &req_id);
    void handle_ready(int fd, const std::string &sender, const std::string &req_id);
    void handle_action_request(
        int fd,
        const std::string &sender,
        const std::string &req_id,
        const std::string &action,
        const std::string &resource
    );
    void handle_client_done(int fd, const std::string &sender, const std::string &req_id);

    void spawn_workers_locked();
    void stop_and_join_workers();
    void tick_loop();
    void worker_loop(int worker_num);
    void execute_task(const ActionTask &task);
    void execute_move(RobotRuntime &robot, const ActionTask &task);
    void execute_open(RobotRuntime &robot, const ActionTask &task);
    void
    release_robot_bridges_locked(const std::string &robot_id, const std::string &reason_result);
    void abort_before_start_locked();
};

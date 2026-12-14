#pragma once

#include "protocol.h"
#include "tally_bridge.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ideaboard {

enum class Phase {
    IDLE,
    IDEAS,
    VOTING,
    CLOSED
};

struct Idea {
    std::string id;
    std::string text;
    std::string author;
};

struct Vote {
    std::string client_id;
    std::string idea_id;
};

struct ClientSession {
    SOCKET sock = INVALID_SOCKET;
    std::string client_id;
    bool authenticated = false;
    std::mutex write_mutex;
    std::string recv_buf;
};

class BoardServer {
public:
    explicit BoardServer(uint16_t port);
    ~BoardServer();

    bool start();
    void run();
    void stop();

private:
    void client_worker(std::shared_ptr<ClientSession> session);
    void remove_client(const std::shared_ptr<ClientSession>& session);
    void broadcast_event(const std::string& evt_frame);

    void phase_watcher_loop();
    void check_and_advance_phase();
    void run_tally_calculation(std::vector<Idea> ideas_snapshot, std::vector<Vote> votes_snapshot);

    std::string process_request(const std::shared_ptr<ClientSession>& session, const std::string& line);
    std::string handle_probe(const std::string& req_id, const std::string& client_id, const std::string& token);

    uint16_t port_;
    SOCKET listen_sock_ = INVALID_SOCKET;
    std::atomic<bool> running_{false};

    TallyBridge tally_bridge_;
    std::thread watcher_thread_;

    std::mutex state_mutex_;
    Phase phase_ = Phase::IDLE;
    std::chrono::steady_clock::time_point phase_deadline_;
    int ideas_duration_ms_ = 0;
    int vote_duration_ms_ = 0;

    std::vector<Idea> ideas_;
    std::vector<Vote> votes_;
    std::map<std::string, int> client_vote_counts_;
    std::set<std::pair<std::string, std::string>> client_voted_pairs_;

    bool tally_ready_ = false;
    bool tally_failed_ = false;
    std::string cached_top3_;
    std::string cached_full_ranking_;
    std::condition_variable tally_cv_;

    std::vector<std::shared_ptr<ClientSession>> clients_;
};

} // namespace ideaboard

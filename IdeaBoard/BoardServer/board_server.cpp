#include "board_server.h"
#include "logger.h"
#include <algorithm>
#include <iostream>

namespace ideaboard {

    BoardServer::BoardServer(uint16_t port) : port_(port) {}

    BoardServer::~BoardServer() {
        stop();
    }

    bool BoardServer::start() {
        if (!tally_bridge_.start()) {
            std::cerr << "[BoardServer] Failed to start TallyService.exe\n";
            return false;
        }

        listen_sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) {
            std::cerr << "[BoardServer] socket() failed: " << WSAGetLastError() << "\n";
            return false;
        }

        BOOL opt = TRUE;
        setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (::bind(listen_sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            std::cerr << "[BoardServer] bind() failed on port " << port_ << ": " << WSAGetLastError() << "\n";
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
            return false;
        }

        if (::listen(listen_sock_, SOMAXCONN) == SOCKET_ERROR) {
            std::cerr << "[BoardServer] listen() failed: " << WSAGetLastError() << "\n";
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
            return false;
        }

        running_ = true;
        watcher_thread_ = std::thread(&BoardServer::phase_watcher_loop, this);

        std::cout << "===========================================\n";
        std::cout << " BoardServer PID   : " << GetCurrentProcessId() << "\n";
        std::cout << " TallyService PID  : " << tally_bridge_.child_pid() << "\n";
        std::cout << " Listening on      : 127.0.0.1:" << port_ << "\n";
        std::cout << "===========================================\n";

        CsvLogger::instance().log("SERVER", std::to_string(GetCurrentProcessId()), "START", "PORT_" + std::to_string(port_));
        return true;
    }

    void BoardServer::run() {
        while (running_) {
            SOCKET client_sock = ::accept(listen_sock_, NULL, NULL);
            if (client_sock == INVALID_SOCKET) {
                if (!running_) {
                    break;
                }
                continue;
            }

            auto session = std::make_shared<ClientSession>();
            session->sock = client_sock;

            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                clients_.push_back(session);
            }

            std::thread(&BoardServer::client_worker, this, session).detach();
        }
    }

    void BoardServer::stop() {
        bool expected = true;
        if (!running_.compare_exchange_strong(expected, false)) {
            return;
        }

        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }

        if (watcher_thread_.joinable()) {
            watcher_thread_.join();
        }

        std::vector<std::shared_ptr<ClientSession>> clients_copy;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            clients_copy = clients_;
            clients_.clear();
        }

        for (auto& c : clients_copy) {
            std::lock_guard<std::mutex> wlock(c->write_mutex);
            if (c->sock != INVALID_SOCKET) {
                shutdown(c->sock, SD_BOTH);
                closesocket(c->sock);
                c->sock = INVALID_SOCKET;
            }
        }

        tally_bridge_.stop();
        CsvLogger::instance().log("SERVER", std::to_string(GetCurrentProcessId()), "STOP", "OK");
    }

    void BoardServer::remove_client(const std::shared_ptr<ClientSession>& session) {
        std::string disconnected_id;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            disconnected_id = session->authenticated ? session->client_id : "UNAUTH";
            clients_.erase(
                std::remove(clients_.begin(), clients_.end(), session),
                clients_.end()
            );
        }

        {
            std::lock_guard<std::mutex> wlock(session->write_mutex);
            if (session->sock != INVALID_SOCKET) {
                shutdown(session->sock, SD_BOTH);
                closesocket(session->sock);
                session->sock = INVALID_SOCKET;
            }
        }

        CsvLogger::instance().log(disconnected_id, "-", "DISCONNECT", "CLOSED");
        std::cout << "[Server] Client disconnected: " << disconnected_id << "\n";
    }

    void BoardServer::broadcast_event(const std::string& evt_frame) {
        std::vector<std::shared_ptr<ClientSession>> targets;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (const auto& c : clients_) {
                if (c->authenticated) {
                    targets.push_back(c);
                }
            }
        }

        for (auto& c : targets) {
            std::lock_guard<std::mutex> wlock(c->write_mutex);
            if (c->sock != INVALID_SOCKET) {
                send_all(c->sock, evt_frame);
            }
        }
    }

    void BoardServer::phase_watcher_loop() {
        while (running_) {
            check_and_advance_phase();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    void BoardServer::check_and_advance_phase() {
        bool moved_to_voting = false;
        bool moved_to_closed = false;
        std::vector<Idea> ideas_snapshot;
        std::vector<Vote> votes_snapshot;

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto now = std::chrono::steady_clock::now();

            if (phase_ == Phase::IDEAS && now >= phase_deadline_) {
                phase_ = Phase::VOTING;
                phase_deadline_ = now + std::chrono::milliseconds(vote_duration_ms_);
                moved_to_voting = true;
            }
            else if (phase_ == Phase::VOTING && now >= phase_deadline_) {
                phase_ = Phase::CLOSED;
                moved_to_closed = true;
                ideas_snapshot = ideas_;
                votes_snapshot = votes_;
            }
        }

        if (moved_to_voting) {
            CsvLogger::instance().log("SYSTEM", "PHASE", "TRANSITION", "VOTING");
            std::cout << "[Phase] IDEAS -> VOTING\n";
            broadcast_event(make_evt("PHASE", { "VOTING" }));
        }

        if (moved_to_closed) {
            CsvLogger::instance().log("SYSTEM", "PHASE", "TRANSITION", "CLOSED");
            std::cout << "[Phase] VOTING -> CLOSED\n";
            broadcast_event(make_evt("PHASE", { "CLOSED" }));
            run_tally_calculation(std::move(ideas_snapshot), std::move(votes_snapshot));
        }
    }

    void BoardServer::run_tally_calculation(std::vector<Idea> ideas_snapshot, std::vector<Vote> votes_snapshot) {
        std::string ideas_str;
        for (size_t i = 0; i < ideas_snapshot.size(); ++i) {
            if (i > 0) ideas_str += ",";
            std::string safe_text = ideas_snapshot[i].text;
            std::replace(safe_text.begin(), safe_text.end(), ',', ' ');
            std::replace(safe_text.begin(), safe_text.end(), '=', ' ');
            ideas_str += ideas_snapshot[i].id + "=" + safe_text;
        }
        if (ideas_str.empty()) {
            ideas_str = "NONE";
        }

        std::string votes_str;
        for (size_t i = 0; i < votes_snapshot.size(); ++i) {
            if (i > 0) votes_str += ",";
            votes_str += votes_snapshot[i].client_id + ":" + votes_snapshot[i].idea_id;
        }
        if (votes_str.empty()) {
            votes_str = "NONE";
        }

        std::string cmd = "TALLY;" + std::to_string(ideas_snapshot.size()) + ";" +
            std::to_string(votes_snapshot.size()) + ";" + ideas_str + ";" + votes_str;

        std::string reply;
        bool ok = tally_bridge_.send_command(cmd, reply, HELPER_TIMEOUT_MS);

        bool success = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (ok) {
                auto parts = split_str(reply, ';');
                if (parts.size() >= 3 && parts[0] == "RANKED") {
                    cached_top3_ = parts[1];
                    cached_full_ranking_ = parts[2];
                    tally_ready_ = true;
                    tally_failed_ = false;
                    success = true;
                }
                else {
                    tally_failed_ = true;
                }
            }
            else {
                tally_failed_ = true;
            }
        }
        tally_cv_.notify_all();

        if (success) {
            CsvLogger::instance().log("SYSTEM", "RESULT_READY", "TALLY", cached_top3_);
            std::cout << "[Tally] Ranking ready: " << cached_full_ranking_ << "\n";
            broadcast_event(make_evt("RESULT_READY"));
        }
        else {
            CsvLogger::instance().log("SYSTEM", "TALLY", "ERROR", "HELPER_ERROR");
            std::cerr << "[Tally] Failed to obtain ranking from TallyService\n";
        }
    }

    void BoardServer::client_worker(std::shared_ptr<ClientSession> session) {
        while (running_) {
            std::string line;
            RecvStatus status = recv_line(session->sock, session->recv_buf, line, MAX_REQ_LEN);

            if (status == RecvStatus::CLOSED || status == RecvStatus::ERR) {
                break;
            }
            if (status == RecvStatus::TOO_LONG) {
                std::string err = make_res_err("0", "BAD_REQUEST");
                std::lock_guard<std::mutex> wlock(session->write_mutex);
                send_all(session->sock, err);
                continue;
            }

            check_and_advance_phase();

            bool is_quit = false;
            std::string response = process_request(session, line);

            auto parts = split_str(line, ';');
            if (parts.size() >= 4 && parts[3] == "QUIT" && response.find(";OK;") != std::string::npos) {
                is_quit = true;
            }

            {
                std::lock_guard<std::mutex> wlock(session->write_mutex);
                if (!send_all(session->sock, response)) {
                    break;
                }
            }

            if (is_quit) {
                break;
            }
        }

        remove_client(session);
    }

    std::string BoardServer::handle_probe(const std::string& req_id, const std::string& client_id, const std::string& token) {
        if (!is_valid_token_id(token, 64)) {
            CsvLogger::instance().log(client_id, req_id, "PROBE", "ERR_BAD_REQUEST");
            return make_res_err(req_id, "BAD_REQUEST");
        }

        std::string reply;
        bool ok = tally_bridge_.send_command("PING;" + token, reply, HELPER_TIMEOUT_MS);
        if (!ok || reply != ("ACK;" + token)) {
            CsvLogger::instance().log(client_id, req_id, "PROBE", "ERR_HELPER_ERROR");
            return make_res_err(req_id, "HELPER_ERROR");
        }

        CsvLogger::instance().log(client_id, req_id, "PROBE", "OK");
        return make_res_ok(req_id, { token });
    }

    std::string BoardServer::process_request(const std::shared_ptr<ClientSession>& session, const std::string& line) {
        auto parts = split_str(line, ';');
        if (parts.size() < 4 || parts[0] != "REQ") {
            CsvLogger::instance().log("UNKNOWN", "0", "PARSE", "ERR_BAD_REQUEST");
            return make_res_err("0", "BAD_REQUEST");
        }

        const std::string& req_id = parts[1];
        const std::string& client_id = parts[2];
        const std::string& op = parts[3];

        int parsed_req_id = 0;
        if (!parse_positive_int(req_id, parsed_req_id)) {
            CsvLogger::instance().log(client_id, req_id, op, "ERR_BAD_REQUEST");
            return make_res_err("0", "BAD_REQUEST");
        }

        if (!is_valid_token_id(client_id, MAX_CLIENT_ID_LEN)) {
            CsvLogger::instance().log(client_id, req_id, op, "ERR_BAD_REQUEST");
            return make_res_err(req_id, "BAD_REQUEST");
        }

        if (op == "HELLO") {
            if (parts.size() != 4) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (session->authenticated) {
                CsvLogger::instance().log(client_id, req_id, "HELLO", "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }
            for (const auto& c : clients_) {
                if (c.get() != session.get() && c->authenticated && c->client_id == client_id) {
                    CsvLogger::instance().log(client_id, req_id, "HELLO", "ERR_DUPLICATE");
                    return make_res_err(req_id, "DUPLICATE");
                }
            }
            session->client_id = client_id;
            session->authenticated = true;
            CsvLogger::instance().log(client_id, req_id, "HELLO", "OK");
            std::cout << "[Server] Client registered: " << client_id << "\n";
            return make_res_ok(req_id, { "WELCOME" });
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (!session->authenticated) {
                CsvLogger::instance().log(client_id, req_id, op, "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }
            if (session->client_id != client_id) {
                CsvLogger::instance().log(client_id, req_id, op, "ERR_BAD_REQUEST");
                return make_res_err(req_id, "BAD_REQUEST");
            }
        }

        if (op == "PROBE") {
            if (parts.size() != 5) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            return handle_probe(req_id, client_id, parts[4]);
        }

        if (op == "QUIT") {
            if (parts.size() != 4) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            CsvLogger::instance().log(client_id, req_id, "QUIT", "OK");
            return make_res_ok(req_id, { "BYE" });
        }

        if (op == "START") {
            if (parts.size() != 6) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            int ideas_ms = 0;
            int vote_ms = 0;
            if (!parse_positive_int(parts[4], ideas_ms) || !parse_positive_int(parts[5], vote_ms) ||
                ideas_ms < MIN_PHASE_MS || ideas_ms > MAX_PHASE_MS ||
                vote_ms < MIN_PHASE_MS || vote_ms > MAX_PHASE_MS) {
                CsvLogger::instance().log(client_id, req_id, "START", "ERR_BAD_REQUEST");
                return make_res_err(req_id, "BAD_REQUEST");
            }

            if (client_id != "A") {
                CsvLogger::instance().log(client_id, req_id, "START", "ERR_CONFLICT");
                return make_res_err(req_id, "CONFLICT");
            }

            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                if (phase_ != Phase::IDLE) {
                    CsvLogger::instance().log(client_id, req_id, "START", "ERR_BAD_STATE");
                    return make_res_err(req_id, "BAD_STATE");
                }
                ideas_duration_ms_ = ideas_ms;
                vote_duration_ms_ = vote_ms;
                phase_ = Phase::IDEAS;
                phase_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ideas_ms);
            }

            CsvLogger::instance().log(client_id, req_id, "START", "OK");
            std::cout << "[Phase] IDLE -> IDEAS (" << ideas_ms << " ms / " << vote_ms << " ms)\n";
            broadcast_event(make_evt("PHASE", { "IDEAS" }));
            return make_res_ok(req_id, { "IDEAS" });
        }

        if (op == "ADD") {
            if (parts.size() != 6) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            const std::string& idea_id = parts[4];
            const std::string& text = parts[5];

            if (!is_valid_token_id(idea_id, MAX_IDEA_ID_LEN) ||
                text.empty() || text.size() > MAX_IDEA_TEXT_LEN || has_forbidden_chars(text)) {
                CsvLogger::instance().log(client_id, req_id, "ADD", "ERR_BAD_REQUEST");
                return make_res_err(req_id, "BAD_REQUEST");
            }

            std::lock_guard<std::mutex> lock(state_mutex_);
            if (phase_ != Phase::IDEAS) {
                CsvLogger::instance().log(client_id, req_id, "ADD", "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }
            if (ideas_.size() >= MAX_IDEAS) {
                CsvLogger::instance().log(client_id, req_id, "ADD", "ERR_BUSY");
                return make_res_err(req_id, "BUSY");
            }
            for (const auto& idea : ideas_) {
                if (idea.id == idea_id) {
                    CsvLogger::instance().log(client_id, req_id, "ADD", "ERR_DUPLICATE");
                    return make_res_err(req_id, "DUPLICATE");
                }
            }

            ideas_.push_back({ idea_id, text, client_id });
            CsvLogger::instance().log(client_id, req_id, "ADD_" + idea_id, "OK");
            return make_res_ok(req_id, { idea_id });
        }

        if (op == "VOTE") {
            if (parts.size() != 5) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            const std::string& idea_id = parts[4];
            if (!is_valid_token_id(idea_id, MAX_IDEA_ID_LEN)) {
                return make_res_err(req_id, "BAD_REQUEST");
            }

            std::lock_guard<std::mutex> lock(state_mutex_);
            if (phase_ != Phase::VOTING) {
                CsvLogger::instance().log(client_id, req_id, "VOTE", "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }

            bool found = false;
            for (const auto& idea : ideas_) {
                if (idea.id == idea_id) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                CsvLogger::instance().log(client_id, req_id, "VOTE_" + idea_id, "ERR_NOT_FOUND");
                return make_res_err(req_id, "NOT_FOUND");
            }

            if (client_voted_pairs_.count({ client_id, idea_id }) > 0) {
                CsvLogger::instance().log(client_id, req_id, "VOTE_" + idea_id, "ERR_DUPLICATE");
                return make_res_err(req_id, "DUPLICATE");
            }

            if (client_vote_counts_[client_id] >= MAX_VOTES_PER_CLIENT) {
                CsvLogger::instance().log(client_id, req_id, "VOTE_" + idea_id, "ERR_CONFLICT");
                return make_res_err(req_id, "CONFLICT");
            }

            client_voted_pairs_.insert({ client_id, idea_id });
            client_vote_counts_[client_id]++;
            votes_.push_back({ client_id, idea_id });
            CsvLogger::instance().log(client_id, req_id, "VOTE_" + idea_id, "OK");
            return make_res_ok(req_id, { idea_id });
        }

        if (op == "LIST") {
            if (parts.size() != 4) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (phase_ == Phase::IDLE) {
                CsvLogger::instance().log(client_id, req_id, "LIST", "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }

            std::string list_str;
            for (size_t i = 0; i < ideas_.size(); ++i) {
                if (i > 0) list_str += ",";
                std::string safe_text = ideas_[i].text;
                std::replace(safe_text.begin(), safe_text.end(), ',', ' ');
                list_str += ideas_[i].id + ":" + safe_text;
            }
            if (list_str.empty()) {
                list_str = "EMPTY";
            }
            CsvLogger::instance().log(client_id, req_id, "LIST", "OK");
            return make_res_ok(req_id, { list_str });
        }

        if (op == "RESULTS") {
            if (parts.size() != 4) {
                return make_res_err(req_id, "BAD_REQUEST");
            }
            std::unique_lock<std::mutex> lock(state_mutex_);
            if (phase_ != Phase::CLOSED) {
                CsvLogger::instance().log(client_id, req_id, "RESULTS", "ERR_BAD_STATE");
                return make_res_err(req_id, "BAD_STATE");
            }

            tally_cv_.wait_for(lock, std::chrono::milliseconds(HELPER_TIMEOUT_MS), [this]() {
                return tally_ready_ || tally_failed_;
                });

            if (tally_failed_ || !tally_ready_) {
                CsvLogger::instance().log(client_id, req_id, "RESULTS", "ERR_HELPER_ERROR");
                return make_res_err(req_id, "HELPER_ERROR");
            }

            CsvLogger::instance().log(client_id, req_id, "RESULTS", "OK");
            return make_res_ok(req_id, { cached_top3_, cached_full_ranking_ });
        }

        CsvLogger::instance().log(client_id, req_id, op, "ERR_UNKNOWN_OP");
        return make_res_err(req_id, "UNKNOWN_OP");
    }

} // namespace ideaboard
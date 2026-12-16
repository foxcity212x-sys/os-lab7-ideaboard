#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include "../common/protocol.h"
#include "../common/logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Psapi.lib")

namespace {

    struct Options {
        std::string mode = "load"; // "load" (T7), "scenario" (T2), "t1", "t3", "t4", "t5", "t6"
        std::string host = "127.0.0.1";
        int port = 50707;
        int clients = 10;
        int requests = 50;
        DWORD server_pid = 0;
        int phase_ms = 5000;
    };

    struct CpuTimesMs {
        double kernel_ms = 0.0;
        double user_ms = 0.0;
        double total_ms() const { return kernel_ms + user_ms; }
    };

    struct MemoryStatsKb {
        double working_set_kb = 0.0;
        double peak_working_set_kb = 0.0;
    };

    double filetime_to_ms(const FILETIME& ft) {
        ULARGE_INTEGER uli;
        uli.LowPart = ft.dwLowDateTime;
        uli.HighPart = ft.dwHighDateTime;
        return static_cast<double>(uli.QuadPart) / 10000.0;
    }

    bool query_process_cpu_ms(HANDLE hProc, CpuTimesMs& out) {
        if (!hProc || hProc == INVALID_HANDLE_VALUE) return false;
        FILETIME creation{}, exit_t{}, kernel{}, user{};
        if (!GetProcessTimes(hProc, &creation, &exit_t, &kernel, &user)) return false;
        out.kernel_ms = filetime_to_ms(kernel);
        out.user_ms = filetime_to_ms(user);
        return true;
    }

    bool query_process_memory_kb(HANDLE hProc, MemoryStatsKb& out) {
        if (!hProc || hProc == INVALID_HANDLE_VALUE) return false;
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (!GetProcessMemoryInfo(hProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            return false;
        }
        out.working_set_kb = static_cast<double>(pmc.WorkingSetSize) / 1024.0;
        out.peak_working_set_kb = static_cast<double>(pmc.PeakWorkingSetSize) / 1024.0;
        return true;
    }

    class ClientSession {
    public:
        explicit ClientSession(std::string id) : client_id_(std::move(id)) {}
        ~ClientSession() { close(); }

        ClientSession(const ClientSession&) = delete;
        ClientSession& operator=(const ClientSession&) = delete;

        const std::string& id() const { return client_id_; }

        bool connect_and_hello(const std::string& host, int port, std::string* hello_reply = nullptr) {
            close();
            sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock_ == INVALID_SOCKET) return false;

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(port));
            if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
                close();
                return false;
            }

            DWORD rcv_timeout_ms = 10000;
            ::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&rcv_timeout_ms), sizeof(rcv_timeout_ms));

            if (::connect(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
                close();
                return false;
            }

            std::string res;
            if (!request("HELLO", {}, res)) {
                close();
                return false;
            }
            if (hello_reply) *hello_reply = res;
            return res.find(";OK;WELCOME") != std::string::npos;
        }

        bool send_raw(const std::string& line) {
            if (sock_ == INVALID_SOCKET) return false;
            std::string framed = line;
            if (framed.empty() || framed.back() != '\n') framed.push_back('\n');
            if (framed.size() > ideaboard::MAX_REQ_LEN) return false;
            return ideaboard::send_all(sock_, framed);
        }

        // Надсилає REQ;<seq>;<client_id>;<op>[;<args>...] та чекає RES;<seq>;...
        // Всі вхідні EVT;... зберігає в чергу received_events_
        bool request(const std::string& op, const std::vector<std::string>& args, std::string& out_res) {
            if (sock_ == INVALID_SOCKET) return false;
            int seq = ++seq_;
            std::string req = "REQ;" + std::to_string(seq) + ";" + client_id_ + ";" + op;
            for (const auto& a : args) {
                req += ";" + a;
            }
            if (!send_raw(req)) return false;

            std::string expected_prefix = "RES;" + std::to_string(seq) + ";";
            while (true) {
                std::string line;
                ideaboard::RecvStatus st =
                    ideaboard::recv_line(sock_, recv_buf_, line, ideaboard::MAX_MSG_LEN);
                if (st != ideaboard::RecvStatus::OK) return false;

                if (line.rfind("EVT;", 0) == 0) {
                    received_events_.push_back(line);
                    continue;
                }
                if (line.rfind(expected_prefix, 0) == 0) {
                    out_res = std::move(line);
                    return true;
                }
                // Інший RES (наприклад, на сирий запит)
                out_res = std::move(line);
                return true;
            }
        }

        // Очікує конкретну подію EVT (наприклад "EVT;PHASE;VOTING" або "EVT;RESULT_READY")
        bool wait_for_event(const std::string& target_evt, int max_wait_ms) {
            for (size_t i = 0; i < received_events_.size(); ++i) {
                if (received_events_[i] == target_evt) {
                    received_events_.erase(received_events_.begin() + static_cast<ptrdiff_t>(i));
                    return true;
                }
            }
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
            while (std::chrono::steady_clock::now() < deadline) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now())
                    .count();
                DWORD to = static_cast<DWORD>(std::max<long long>(50, std::min<long long>(rem, 1000)));
                ::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));

                std::string line;
                ideaboard::RecvStatus st =
                    ideaboard::recv_line(sock_, recv_buf_, line, ideaboard::MAX_MSG_LEN);
                if (st == ideaboard::RecvStatus::OK) {
                    if (line == target_evt) {
                        DWORD norm = 10000;
                        ::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&norm), sizeof(norm));
                        return true;
                    }
                    if (line.rfind("EVT;", 0) == 0) {
                        received_events_.push_back(line);
                    }
                }
                else if (st == ideaboard::RecvStatus::CLOSED) {
                    break;
                }
            }
            DWORD norm = 10000;
            ::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&norm), sizeof(norm));
            return false;
        }

        void quit_and_close() {
            if (sock_ != INVALID_SOCKET) {
                std::string res;
                request("QUIT", {}, res);
                close();
            }
        }

        void close() {
            if (sock_ != INVALID_SOCKET) {
                ::shutdown(sock_, SD_BOTH);
                ::closesocket(sock_);
                sock_ = INVALID_SOCKET;
            }
            recv_buf_.clear();
            received_events_.clear();
        }

    private:
        std::string client_id_;
        SOCKET sock_ = INVALID_SOCKET;
        std::string recv_buf_;
        std::vector<std::string> received_events_;
        int seq_ = 0;
    };

    bool parse_args(int argc, char* argv[], Options& opts) {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            auto need_val = [&](const std::string& name, std::string& dst) -> bool {
                if (i + 1 >= argc) {
                    std::cerr << "Missing value for " << name << "\n";
                    return false;
                }
                dst = argv[++i];
                return true;
                };
            std::string val;
            if (arg == "--mode") {
                if (!need_val(arg, opts.mode)) return false;
            }
            else if (arg == "--host") {
                if (!need_val(arg, opts.host)) return false;
            }
            else if (arg == "--port") {
                if (!need_val(arg, val) || !ideaboard::parse_positive_int(val, opts.port)) return false;
            }
            else if (arg == "--clients") {
                if (!need_val(arg, val) || !ideaboard::parse_positive_int(val, opts.clients)) return false;
            }
            else if (arg == "--requests") {
                if (!need_val(arg, val) || !ideaboard::parse_positive_int(val, opts.requests)) return false;
            }
            else if (arg == "--phase-ms") {
                if (!need_val(arg, val) || !ideaboard::parse_positive_int(val, opts.phase_ms)) return false;
            }
            else if (arg == "--server-pid") {
                if (!need_val(arg, val)) return false;
                try {
                    opts.server_pid = static_cast<DWORD>(std::stoul(val));
                }
                catch (...) {
                    return false;
                }
            }
            else {
                std::cerr << "Unknown argument: " << arg << "\n";
                return false;
            }
        }
        return true;
    }

    // Тест T1: A, B, C підключені одночасно, PROBE від кожного проходить через сервер і помічника
    int run_t1(const Options& opts) {
        ClientSession cA("A"), cB("B"), cC("C");
        if (!cA.connect_and_hello(opts.host, opts.port) ||
            !cB.connect_and_hello(opts.host, opts.port) ||
            !cC.connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: connect/HELLO for A, B, C\n";
            return 1;
        }

        std::string rA, rB, rC;
        bool ok = cA.request("PROBE", { "tokA" }, rA) && (rA.find(";OK;tokA") != std::string::npos) &&
            cB.request("PROBE", { "tokB" }, rB) && (rB.find(";OK;tokB") != std::string::npos) &&
            cC.request("PROBE", { "tokC" }, rC) && (rC.find(";OK;tokC") != std::string::npos);

        cA.quit_and_close();
        cB.quit_and_close();
        cC.quit_and_close();

        std::cout << (ok ? "PASS" : "FAIL") << ": A='" << rA << "', B='" << rB << "', C='" << rC << "'\n";
        return ok ? 0 : 1;
    }

    // Тест T2: Точний контрольний сценарій Варіанту 4 (IdeaBoard) з очікуванням EVT подій
    int run_t2_scenario(const Options& opts) {
        ClientSession cA("A"), cB("B"), cC("C");
        if (!cA.connect_and_hello(opts.host, opts.port) ||
            !cB.connect_and_hello(opts.host, opts.port) ||
            !cC.connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: connect/HELLO for A, B, C\n";
            return 1;
        }

        std::string res;
        std::string pms = std::to_string(opts.phase_ms);

        // 1. A починає сеанс; під час IDEAS: A -> I1, B -> I2 та I3, C -> I4
        if (!cA.request("START", { pms, pms }, res) || res.find(";OK;IDEAS") == std::string::npos) {
            std::cout << "FAIL: START -> " << res << "\n";
            return 1;
        }
        if (!cA.request("ADD", { "I1", "Dark Theme" }, res) || res.find(";OK;I1") == std::string::npos ||
            !cB.request("ADD", { "I2", "Fast Search" }, res) || res.find(";OK;I2") == std::string::npos ||
            !cB.request("ADD", { "I3", "AI Code Review" }, res) || res.find(";OK;I3") == std::string::npos ||
            !cC.request("ADD", { "I4", "Auto Deploy" }, res) || res.find(";OK;I4") == std::string::npos) {
            std::cout << "FAIL: ADD ideas -> " << res << "\n";
            return 1;
        }

        // 2. Дочекатися EVT;PHASE;VOTING (не довільний sleep, а подія від сервера)
        if (!cA.wait_for_event("EVT;PHASE;VOTING", opts.phase_ms + 3000) ||
            !cB.wait_for_event("EVT;PHASE;VOTING", 2000) ||
            !cC.wait_for_event("EVT;PHASE;VOTING", 2000)) {
            std::cout << "FAIL: did not receive EVT;PHASE;VOTING\n";
            return 1;
        }

        // A голосує за I1, I3; B -> I2, I3, I4; C -> I3, I4; повторний голос C за I3 -> ERR;DUPLICATE
        if (!cA.request("VOTE", { "I1" }, res) || res.find(";OK;I1") == std::string::npos ||
            !cA.request("VOTE", { "I3" }, res) || res.find(";OK;I3") == std::string::npos ||
            !cB.request("VOTE", { "I2" }, res) || res.find(";OK;I2") == std::string::npos ||
            !cB.request("VOTE", { "I3" }, res) || res.find(";OK;I3") == std::string::npos ||
            !cB.request("VOTE", { "I4" }, res) || res.find(";OK;I4") == std::string::npos ||
            !cC.request("VOTE", { "I3" }, res) || res.find(";OK;I3") == std::string::npos ||
            !cC.request("VOTE", { "I4" }, res) || res.find(";OK;I4") == std::string::npos) {
            std::cout << "FAIL: valid VOTE -> " << res << "\n";
            return 1;
        }

        std::string dup_res;
        if (!cC.request("VOTE", { "I3" }, dup_res) || dup_res.find(";ERR;DUPLICATE") == std::string::npos) {
            std::cout << "FAIL: duplicate VOTE expected ERR;DUPLICATE, got '" << dup_res << "'\n";
            return 1;
        }

        // 3. Після EVT;PHASE;CLOSED і EVT;RESULT_READY -> перевірити RESULTS та пізній голос
        if (!cA.wait_for_event("EVT;PHASE;CLOSED", opts.phase_ms + 3000) ||
            !cA.wait_for_event("EVT;RESULT_READY", 5000)) {
            std::cout << "FAIL: did not receive CLOSED / RESULT_READY\n";
            return 1;
        }

        std::string results_res;
        if (!cA.request("RESULTS", {}, results_res) ||
            results_res.find(";OK;I3,I4,I1;I3=3,I4=2,I1=1,I2=1") == std::string::npos) {
            std::cout << "FAIL: RESULTS unexpected -> '" << results_res << "'\n";
            return 1;
        }

        std::string late_res;
        if (!cB.request("VOTE", { "I1" }, late_res) || late_res.find(";ERR;BAD_STATE") == std::string::npos) {
            std::cout << "FAIL: late VOTE expected ERR;BAD_STATE, got '" << late_res << "'\n";
            return 1;
        }

        cA.quit_and_close();
        cB.quit_and_close();
        cC.quit_and_close();

        std::ifstream f("ranking.csv");
        bool has_ranking = f.good();
        std::cout << (has_ranking ? "PASS" : "FAIL")
            << ": RESULTS='" << results_res << "', DupVote='" << dup_res
            << "', LateVote='" << late_res << "', ranking.csv=" << (has_ranking ? "OK" : "MISSING") << "\n";
        return has_ranking ? 0 : 1;
    }

    // Тест T3: Конкурентність (A і B одночасно шлють запити, C запитує LIST/PROBE)
    int run_t3_concurrency(const Options& opts) {
        ClientSession cA("A"), cB("B"), cC("C");
        if (!cA.connect_and_hello(opts.host, opts.port) ||
            !cB.connect_and_hello(opts.host, opts.port) ||
            !cC.connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: connect/HELLO for A, B, C\n";
            return 1;
        }

        std::string rA, rB, rC;
        bool okA = false, okB = false, okC = false;

        std::thread tA([&]() { okA = cA.request("PROBE", { "concA" }, rA); });
        std::thread tB([&]() { okB = cB.request("PROBE", { "concB" }, rB); });
        std::thread tC([&]() { okC = cC.request("LIST", {}, rC); }); // у CLOSED або IDEAS поверне OK, у IDLE - BAD_STATE

        tA.join();
        tB.join();
        tC.join();

        cA.quit_and_close();
        cB.quit_and_close();
        cC.quit_and_close();

        bool pass = okA && (rA.find(";OK;concA") != std::string::npos) &&
            okB && (rB.find(";OK;concB") != std::string::npos) &&
            okC && (rC.find("RES;") == 0);
        std::cout << (pass ? "PASS" : "FAIL") << ": A='" << rA << "', B='" << rB << "', C='" << rC << "'\n";
        return pass ? 0 : 1;
    }

    // Тест T4: Валідація (невідома команда, некоректний аргумент, повторний HELLO/ID)
    int run_t4_validation(const Options& opts) {
        ClientSession cA("A"), cDupA("A"), cB("B");
        if (!cA.connect_and_hello(opts.host, opts.port) ||
            !cB.connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: connect/HELLO for A, B\n";
            return 1;
        }

        std::string rUnknown, rBadArg, rDupSession, rDupClient, rConflictStart, rStillAlive;

        // 1. Невідома команда -> ERR;UNKNOWN_OP
        cA.request("UNKNOWN_CMD", {}, rUnknown);
        // 2. Некоректний аргумент (порожній PROBE без token або час START поза 5000..60000) -> ERR;BAD_REQUEST
        cA.request("START", { "100", "100" }, rBadArg);
        // 3. Повторний HELLO в межах вже авторизованого з'єднання -> ERR;BAD_STATE
        cA.request("HELLO", {}, rDupSession);
        // 4. Одночасний дублікат client_id "A" з іншого з'єднання -> ERR;DUPLICATE
        std::string dupHelloReply;
        bool dupConnected = cDupA.connect_and_hello(opts.host, opts.port, &dupHelloReply);
        // 5. START не від клієнта A (від B) -> ERR;CONFLICT або ERR;BAD_STATE
        cB.request("START", { "5000", "5000" }, rConflictStart);
        // 6. Перевірка, що валідний сеанс A залишається працездатним
        cA.request("PROBE", { "validA" }, rStillAlive);

        cDupA.close();
        cA.quit_and_close();
        cB.quit_and_close();

        bool pass = (rUnknown.find(";ERR;UNKNOWN_OP") != std::string::npos) &&
            (rBadArg.find(";ERR;BAD_REQUEST") != std::string::npos) &&
            (rDupSession.find(";ERR;BAD_STATE") != std::string::npos) &&
            (!dupConnected && dupHelloReply.find(";ERR;DUPLICATE") != std::string::npos) &&
            (rConflictStart.find(";ERR;") != std::string::npos) &&
            (rStillAlive.find(";OK;validA") != std::string::npos);

        std::cout << (pass ? "PASS" : "FAIL")
            << ": Unknown='" << rUnknown << "', BadArg='" << rBadArg
            << "', DupHello='" << rDupSession << "', DupId='" << dupHelloReply
            << "', StillAlive='" << rStillAlive << "'\n";
        return pass ? 0 : 1;
    }

    // Тест T5: Розрив з'єднання без QUIT -> сервер звільняє client_id, інші клієнти працюють
    int run_t5_disconnect(const Options& opts) {
        ClientSession cA("A");
        auto cB = std::make_unique<ClientSession>("B");

        if (!cA.connect_and_hello(opts.host, opts.port) ||
            !cB->connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: initial connect A/B\n";
            return 1;
        }

        // Примусово закриваємо сокет B без QUIT
        cB->close();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // A продовжує працювати, а новий клієнт із тим самим ID "B" може знову підключитися
        std::string rA, rReB;
        ClientSession cB_reconnected("B");
        bool ok = cA.request("PROBE", { "aliveA" }, rA) && (rA.find(";OK;aliveA") != std::string::npos) &&
            cB_reconnected.connect_and_hello(opts.host, opts.port) &&
            cB_reconnected.request("PROBE", { "reB" }, rReB) && (rReB.find(";OK;reB") != std::string::npos);

        cB_reconnected.quit_and_close();
        cA.quit_and_close();

        std::cout << (ok ? "PASS" : "FAIL") << ": A='" << rA << "', ReconnectedB='" << rReB << "'\n";
        return ok ? 0 : 1;
    }

    // Тест T6: Перевірка відмови помічника (після вбивства TallyService сервер не зависає і повертає ERR;HELPER_ERROR)
    int run_t6_helper_failure(const Options& opts) {
        ClientSession cA("A");
        if (!cA.connect_and_hello(opts.host, opts.port)) {
            std::cout << "FAIL: connect A\n";
            return 1;
        }
        std::string rProbe;
        bool got = cA.request("PROBE", { "dead_helper" }, rProbe);
        cA.quit_and_close();

        bool ok = got && (rProbe.find(";ERR;HELPER_ERROR") != std::string::npos);
        std::cout << (ok ? "PASS" : "FAIL") << ": PROBE after helper kill -> '" << rProbe << "'\n";
        return ok ? 0 : 1;
    }

    // Тест T7: Навантажувальний експеримент (N = 1, 5, 10 клієнтів по 50 PROBE)
    int run_t7_load(const Options& opts) {
        ideaboard::CsvLogger::instance().init("logs/loadtester.csv", "LoadTester");

        HANDLE hServer = nullptr;
        if (opts.server_pid != 0) {
            hServer = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, opts.server_pid);
            if (!hServer) {
                std::cerr << "[WARN] OpenProcess failed for PID " << opts.server_pid
                    << " (err=" << GetLastError() << ")\n";
            }
        }

        std::vector<std::unique_ptr<ClientSession>> sessions;
        sessions.reserve(static_cast<size_t>(opts.clients));

        for (int i = 1; i <= opts.clients; ++i) {
            auto s = std::make_unique<ClientSession>("L" + std::to_string(i));
            if (!s->connect_and_hello(opts.host, opts.port)) {
                std::cerr << "[ERR] Failed to connect/HELLO L" << i << "\n";
                if (hServer) ::CloseHandle(hServer);
                return 1;
            }
            sessions.push_back(std::move(s));
        }

        CpuTimesMs cpu_before{};
        bool has_cpu_before = query_process_cpu_ms(hServer, cpu_before);

        std::atomic<uint64_t> success_count{ 0 };
        std::atomic<uint64_t> error_count{ 0 };
        std::vector<double> success_rtts_ms;
        std::mutex rtt_mtx;
        success_rtts_ms.reserve(static_cast<size_t>(opts.clients) * static_cast<size_t>(opts.requests));

        auto bench_start = std::chrono::steady_clock::now();

        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(opts.clients));

        for (int i = 0; i < opts.clients; ++i) {
            workers.emplace_back([&, i]() {
                std::vector<double> local_rtts;
                local_rtts.reserve(static_cast<size_t>(opts.requests));
                uint64_t local_ok = 0;
                uint64_t local_err = 0;

                for (int j = 1; j <= opts.requests; ++j) {
                    std::string token = "tok_" + std::to_string(i + 1) + "_" + std::to_string(j);
                    std::string res;

                    auto t0 = std::chrono::steady_clock::now();
                    bool ok = sessions[static_cast<size_t>(i)]->request("PROBE", { token }, res);
                    auto t1 = std::chrono::steady_clock::now();

                    double rtt_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    if (ok && res.find(";OK;" + token) != std::string::npos) {
                        ++local_ok;
                        local_rtts.push_back(rtt_ms);
                    }
                    else {
                        ++local_err;
                    }
                }

                success_count.fetch_add(local_ok, std::memory_order_relaxed);
                error_count.fetch_add(local_err, std::memory_order_relaxed);

                std::lock_guard<std::mutex> lk(rtt_mtx);
                success_rtts_ms.insert(success_rtts_ms.end(), local_rtts.begin(), local_rtts.end());
                });
        }

        for (auto& th : workers) {
            th.join();
        }

        auto bench_end = std::chrono::steady_clock::now();

        // Знімаємо CPU та RAM сервера ДО відключення клієнтів (вимога п. 5 розд. 14 методички)
        CpuTimesMs cpu_after{};
        bool has_cpu_after = query_process_cpu_ms(hServer, cpu_after);

        MemoryStatsKb mem_stats{};
        bool has_mem = query_process_memory_kb(hServer, mem_stats);

        if (hServer) {
            ::CloseHandle(hServer);
            hServer = nullptr;
        }

        for (auto& s : sessions) {
            s->quit_and_close();
        }

        double total_time_s = std::chrono::duration<double>(bench_end - bench_start).count();
        double sum_rtt = 0.0;
        for (double r : success_rtts_ms) sum_rtt += r;
        double avg_rtt_ms = success_rtts_ms.empty() ? 0.0 : (sum_rtt / static_cast<double>(success_rtts_ms.size()));

        uint64_t ok_cnt = success_count.load();
        uint64_t err_cnt = error_count.load();
        double throughput = (total_time_s > 0.0) ? (static_cast<double>(ok_cnt) / total_time_s) : 0.0;
        double delta_cpu_ms = (has_cpu_before && has_cpu_after)
            ? std::max(0.0, cpu_after.total_ms() - cpu_before.total_ms())
            : 0.0;
        double ws_kb = has_mem ? mem_stats.working_set_kb : 0.0;

        std::ostringstream log_msg;
        log_msg << "N=" << opts.clients
            << ";S=" << ok_cnt
            << ";E=" << err_cnt
            << ";T_s=" << std::fixed << std::setprecision(4) << total_time_s
            << ";RTT_ms=" << std::setprecision(3) << avg_rtt_ms
            << ";Throughput=" << std::setprecision(2) << throughput
            << ";CPU_ms=" << std::setprecision(2) << delta_cpu_ms
            << ";RAM_KB=" << std::setprecision(1) << ws_kb;
        ideaboard::CsvLogger::instance().log("ALL", "T7", "BENCHMARK", log_msg.str());

        std::cout << "\n=== Table 19 Row (N = " << opts.clients << ") ===\n";
        std::cout << std::left
            << std::setw(6) << "N"
            << std::setw(12) << "S/E"
            << std::setw(12) << "T, s"
            << std::setw(15) << "RTT avg, ms"
            << std::setw(16) << "S/T, req/s"
            << std::setw(14) << "CPU, ms"
            << std::setw(16) << "RAM, KB" << "\n";

        std::string se = std::to_string(ok_cnt) + "/" + std::to_string(err_cnt);
        std::cout << std::left << std::fixed
            << std::setw(6) << opts.clients
            << std::setw(12) << se
            << std::setw(12) << std::setprecision(4) << total_time_s
            << std::setw(15) << std::setprecision(3) << avg_rtt_ms
            << std::setw(16) << std::setprecision(2) << throughput
            << std::setw(14) << std::setprecision(2) << delta_cpu_ms
            << std::setw(16) << std::setprecision(1) << ws_kb << "\n";

        return (err_cnt == 0) ? 0 : 2;
    }

} // namespace

int main(int argc, char* argv[]) {
    Options opts;
    if (!parse_args(argc, argv, opts)) return 1;

    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    int rc = 1;
    if (opts.mode == "t1")            rc = run_t1(opts);
    else if (opts.mode == "scenario") rc = run_t2_scenario(opts);
    else if (opts.mode == "t3")       rc = run_t3_concurrency(opts);
    else if (opts.mode == "t4")       rc = run_t4_validation(opts);
    else if (opts.mode == "t5")       rc = run_t5_disconnect(opts);
    else if (opts.mode == "t6")       rc = run_t6_helper_failure(opts);
    else                              rc = run_t7_load(opts);

    ::WSACleanup();
    return rc;
}
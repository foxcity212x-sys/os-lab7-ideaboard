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
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Psapi.lib")

namespace {

    struct Options {
        std::string mode = "load"; // "load" або "single"
        std::string host = "127.0.0.1";
        int port = 50707;
        int clients = 10;
        int requests = 50;
        DWORD server_pid = 0;

        // Для режиму single
        std::string client_id = "A";
        std::string req_id = "1";
        std::string op = "PROBE";
        std::vector<std::string> args;
        bool send_hello_first = false;
        bool send_quit_after = false;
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
        // FILETIME має крок 100 наносекунд -> 10000 одиниць у 1 мс
        return static_cast<double>(uli.QuadPart) / 10000.0;
    }

    bool query_process_cpu_ms(HANDLE hProc, CpuTimesMs& out) {
        if (!hProc || hProc == INVALID_HANDLE_VALUE) {
            return false;
        }
        FILETIME creation{}, exit_t{}, kernel{}, user{};
        if (!GetProcessTimes(hProc, &creation, &exit_t, &kernel, &user)) {
            return false;
        }
        out.kernel_ms = filetime_to_ms(kernel);
        out.user_ms = filetime_to_ms(user);
        return true;
    }

    bool query_process_memory_kb(HANDLE hProc, MemoryStatsKb& out) {
        if (!hProc || hProc == INVALID_HANDLE_VALUE) {
            return false;
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (!GetProcessMemoryInfo(hProc, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            return false;
        }
        out.working_set_kb = static_cast<double>(pmc.WorkingSetSize) / 1024.0;
        out.peak_working_set_kb = static_cast<double>(pmc.PeakWorkingSetSize) / 1024.0;
        return true;
    }

    class TcpConnection {
    public:
        TcpConnection() = default;
        ~TcpConnection() { close(); }

        TcpConnection(const TcpConnection&) = delete;
        TcpConnection& operator=(const TcpConnection&) = delete;

        bool connect_to(const std::string& host, int port) {
            close();
            sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock_ == INVALID_SOCKET) {
                return false;
            }

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(port));
            if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
                close();
                return false;
            }

            // Тайм-аут читання для захисту від зависання під час тестів
            DWORD timeout_ms = 10000;
            ::setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

            if (::connect(sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
                close();
                return false;
            }
            return true;
        }

        bool send_line(const std::string& line) {
            if (sock_ == INVALID_SOCKET) {
                return false;
            }
            std::string framed = line;
            if (framed.empty() || framed.back() != '\n') {
                framed.push_back('\n');
            }
            if (framed.size() > ideaboard::MAX_REQ_LEN) {
                return false;
            }
            return ideaboard::send_all(sock_, framed);
        }

        // Читає наступний кадр RES;... ігноруючи асинхронні EVT;...
        bool recv_response(std::string& out_res, std::vector<std::string>& out_events) {
            if (sock_ == INVALID_SOCKET) {
                return false;
            }
            while (true) {
                std::string line;
                ideaboard::RecvStatus st =
                    ideaboard::recv_line(sock_, recv_buf_, line, ideaboard::MAX_MSG_LEN);
                if (st != ideaboard::RecvStatus::OK) {
                    return false;
                }
                if (line.rfind("EVT;", 0) == 0) {
                    out_events.push_back(line);
                    continue;
                }
                out_res = std::move(line);
                return true;
            }
        }

        void close() {
            if (sock_ != INVALID_SOCKET) {
                ::shutdown(sock_, SD_BOTH);
                ::closesocket(sock_);
                sock_ = INVALID_SOCKET;
            }
            recv_buf_.clear();
        }

    private:
        SOCKET sock_ = INVALID_SOCKET;
        std::string recv_buf_;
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
            else if (arg == "--server-pid") {
                if (!need_val(arg, val)) return false;
                try {
                    opts.server_pid = static_cast<DWORD>(std::stoul(val));
                }
                catch (...) {
                    return false;
                }
            }
            else if (arg == "--id") {
                if (!need_val(arg, opts.client_id)) return false;
            }
            else if (arg == "--req-id") {
                if (!need_val(arg, opts.req_id)) return false;
            }
            else if (arg == "--op") {
                if (!need_val(arg, opts.op)) return false;
            }
            else if (arg == "--arg") {
                if (!need_val(arg, val)) return false;
                opts.args.push_back(val);
            }
            else if (arg == "--hello") {
                opts.send_hello_first = true;
            }
            else if (arg == "--quit") {
                opts.send_quit_after = true;
            }
            else if (arg == "--help" || arg == "-h") {
                std::cout
                    << "Usage:\n"
                    << "  LoadTester.exe --port 50707 --clients 10 --requests 50 --server-pid <PID>\n"
                    << "  LoadTester.exe --mode single --port 50707 --id A [--hello] --op ADD --arg I1 --arg \"Idea text\" [--quit]\n";
                return false;
            }
            else {
                std::cerr << "Unknown argument: " << arg << "\n";
                return false;
            }
        }
        return true;
    }

    int run_single_mode(const Options& opts) {
        ideaboard::CsvLogger::instance().init("logs/loadtester.csv", "LoadTester");

        TcpConnection conn;
        if (!conn.connect_to(opts.host, opts.port)) {
            std::cout << "CONN_ERR\n";
            ideaboard::CsvLogger::instance().log(opts.client_id, opts.req_id, opts.op, "CONN_ERR");
            return 1;
        }

        std::vector<std::string> events;
        if (opts.send_hello_first) {
            std::string hello_req = "REQ;0;" + opts.client_id + ";HELLO";
            std::string hello_res;
            if (!conn.send_line(hello_req) || !conn.recv_response(hello_res, events)) {
                std::cout << "HELLO_ERR\n";
                return 1;
            }
        }

        std::string req = "REQ;" + opts.req_id + ";" + opts.client_id + ";" + opts.op;
        for (const auto& a : opts.args) {
            req += ";" + a;
        }

        if (!conn.send_line(req)) {
            std::cout << "SEND_ERR\n";
            ideaboard::CsvLogger::instance().log(opts.client_id, opts.req_id, opts.op, "SEND_ERR");
            return 1;
        }

        std::string res;
        if (!conn.recv_response(res, events)) {
            std::cout << "RECV_ERR\n";
            ideaboard::CsvLogger::instance().log(opts.client_id, opts.req_id, opts.op, "RECV_ERR");
            return 1;
        }

        for (const auto& ev : events) {
            std::cout << ev << "\n";
        }
        std::cout << res << "\n";
        ideaboard::CsvLogger::instance().log(opts.client_id, opts.req_id, opts.op, res);

        if (opts.send_quit_after) {
            std::string quit_req = "REQ;9999;" + opts.client_id + ";QUIT";
            std::string quit_res;
            if (conn.send_line(quit_req)) {
                conn.recv_response(quit_res, events);
            }
        }

        conn.close();
        return 0;
    }

    int run_load_test_t7(const Options& opts) {
        ideaboard::CsvLogger::instance().init("logs/loadtester.csv", "LoadTester");

        HANDLE hServer = nullptr;
        if (opts.server_pid != 0) {
            hServer = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, opts.server_pid);
            if (!hServer) {
                std::cerr << "[WARN] OpenProcess failed for PID " << opts.server_pid
                    << " (err=" << GetLastError() << "). CPU/RAM deltas will be 0.\n";
            }
        }

        std::vector<std::unique_ptr<TcpConnection>> conns;
        conns.reserve(static_cast<size_t>(opts.clients));

        for (int i = 1; i <= opts.clients; ++i) {
            auto c = std::make_unique<TcpConnection>();
            if (!c->connect_to(opts.host, opts.port)) {
                std::cerr << "[ERR] Failed to connect client L" << i << "\n";
                if (hServer) ::CloseHandle(hServer);
                return 1;
            }
            std::string cid = "L" + std::to_string(i);
            std::vector<std::string> evs;
            std::string hello_res;
            if (!c->send_line("REQ;1;" + cid + ";HELLO") || !c->recv_response(hello_res, evs)) {
                std::cerr << "[ERR] HELLO failed for " << cid << "\n";
                if (hServer) ::CloseHandle(hServer);
                return 1;
            }
            conns.push_back(std::move(c));
        }

        CpuTimesMs cpu_before{};
        bool has_cpu_before = query_process_cpu_ms(hServer, cpu_before);

        std::atomic<uint64_t> success_count{ 0 };
        std::atomic<uint64_t> error_count{ 0 };
        std::vector<double> all_rtts_ms;
        std::mutex rtt_mtx;
        all_rtts_ms.reserve(static_cast<size_t>(opts.clients) * static_cast<size_t>(opts.requests));

        auto bench_start = std::chrono::steady_clock::now();

        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(opts.clients));

        for (int i = 0; i < opts.clients; ++i) {
            workers.emplace_back([&, i]() {
                std::string cid = "L" + std::to_string(i + 1);
                std::vector<double> local_rtts;
                local_rtts.reserve(static_cast<size_t>(opts.requests));
                uint64_t local_ok = 0;
                uint64_t local_err = 0;

                for (int j = 1; j <= opts.requests; ++j) {
                    int seq = j + 1; // 1 був HELLO
                    std::string token = "tok_" + std::to_string(i + 1) + "_" + std::to_string(j);
                    std::string req = "REQ;" + std::to_string(seq) + ";" + cid + ";PROBE;" + token;

                    auto t0 = std::chrono::steady_clock::now();
                    bool sent = conns[static_cast<size_t>(i)]->send_line(req);
                    std::string res;
                    std::vector<std::string> evs;
                    bool got = sent && conns[static_cast<size_t>(i)]->recv_response(res, evs);
                    auto t1 = std::chrono::steady_clock::now();

                    double rtt_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
                    local_rtts.push_back(rtt_ms);

                    if (got && res.find(";OK;") != std::string::npos) {
                        ++local_ok;
                    }
                    else {
                        ++local_err;
                    }
                }

                success_count.fetch_add(local_ok, std::memory_order_relaxed);
                error_count.fetch_add(local_err, std::memory_order_relaxed);

                std::lock_guard<std::mutex> lk(rtt_mtx);
                all_rtts_ms.insert(all_rtts_ms.end(), local_rtts.begin(), local_rtts.end());
                });
        }

        for (auto& th : workers) {
            th.join();
        }

        auto bench_end = std::chrono::steady_clock::now();

        // Фіксуємо метрики сервера ДО закриття клієнтських з'єднань
        CpuTimesMs cpu_after{};
        bool has_cpu_after = query_process_cpu_ms(hServer, cpu_after);

        MemoryStatsKb mem_stats{};
        bool has_mem = query_process_memory_kb(hServer, mem_stats);

        if (hServer) {
            ::CloseHandle(hServer);
            hServer = nullptr;
        }

        // Коректно завершуємо клієнтські сесії через QUIT
        for (int i = 0; i < opts.clients; ++i) {
            std::string cid = "L" + std::to_string(i + 1);
            std::string quit_res;
            std::vector<std::string> evs;
            if (conns[static_cast<size_t>(i)]->send_line("REQ;9999;" + cid + ";QUIT")) {
                conns[static_cast<size_t>(i)]->recv_response(quit_res, evs);
            }
            conns[static_cast<size_t>(i)]->close();
        }

        double total_time_s = std::chrono::duration<double>(bench_end - bench_start).count();
        double sum_rtt = 0.0;
        for (double r : all_rtts_ms) {
            sum_rtt += r;
        }
        double avg_rtt_ms = all_rtts_ms.empty() ? 0.0 : (sum_rtt / static_cast<double>(all_rtts_ms.size()));
        uint64_t ok_cnt = success_count.load();
        uint64_t err_cnt = error_count.load();
        double throughput_req_per_s = (total_time_s > 0.0) ? (static_cast<double>(ok_cnt) / total_time_s) : 0.0;
        double delta_cpu_ms = (has_cpu_before && has_cpu_after)
            ? std::max(0.0, cpu_after.total_ms() - cpu_before.total_ms())
            : 0.0;
        double ws_kb = has_mem ? mem_stats.working_set_kb : 0.0;

        std::ostringstream oss;
        oss << "N=" << opts.clients
            << ", S/E=" << ok_cnt << "/" << err_cnt
            << ", T_s=" << std::fixed << std::setprecision(4) << total_time_s
            << ", avg_RTT_ms=" << std::setprecision(3) << avg_rtt_ms
            << ", S/T=" << std::setprecision(2) << throughput_req_per_s
            << ", dCPU_ms=" << std::setprecision(2) << delta_cpu_ms
            << ", WS_KB=" << std::setprecision(1) << ws_kb;

        ideaboard::CsvLogger::instance().log("ALL", "T7", "BENCHMARK", oss.str());

        std::cout << "\n=== T7 Benchmark Summary ===\n";
        std::cout << std::left
            << std::setw(6) << "N"
            << std::setw(12) << "S/E"
            << std::setw(12) << "T (s)"
            << std::setw(15) << "Avg RTT (ms)"
            << std::setw(16) << "S/T (req/s)"
            << std::setw(16) << "Delta CPU (ms)"
            << std::setw(18) << "WorkingSet (KB)" << "\n";

        std::string se_str = std::to_string(ok_cnt) + "/" + std::to_string(err_cnt);
        std::cout << std::left << std::fixed
            << std::setw(6) << opts.clients
            << std::setw(12) << se_str
            << std::setw(12) << std::setprecision(4) << total_time_s
            << std::setw(15) << std::setprecision(3) << avg_rtt_ms
            << std::setw(16) << std::setprecision(2) << throughput_req_per_s
            << std::setw(16) << std::setprecision(2) << delta_cpu_ms
            << std::setw(18) << std::setprecision(1) << ws_kb << "\n";

        return (err_cnt == 0) ? 0 : 2;
    }

} // namespace

int main(int argc, char* argv[]) {
    Options opts;
    if (!parse_args(argc, argv, opts)) {
        return 1;
    }

    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 1;
    }

    int rc = (opts.mode == "single") ? run_single_mode(opts) : run_load_test_t7(opts);

    ::WSACleanup();
    return rc;
}
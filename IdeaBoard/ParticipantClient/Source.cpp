// ParticipantClient -- консольний клієнт IdeaBoard (Студент 2).
//
// Запуск:  ParticipantClient.exe --port 50707 --id A
//
// Архітектура клієнта (два потоки):
//   * основний потік  -- читає команди користувача, формує REQ, надсилає на сервер
//                        і чекає на RES з тим самим request_id (до 10 с);
//   * потік читання   -- єдиний, хто викликає recv(); збирає байти до LF, розрізняє
//                        RES (відповідь на запит) та EVT (подія від сервера, може
//                        надійти будь-коли, також коли користувач нічого не вводить).
//
// Правила протоколу (README, розділ 3): "REQ;<id>;<client_id>;<OP>[;args]\n",
// не більше одного незавершеного запиту, REQ <= 512 байт, RES/EVT <= 4096 байт.

#include "protocol.h"
#include "logger.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace ideaboard;

namespace {

    constexpr int REQUEST_TIMEOUT_MS = 10000;  // скінченний строк очікування відповіді (завдання, п. 13)

    // ---------- Спільний стан між основним потоком та потоком читання ----------

    struct Shared {
        SOCKET sock = INVALID_SOCKET;
        std::string client_id;

        std::mutex out_mtx;    // серіалізує вивід у консоль (RES/EVT не перемішуються)
        std::mutex send_mtx;   // один писач на сокет (захист від змішування кадрів)

        // Очікування відповіді
        std::mutex res_mtx;
        std::condition_variable res_cv;
        int pending_id = 0;        // id запиту, на який чекаємо (0 -- нічого не чекаємо)
        bool res_ready = false;
        std::string res_line;      // повний рядок RES

        std::atomic<bool> connected{ false };
        std::atomic<bool> quitting{ false };  // true після відправки QUIT -- закриття з'єднання очікуване
    };

    Shared g;

    void print_line(const std::string& s) {
        std::lock_guard<std::mutex> lk(g.out_mtx);
        std::cout << s << std::endl;
    }

    void close_socket() {
        if (g.sock != INVALID_SOCKET) {
            shutdown(g.sock, SD_BOTH);
            closesocket(g.sock);
            g.sock = INVALID_SOCKET;
        }
    }

    // ---------- Форматований вивід ----------

    std::string pretty_list(const std::string& items) {
        if (items == "EMPTY") return "  (ідей поки немає)";
        std::string out;
        for (const auto& it : split_str(items, ',')) {
            size_t colon = it.find(':');
            if (colon == std::string::npos) out += "  " + it + "\n";
            else out += "  " + it.substr(0, colon) + " - " + it.substr(colon + 1) + "\n";
        }
        if (!out.empty() && out.back() == '\n') out.pop_back();
        return out;
    }

    void describe_response(const std::string& op, const std::vector<std::string>& f) {
        // f: RES;<id>;OK|ERR;data...
        if (f.size() < 3) { print_line("[RES] некоректна відповідь сервера"); return; }
        if (f[2] == "ERR") {
            print_line("[RES] ПОМИЛКА " + (f.size() > 3 ? f[3] : std::string("?")) + " (операція " + op + ")");
            return;
        }
        if (op == "LIST" && f.size() > 3) {
            print_line("[RES] Список ідей:\n" + pretty_list(f[3]));
        }
        else if (op == "RESULTS" && f.size() > 4) {
            print_line("[RES] Топ-3: " + f[3] + "\n      Повний рейтинг: " + f[4]);
        }
        else {
            std::string s = "[RES] OK (" + op + ")";
            for (size_t i = 3; i < f.size(); ++i) s += " " + f[i];
            print_line(s);
        }
    }

    // ---------- Потік читання: RES та EVT ----------

    void reader_thread() {
        std::string buf;
        while (true) {
            std::string line;
            RecvStatus st = recv_line(g.sock, buf, line, MAX_MSG_LEN);

            if (st == RecvStatus::TOO_LONG) {
                // Надмірний кадр відкинуто; продовжуємо читати наступні.
                CsvLogger::instance().log(g.client_id, "-", "RECV", "ERR_FRAME_TOO_LONG");
                print_line("[!] Отримано надто довгий кадр, відкинуто");
                continue;
            }
            if (st != RecvStatus::OK) {
                // CLOSED (EOF) або помилка recv.
                bool expected = g.quitting.load();
                g.connected = false;
                {   // розбудити основний потік, якщо він чекає на відповідь
                    std::lock_guard<std::mutex> lk(g.res_mtx);
                    g.res_ready = true;
                    g.res_line.clear();
                }
                g.res_cv.notify_all();
                if (expected) {
                    CsvLogger::instance().log(g.client_id, "-", "DISCONNECT", "AFTER_QUIT");
                    return;
                }
                CsvLogger::instance().log(g.client_id, "-", "DISCONNECT",
                    st == RecvStatus::CLOSED ? "SERVER_CLOSED" : "RECV_ERROR");
                print_line(std::string("[!] З'єднання з сервером втрачено (") +
                    (st == RecvStatus::CLOSED ? "сервер закрив з'єднання" : "помилка recv") +
                    "). Клієнт завершує роботу.");
                // Основний потік може бути заблокований на читанні stdin -- завершуємо процес
                // контрольовано: звільняємо сокет та Winsock, без зависання.
                close_socket();
                WSACleanup();
                std::exit(2);
            }

            auto f = split_str(line, ';');
            if (f.empty()) continue;

            if (f[0] == "EVT") {
                std::string evt = f.size() > 1 ? f[1] : "?";
                std::string data;
                for (size_t i = 2; i < f.size(); ++i) data += (i > 2 ? ";" : "") + f[i];
                CsvLogger::instance().log(g.client_id, evt, "EVT", data.empty() ? "-" : data);

                if (evt == "PHASE") print_line("[EVT] Фаза змінилась -> " + data);
                else if (evt == "RESULT_READY") print_line("[EVT] Рейтинг готовий. Введіть: results");
                else print_line("[EVT] " + line);
            }
            else if (f[0] == "RES" && f.size() >= 3) {
                int rid = 0;
                parse_positive_int(f[1], rid);   // "0" означає, що сервер не зміг розібрати id запиту
                std::lock_guard<std::mutex> lk(g.res_mtx);
                if (g.pending_id != 0 && (rid == g.pending_id || f[1] == "0")) {
                    g.res_line = line;
                    g.res_ready = true;
                    g.res_cv.notify_all();
                }
                else {
                    // Запізніла відповідь на запит, що вже вичерпав тайм-аут, або невідомий id.
                    CsvLogger::instance().log(g.client_id, f[1], "RES", "UNEXPECTED");
                    print_line("[!] Неочікувана відповідь (id=" + f[1] + "), ігнорую: " + line);
                }
            }
            else {
                CsvLogger::instance().log(g.client_id, "-", "RECV", "ERR_UNKNOWN_FRAME");
                print_line("[!] Невідомий кадр від сервера: " + line);
            }
        }
    }

    // ---------- Надсилання запиту та очікування відповіді ----------

    enum class Outcome { OK, SERVER_ERR, TIMEOUT, DISCONNECTED, SEND_FAIL };

    int g_next_req_id = 1;

    // op -- назва операції, args -- аргументи після OP. Виводить результат, повертає Outcome.
    Outcome request(const std::string& op, const std::vector<std::string>& args) {
        if (!g.connected) {
            print_line("[!] Немає з'єднання з сервером");
            return Outcome::DISCONNECTED;
        }

        int req_id = g_next_req_id++;
        std::string frame = "REQ;" + std::to_string(req_id) + ";" + g.client_id + ";" + op;
        for (const auto& a : args) frame += ";" + a;
        frame += "\n";

        if (frame.size() > MAX_REQ_LEN) {   // перевірка перед надсиланням (512 байт включно з LF)
            print_line("[!] Запит перевищує 512 байтів");
            CsvLogger::instance().log(g.client_id, std::to_string(req_id), op, "ERR_TOO_LONG_LOCAL");
            return Outcome::SEND_FAIL;
        }

        {   // готуємо очікування ДО send, щоб швидка відповідь не загубилась
            std::lock_guard<std::mutex> lk(g.res_mtx);
            g.pending_id = req_id;
            g.res_ready = false;
            g.res_line.clear();
        }

        bool sent;
        {
            std::lock_guard<std::mutex> lk(g.send_mtx);
            sent = send_all(g.sock, frame);
        }
        if (!sent) {
            {
                std::lock_guard<std::mutex> lk(g.res_mtx);
                g.pending_id = 0;
            }
            CsvLogger::instance().log(g.client_id, std::to_string(req_id), op, "ERR_SEND");
            print_line("[!] Помилка надсилання (WSA " + std::to_string(WSAGetLastError()) + ")");
            return Outcome::SEND_FAIL;
        }

        std::string line;
        bool got;
        {
            std::unique_lock<std::mutex> lk(g.res_mtx);
            got = g.res_cv.wait_for(lk, std::chrono::milliseconds(REQUEST_TIMEOUT_MS),
                [] { return g.res_ready; });
            line = g.res_line;
            g.pending_id = 0;
        }

        if (!got) {
            // Не повторюємо запит автоматично: результат на сервері невідомий (розділ 10 методички).
            CsvLogger::instance().log(g.client_id, std::to_string(req_id), op, "TIMEOUT_UNKNOWN");
            print_line("[!] Тайм-аут 10 с: результат операції " + op +
                " НЕВІДОМИЙ. Перевірте стан командою list/results перед повтором.");
            return Outcome::TIMEOUT;
        }
        if (line.empty()) {   // reader повідомив про розрив
            CsvLogger::instance().log(g.client_id, std::to_string(req_id), op, "ERR_DISCONNECTED");
            print_line("[!] З'єднання розірвано до отримання відповіді; результат " + op + " невизначений");
            return Outcome::DISCONNECTED;
        }

        auto f = split_str(line, ';');
        describe_response(op, f);
        bool ok = f.size() >= 3 && f[2] == "OK";
        CsvLogger::instance().log(g.client_id, std::to_string(req_id), op,
            ok ? "OK" : ("ERR_" + (f.size() > 3 ? f[3] : std::string("?"))));
        return ok ? Outcome::OK : Outcome::SERVER_ERR;
    }

    // ---------- Розбір команд користувача ----------

    void print_help() {
        print_line(
            "Команди:\n"
            "  start <ideas_ms> <vote_ms>   почати сеанс (лише клієнт A; 5000..60000 мс)\n"
            "  add <idea_id> <текст>        додати ідею (фаза IDEAS, текст до 80 символів)\n"
            "  vote <idea_id>               проголосувати (фаза VOTING, до 3 голосів)\n"
            "  list                         список ідей\n"
            "  results                      рейтинг (після фази CLOSED)\n"
            "  probe <token>                перевірка каналу сервер-помічник\n"
            "  help                         ця довідка\n"
            "  quit                         завершити сеанс");
    }

    bool bad_arg(const std::string& msg) { print_line("[!] " + msg); return false; }

    // Повертає false, якщо потрібно завершити цикл.
    bool handle_command(const std::string& input) {
        std::istringstream iss(input);
        std::string cmd;
        if (!(iss >> cmd)) return true;   // порожній рядок
        for (auto& c : cmd) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        if (cmd == "help" || cmd == "?") { print_help(); return true; }

        if (cmd == "quit" || cmd == "exit") {
            g.quitting = true;               // закриття з'єднання після QUIT -- очікуване
            request("QUIT", {});
            return false;
        }
        if (cmd == "list") { request("LIST", {});    return true; }
        if (cmd == "results") { request("RESULTS", {}); return true; }

        if (cmd == "probe") {
            std::string token;
            if (!(iss >> token) || !is_valid_token_id(token, 64)) {
                bad_arg("probe <token>: літери, цифри, '_' або '-', до 64 символів");
                return true;
            }
            request("PROBE", { token });
            return true;
        }
        if (cmd == "vote") {
            std::string id;
            if (!(iss >> id) || !is_valid_token_id(id, MAX_IDEA_ID_LEN)) {
                bad_arg("vote <idea_id>: літери, цифри, '_' або '-', до 16 символів");
                return true;
            }
            request("VOTE", { id });
            return true;
        }
        if (cmd == "start") {
            std::string a, b;
            int ideas_ms = 0, vote_ms = 0;
            if (!(iss >> a >> b) || !parse_positive_int(a, ideas_ms) || !parse_positive_int(b, vote_ms)) {
                bad_arg("start <ideas_ms> <vote_ms>: два додатні цілі числа");
                return true;
            }
            if (ideas_ms < MIN_PHASE_MS || ideas_ms > MAX_PHASE_MS ||
                vote_ms < MIN_PHASE_MS || vote_ms > MAX_PHASE_MS) {
                bad_arg("тривалість кожної фази має бути в межах 5000..60000 мс");
                return true;
            }
            request("START", { a, b });
            return true;
        }
        if (cmd == "add") {
            std::string id;
            if (!(iss >> id) || !is_valid_token_id(id, MAX_IDEA_ID_LEN)) {
                bad_arg("add <idea_id> <текст>: ID -- літери, цифри, '_' або '-', до 16 символів");
                return true;
            }
            std::string text;
            std::getline(iss, text);
            size_t b = text.find_first_not_of(" \t");
            text = (b == std::string::npos) ? "" : text.substr(b);
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.pop_back();
            if (text.empty() || text.size() > MAX_IDEA_TEXT_LEN) {
                bad_arg("текст ідеї: від 1 до 80 символів");
                return true;
            }
            if (has_forbidden_chars(text)) {
                bad_arg("текст не може містити ';', CR або LF");
                return true;
            }
            request("ADD", { id, text });
            return true;
        }

        // Невідома команда. Локально не відкидаємо, а перевіряємо поведінку сервера (тест T4):
        // сервер має повернути ERR UNKNOWN_OP, а сеанс -- залишитися працездатним.
        if (cmd.rfind("raw:", 0) == 0) {
            std::string op = input.substr(input.find(':') + 1);
            size_t b = op.find_first_not_of(" \t");
            op = (b == std::string::npos) ? "" : op.substr(b);
            if (op.empty() || has_forbidden_chars(op)) { bad_arg("raw:<OP> -- службова команда для тесту T4"); return true; }
            request(op, {});
            return true;
        }
        print_line("[!] Невідома команда '" + cmd + "'. Введіть help.");
        return true;
    }

    // ---------- CLI ----------

    struct Args {
        uint16_t port = 50707;
        std::string id;
        bool ok = false;
    };

    Args parse_args(int argc, char* argv[]) {
        Args a;
        for (int i = 1; i < argc; ++i) {
            std::string s = argv[i];
            if (s == "--port" && i + 1 < argc) {
                std::string v = argv[++i];
                int p = 0;
                if (!parse_positive_int(v, p) || p > 65535) {
                    std::cerr << "Некоректний порт: " << v << "\n";
                    return a;
                }
                a.port = static_cast<uint16_t>(p);
            }
            else if (s == "--id" && i + 1 < argc) {
                a.id = argv[++i];
            }
            else {
                std::cerr << "Невідомий або неповний аргумент: " << s << "\n";
                return a;
            }
        }
        if (a.id.empty() || !is_valid_token_id(a.id, MAX_CLIENT_ID_LEN)) {
            std::cerr << "Потрібен коректний --id (A, B, C, L1..L10; літери/цифри/_/-, до 16 символів)\n";
            return a;
        }
        a.ok = true;
        return a;
    }

} // namespace

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    Args args = parse_args(argc, argv);
    if (!args.ok) {
        std::cerr << "Використання: ParticipantClient --port 50707 --id A\n";
        return 1;
    }
    g.client_id = args.id;

    CsvLogger::instance().init("logs/client_" + g.client_id + ".csv", "CLIENT");

    WSADATA wsa{};
    int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        std::cerr << "WSAStartup failed: " << rc << "\n";
        return 1;
    }

    g.sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g.sock == INVALID_SOCKET) {
        std::cerr << "socket() failed: " << WSAGetLastError() << "\n";
        WSACleanup();
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(args.port);
    if (InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {   // лише loopback
        std::cerr << "InetPtonA failed\n";
        close_socket();
        WSACleanup();
        return 1;
    }
    if (::connect(g.sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "Не вдалося підключитися до 127.0.0.1:" << args.port
            << " (WSA " << WSAGetLastError() << "). Чи запущено BoardServer?\n";
        CsvLogger::instance().log(g.client_id, "-", "CONNECT", "ERR_" + std::to_string(WSAGetLastError()));
        close_socket();
        WSACleanup();
        return 1;
    }
    g.connected = true;
    CsvLogger::instance().log(g.client_id, std::to_string(GetCurrentProcessId()), "CONNECT", "OK");

    // Потік читання стартує до HELLO -- щоб одразу приймати і RES, і EVT.
    std::thread reader(reader_thread);

    std::cout << "ParticipantClient PID " << GetCurrentProcessId()
        << ", id=" << g.client_id << ", сервер 127.0.0.1:" << args.port << std::endl;

    int exit_code = 0;
    if (request("HELLO", {}) != Outcome::OK) {
        // Сервер відхилив реєстрацію (наприклад DUPLICATE) або не відповів.
        std::cerr << "Реєстрація (HELLO) не вдалася. Завершення.\n";
        g.quitting = true;
        exit_code = 1;
    }
    else {
        print_help();
        std::string line;
        while (g.connected && std::getline(std::cin, line)) {
            if (!handle_command(line)) break;
        }
        if (!g.quitting && g.connected) {
            // EOF на stdin (скрипт закінчився) без quit -- завершуємо сеанс коректно.
            g.quitting = true;
            request("QUIT", {});
        }
    }

    // Коректне завершення: закриваємо сокет (це розблокує recv у потоці читання), чекаємо потік.
    g.quitting = true;
    close_socket();
    if (reader.joinable()) reader.join();
    WSACleanup();
    return exit_code;
}

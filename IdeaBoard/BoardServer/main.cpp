#include "board_server.h"
#include "logger.h"
#include <cstdlib>
#include <iostream>
#include <string>

namespace {
    ideaboard::BoardServer* g_server = nullptr;

    BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
        if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
            if (g_server) {
                g_server->stop();
            }
            return TRUE;
        }
        return FALSE;
    }
} // namespace

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    uint16_t port = 50707;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--port" && i + 1 < argc) {
            int parsed = std::atoi(argv[++i]);
            if (parsed > 0 && parsed <= 65535) {
                port = static_cast<uint16_t>(parsed);
            }
        }
    }

    WSADATA wsa{};
    int wsa_rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsa_rc != 0) {
        std::cerr << "WSAStartup failed: " << wsa_rc << "\n";
        return 1;
    }

    ideaboard::CsvLogger::instance().init("logs/server.csv", "SERVER");

    ideaboard::BoardServer server(port);
    g_server = &server;
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    if (!server.start()) {
        WSACleanup();
        return 1;
    }

    server.run();

    g_server = nullptr;
    WSACleanup();
    return 0;
}
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

namespace ideaboard {

constexpr size_t MAX_REQ_LEN = 512;
constexpr size_t MAX_MSG_LEN = 4096;
constexpr size_t MAX_IDEAS = 20;
constexpr size_t MAX_IDEA_ID_LEN = 16;
constexpr size_t MAX_IDEA_TEXT_LEN = 80;
constexpr size_t MAX_CLIENT_ID_LEN = 16;
constexpr int MAX_VOTES_PER_CLIENT = 3;
constexpr int MIN_PHASE_MS = 5000;
constexpr int MAX_PHASE_MS = 60000;
constexpr DWORD HELPER_TIMEOUT_MS = 5000;

inline std::vector<std::string> split_str(const std::string& s, char delim) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

inline void trim_cr(std::string& s) {
    if (!s.empty() && s.back() == '\r') {
        s.pop_back();
    }
}

inline bool has_forbidden_chars(const std::string& s) {
    for (char c : s) {
        if (c == ';' || c == '\r' || c == '\n') {
            return true;
        }
    }
    return false;
}

inline bool is_valid_token_id(const std::string& s, size_t max_len) {
    if (s.empty() || s.size() > max_len) {
        return false;
    }
    for (unsigned char c : s) {
        if (!std::isalnum(c) && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

inline bool parse_positive_int(const std::string& s, int& out_val) {
    if (s.empty() || s.size() > 9) {
        return false;
    }
    for (unsigned char c : s) {
        if (!std::isdigit(c)) {
            return false;
        }
    }
    try {
        int val = std::stoi(s);
        if (val <= 0) {
            return false;
        }
        out_val = val;
        return true;
    } catch (...) {
        return false;
    }
}

inline std::string make_res_ok(const std::string& req_id, const std::vector<std::string>& data = {}) {
    std::string res = "RES;" + req_id + ";OK";
    for (const auto& item : data) {
        res += ";" + item;
    }
    res += "\n";
    return res;
}

inline std::string make_res_err(const std::string& req_id, const std::string& err_code) {
    return "RES;" + req_id + ";ERR;" + err_code + "\n";
}

inline std::string make_evt(const std::string& evt_type, const std::vector<std::string>& data = {}) {
    std::string evt = "EVT;" + evt_type;
    for (const auto& item : data) {
        evt += ";" + item;
    }
    evt += "\n";
    return evt;
}

inline bool send_all(SOCKET s, const std::string& data) {
    const char* ptr = data.data();
    int remaining = static_cast<int>(data.size());
    while (remaining > 0) {
        int sent = ::send(s, ptr, remaining, 0);
        if (sent == SOCKET_ERROR || sent <= 0) {
            return false;
        }
        ptr += sent;
        remaining -= sent;
    }
    return true;
}

enum class RecvStatus {
    OK,
    CLOSED,
    TOO_LONG,
    ERR
};

inline RecvStatus recv_line(SOCKET s, std::string& buffer, std::string& out_line, size_t max_len) {
    while (true) {
        size_t nl_pos = buffer.find('\n');
        if (nl_pos != std::string::npos) {
            if (nl_pos + 1 > max_len) {
                buffer.erase(0, nl_pos + 1);
                return RecvStatus::TOO_LONG;
            }
            out_line = buffer.substr(0, nl_pos);
            buffer.erase(0, nl_pos + 1);
            trim_cr(out_line);
            return RecvStatus::OK;
        }

        if (buffer.size() >= max_len) {
            buffer.clear();
            return RecvStatus::TOO_LONG;
        }

        char chunk[1024];
        int n = ::recv(s, chunk, sizeof(chunk), 0);
        if (n == 0) {
            return RecvStatus::CLOSED;
        }
        if (n == SOCKET_ERROR) {
            return RecvStatus::ERR;
        }
        buffer.append(chunk, static_cast<size_t>(n));
    }
}

} // namespace ideaboard
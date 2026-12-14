#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <fstream>
#include <mutex>
#include <string>

namespace ideaboard {

class CsvLogger {
public:
    static CsvLogger& instance() {
        static CsvLogger inst;
        return inst;
    }

    void init(const std::string& file_path, const std::string& role) {
        std::lock_guard<std::mutex> lock(mtx_);
        CreateDirectoryA("logs", NULL);
        role_ = role;
        pid_ = GetCurrentProcessId();
        file_.open(file_path, std::ios::out | std::ios::app);
        if (file_.is_open()) {
            file_.seekp(0, std::ios::end);
            if (file_.tellp() == 0) {
                file_ << "timestamp_ms,pid,role,client_id,id_or_event,operation,result\n";
                file_.flush();
            }
        }
    }

    void log(const std::string& client_id,
             const std::string& id_or_event,
             const std::string& operation,
             const std::string& result) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!file_.is_open()) {
            return;
        }
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
        file_ << now << ","
              << pid_ << ","
              << escape_csv(role_) << ","
              << escape_csv(client_id) << ","
              << escape_csv(id_or_event) << ","
              << escape_csv(operation) << ","
              << escape_csv(result) << "\n";
        file_.flush();
    }

private:
    CsvLogger() = default;
    ~CsvLogger() {
        if (file_.is_open()) {
            file_.close();
        }
    }

    static std::string escape_csv(const std::string& field) {
        bool need_quotes = false;
        for (char c : field) {
            if (c == ',' || c == '"' || c == '\n' || c == '\r') {
                need_quotes = true;
                break;
            }
        }
        if (!need_quotes) {
            return field;
        }
        std::string escaped = "\"";
        for (char c : field) {
            if (c == '"') {
                escaped += "\"\"";
            } else {
                escaped += c;
            }
        }
        escaped += "\"";
        return escaped;
    }

    std::mutex mtx_;
    std::ofstream file_;
    std::string role_ = "UNKNOWN";
    DWORD pid_ = 0;
};

} // namespace ideaboard
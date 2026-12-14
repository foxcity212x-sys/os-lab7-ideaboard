#include "tally_bridge.h"
#include "logger.h"
#include <iostream>

namespace ideaboard {

    TallyBridge::~TallyBridge() {
        stop();
    }

    std::wstring TallyBridge::get_tally_exe_path() const {
        wchar_t module_path[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(NULL, module_path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return L"TallyService.exe";
        }
        std::wstring path(module_path, len);
        size_t slash = path.find_last_of(L"\\/");
        if (slash == std::wstring::npos) {
            return L"TallyService.exe";
        }
        return path.substr(0, slash + 1) + L"TallyService.exe";
    }

    bool TallyBridge::start() {
        std::lock_guard<std::mutex> lock(pipe_mutex_);
        if (started_) {
            return true;
        }

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = NULL;
        sa.bInheritHandle = TRUE;

        HANDLE child_stdin_read = NULL;
        HANDLE child_stdout_write = NULL;

        if (!CreatePipe(&child_stdin_read, &child_stdin_write_, &sa, 0)) {
            std::cerr << "[TallyBridge] CreatePipe (stdin) failed: " << GetLastError() << "\n";
            return false;
        }
        if (!CreatePipe(&child_stdout_read_, &child_stdout_write, &sa, 0)) {
            std::cerr << "[TallyBridge] CreatePipe (stdout) failed: " << GetLastError() << "\n";
            CloseHandle(child_stdin_read);
            CloseHandle(child_stdin_write_);
            child_stdin_write_ = NULL;
            return false;
        }

        if (!SetHandleInformation(child_stdin_write_, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(child_stdout_read_, HANDLE_FLAG_INHERIT, 0)) {
            std::cerr << "[TallyBridge] SetHandleInformation failed: " << GetLastError() << "\n";
            CloseHandle(child_stdin_read);
            CloseHandle(child_stdin_write_);
            CloseHandle(child_stdout_read_);
            CloseHandle(child_stdout_write);
            child_stdin_write_ = NULL;
            child_stdout_read_ = NULL;
            return false;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = child_stdin_read;
        si.hStdOutput = child_stdout_write;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

        std::wstring exe_path = get_tally_exe_path();
        std::wstring cmd_line = L"\"" + exe_path + L"\"";
        std::vector<wchar_t> cmd_buf(cmd_line.begin(), cmd_line.end());
        cmd_buf.push_back(L'\0');

        BOOL ok = CreateProcessW(
            exe_path.c_str(),
            cmd_buf.data(),
            NULL,
            NULL,
            TRUE,
            0,
            NULL,
            NULL,
            &si,
            &pi_
        );

        CloseHandle(child_stdin_read);
        CloseHandle(child_stdout_write);

        if (!ok) {
            std::cerr << "[TallyBridge] CreateProcessW failed for TallyService.exe, err=" << GetLastError() << "\n";
            CloseHandle(child_stdin_write_);
            CloseHandle(child_stdout_read_);
            child_stdin_write_ = NULL;
            child_stdout_read_ = NULL;
            return false;
        }

        child_pid_ = pi_.dwProcessId;
        started_ = true;
        CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "SPAWN_HELPER", "OK");
        return true;
    }

    bool TallyBridge::write_all_pipe(const std::string& data) {
        const char* ptr = data.data();
        DWORD remaining = static_cast<DWORD>(data.size());
        while (remaining > 0) {
            DWORD written = 0;
            if (!WriteFile(child_stdin_write_, ptr, remaining, &written, NULL) || written == 0) {
                return false;
            }
            ptr += written;
            remaining -= written;
        }
        return true;
    }

    bool TallyBridge::send_command(const std::string& cmd, std::string& out_reply, DWORD timeout_ms) {
        std::lock_guard<std::mutex> lock(pipe_mutex_);
        if (!started_) {
            return false;
        }

        if (WaitForSingleObject(pi_.hProcess, 0) != WAIT_TIMEOUT) {
            CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "HELPER_CHECK", "EXITED_EARLY");
            return false;
        }

        std::string payload = cmd;
        if (payload.empty() || payload.back() != '\n') {
            payload += "\n";
        }

        if (!write_all_pipe(payload)) {
            CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "PIPE_WRITE", "ERR_BROKEN_PIPE");
            return false;
        }

        ULONGLONG deadline = GetTickCount64() + timeout_ms;
        while (true) {
            size_t nl_pos = read_buffer_.find('\n');
            if (nl_pos != std::string::npos) {
                out_reply = read_buffer_.substr(0, nl_pos);
                read_buffer_.erase(0, nl_pos + 1);
                trim_cr(out_reply);
                return true;
            }

            if (read_buffer_.size() > MAX_MSG_LEN) {
                read_buffer_.clear();
                return false;
            }

            DWORD avail = 0;
            if (!PeekNamedPipe(child_stdout_read_, NULL, 0, NULL, &avail, NULL)) {
                CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "PIPE_PEEK", "ERR_BROKEN_PIPE");
                return false;
            }

            if (avail > 0) {
                char buf[1024];
                DWORD to_read = (avail < sizeof(buf)) ? avail : static_cast<DWORD>(sizeof(buf));
                DWORD got = 0;
                if (!ReadFile(child_stdout_read_, buf, to_read, &got, NULL) || got == 0) {
                    return false;
                }
                read_buffer_.append(buf, got);
                continue;
            }

            if (WaitForSingleObject(pi_.hProcess, 0) != WAIT_TIMEOUT) {
                CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "HELPER_WAIT", "PROCESS_TERMINATED");
                return false;
            }

            if (GetTickCount64() >= deadline) {
                CsvLogger::instance().log("SYSTEM", std::to_string(child_pid_), "PIPE_READ", "TIMEOUT");
                return false;
            }

            Sleep(2);
        }
    }

    void TallyBridge::stop() {
        std::lock_guard<std::mutex> lock(pipe_mutex_);
        if (!started_) {
            return;
        }

        if (WaitForSingleObject(pi_.hProcess, 0) == WAIT_TIMEOUT) {
            write_all_pipe("SHUTDOWN\n");
            if (WaitForSingleObject(pi_.hProcess, 1000) == WAIT_TIMEOUT) {
                TerminateProcess(pi_.hProcess, 0);
            }
        }

        if (child_stdin_write_) {
            CloseHandle(child_stdin_write_);
            child_stdin_write_ = NULL;
        }
        if (child_stdout_read_) {
            CloseHandle(child_stdout_read_);
            child_stdout_read_ = NULL;
        }
        if (pi_.hProcess) {
            CloseHandle(pi_.hProcess);
            pi_.hProcess = NULL;
        }
        if (pi_.hThread) {
            CloseHandle(pi_.hThread);
            pi_.hThread = NULL;
        }
        started_ = false;
    }

} // namespace ideaboard
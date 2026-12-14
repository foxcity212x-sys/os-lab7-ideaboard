#pragma once

#include "protocol.h"
#include <mutex>
#include <string>

namespace ideaboard {

class TallyBridge {
public:
    TallyBridge() = default;
    ~TallyBridge();

    TallyBridge(const TallyBridge&) = delete;
    TallyBridge& operator=(const TallyBridge&) = delete;

    bool start();
    void stop();
    bool send_command(const std::string& cmd, std::string& out_reply, DWORD timeout_ms = HELPER_TIMEOUT_MS);
    DWORD child_pid() const { return child_pid_; }

private:
    std::wstring get_tally_exe_path() const;
    bool write_all_pipe(const std::string& data);

    HANDLE child_stdin_write_ = NULL;
    HANDLE child_stdout_read_ = NULL;
    PROCESS_INFORMATION pi_{};
    DWORD child_pid_ = 0;
    std::string read_buffer_;
    std::mutex pipe_mutex_;
    bool started_ = false;
};

} // namespace ideaboard
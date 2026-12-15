// main.cpp - TallyService.exe: helper process of IdeaBoard.
// Started by BoardServer via CreateProcessW with STARTF_USESTDHANDLES:
//   stdin  <- anonymous pipe "to_tally"   (commands from the server)
//   stdout -> anonymous pipe "from_tally" (replies to the server)
//   stderr -> server console (diagnostics only, never protocol data)
// Can also be started manually in a console for testing:
//   TallyService.exe   then type   PING;t1   TALLY;...   SHUTDOWN
#include "tally_engine.h"

#include "logger.h"
#include "protocol.h"

#include <cstdio>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main() {
#ifdef _WIN32
    // Binary mode: "\n" is written as a single LF (text mode would add CR),
    // and input bytes are passed through unchanged.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    using namespace ideaboard;
    CsvLogger::instance().init("logs/tally.csv", "TALLY");
    const std::string pid = std::to_string(GetCurrentProcessId());
    CsvLogger::instance().log("SYSTEM", pid, "START", "OK");
    std::cerr << "[TallyService] started, PID=" << pid << "\n";

    TallyEngine engine("ranking.csv");
    std::string line;

    // One command per line. getline returns false on EOF (the server closed
    // its write end of the pipe) or on a read error.
    while (std::getline(std::cin, line)) {
        trim_cr(line);                 // tolerate CRLF from a manual console
        if (line.empty()) continue;

        bool should_exit = false;
        std::string reply = engine.handle_line(line, should_exit);

        // Every reply is flushed at once, otherwise the server would wait
        // in ReadFile while the text sits in our stdout buffer.
        std::cout << reply << "\n" << std::flush;
        if (!std::cout) {              // server's read end is closed
            CsvLogger::instance().log("SYSTEM", pid, "WRITE_STDOUT", "ERR_BROKEN_PIPE");
            std::cerr << "[TallyService] cannot write reply, exiting\n";
            return 1;
        }
        if (should_exit) {
            CsvLogger::instance().log("SYSTEM", pid, "EXIT", "SHUTDOWN");
            std::cerr << "[TallyService] SHUTDOWN received, exiting\n";
            return 0;
        }
    }

    CsvLogger::instance().log("SYSTEM", pid, "EXIT", "EOF");
    std::cerr << "[TallyService] stdin closed (EOF), exiting\n";
    return 0;
}

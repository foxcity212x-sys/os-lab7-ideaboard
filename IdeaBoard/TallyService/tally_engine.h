// tally_engine.h - TallyService: processing of the internal pipe protocol
// (BoardServer <-> TallyService) and ranking of ideas.
//
// Commands (one line each, LF-terminated):
//   PING;<token>                                   -> ACK;<token>
//   TALLY;<ideas_cnt>;<votes_cnt>;<ideas>;<votes>  -> RANKED;<top3_csv>;<full_csv>
//        ideas: I1=Text1,I2=Text2   or NONE
//        votes: A:I1,A:I3,B:I2       or NONE
//   SHUTDOWN                                       -> BYE (then exit code 0)
// Any malformed line gets ERR;BAD_REQUEST, unknown command ERR;UNKNOWN_OP.
#pragma once

#include <string>
#include <vector>

namespace ideaboard {

struct RankedIdea {
    std::string id;
    std::string text;
    int votes = 0;
};

struct TallyResult {
    std::vector<RankedIdea> ranking;   // sorted: votes DESC, id ASC
    int counted_votes = 0;             // valid votes included in the ranking
    int ignored_votes = 0;             // votes for unknown ideas / duplicates
};

class TallyEngine {
public:
    // ranking_path - file written on every TALLY (ranking.csv by default)
    explicit TallyEngine(std::string ranking_path = "ranking.csv");

    // Processes one command line (without LF). Returns the reply line
    // (without LF). Sets should_exit = true after SHUTDOWN.
    std::string handle_line(const std::string& line, bool& should_exit);

    // Pure computation, used by handle_line and for testing.
    // Returns false and fills error on malformed input.
    static bool compute(const std::string& ideas_cnt, const std::string& votes_cnt,
                        const std::string& ideas_csv, const std::string& votes_csv,
                        TallyResult& out, std::string& error);

    static std::string top3_csv(const TallyResult& r);   // "I3,I4,I1" or NONE
    static std::string full_csv(const TallyResult& r);   // "I3=3,I4=2" or NONE

private:
    bool write_ranking_csv(const TallyResult& r, std::string& error) const;
    std::string handle_tally(const std::vector<std::string>& parts);

    std::string ranking_path_;
};

} // namespace ideaboard

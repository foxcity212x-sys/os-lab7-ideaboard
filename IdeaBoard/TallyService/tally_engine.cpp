// tally_engine.cpp - TallyService protocol handling and ranking.
#include "tally_engine.h"

#include "logger.h"
#include "protocol.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <utility>

namespace ideaboard {

namespace {

// Non-negative decimal integer (0 is allowed, unlike parse_positive_int).
bool parse_count(const std::string& s, int& out) {
    if (s.empty() || s.size() > 6) return false;
    int v = 0;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

bool is_empty_list(const std::string& s) {
    return s.empty() || s == "NONE" || s == "0";
}

// CSV field for ranking.csv: quote if it contains a comma or a quote.
std::string csv_field(const std::string& s) {
    if (s.find_first_of(",\"") == std::string::npos) return s;
    std::string r = "\"";
    for (char c : s) {
        if (c == '"') r += "\"\"";
        else r += c;
    }
    return r + "\"";
}

void log_event(const std::string& event, const std::string& op, const std::string& result) {
    CsvLogger::instance().log("SERVER", event, op, result);
}

} // namespace

TallyEngine::TallyEngine(std::string ranking_path)
    : ranking_path_(std::move(ranking_path)) {}

std::string TallyEngine::handle_line(const std::string& line, bool& should_exit) {
    should_exit = false;
    if (line.size() > MAX_MSG_LEN) {
        log_event("-", "PARSE", "ERR_TOO_LONG");
        return "ERR;BAD_REQUEST";
    }

    std::vector<std::string> parts = split_str(line, ';');
    const std::string& op = parts[0];

    if (op == "PING") {
        if (parts.size() != 2 || parts[1].empty()) {
            log_event("-", "PING", "ERR_BAD_REQUEST");
            return "ERR;BAD_REQUEST";
        }
        log_event(parts[1], "PING", "ACK");
        return "ACK;" + parts[1];
    }
    if (op == "TALLY") {
        return handle_tally(parts);
    }
    if (op == "SHUTDOWN") {
        log_event("-", "SHUTDOWN", "BYE");
        should_exit = true;
        return "BYE";
    }

    log_event("-", op.empty() ? "EMPTY" : op, "ERR_UNKNOWN_OP");
    return "ERR;UNKNOWN_OP";
}

std::string TallyEngine::handle_tally(const std::vector<std::string>& parts) {
    if (parts.size() != 5) {
        log_event("TALLY", "TALLY", "ERR_BAD_REQUEST fields=" + std::to_string(parts.size()));
        return "ERR;BAD_REQUEST";
    }

    TallyResult result;
    std::string error;
    if (!compute(parts[1], parts[2], parts[3], parts[4], result, error)) {
        log_event("TALLY", "TALLY", "ERR_BAD_REQUEST " + error);
        return "ERR;BAD_REQUEST";
    }
    if (!write_ranking_csv(result, error)) {
        log_event("TALLY", "WRITE_RANKING", "ERR " + error);
        return "ERR;HELPER_ERROR";
    }

    std::string top3 = top3_csv(result);
    std::string full = full_csv(result);
    log_event("TALLY", "TALLY",
              "OK ideas=" + std::to_string(result.ranking.size()) +
              " votes=" + std::to_string(result.counted_votes) +
              " ignored=" + std::to_string(result.ignored_votes) +
              " top3=" + top3);
    return "RANKED;" + top3 + ";" + full;
}

bool TallyEngine::compute(const std::string& ideas_cnt, const std::string& votes_cnt,
                          const std::string& ideas_csv, const std::string& votes_csv,
                          TallyResult& out, std::string& error) {
    out = TallyResult{};
    int n_ideas = 0, n_votes = 0;
    if (!parse_count(ideas_cnt, n_ideas) || !parse_count(votes_cnt, n_votes)) {
        error = "bad counters";
        return false;
    }

    // ---- ideas: I1=Text1,I2=Text2
    std::vector<RankedIdea> ideas;
    if (!is_empty_list(ideas_csv)) {
        for (const std::string& item : split_str(ideas_csv, ',')) {
            size_t eq = item.find('=');
            if (eq == std::string::npos) {
                error = "idea without '=': " + item;
                return false;
            }
            RankedIdea idea;
            idea.id = item.substr(0, eq);
            idea.text = item.substr(eq + 1);
            if (!is_valid_token_id(idea.id, MAX_IDEA_ID_LEN) ||
                idea.text.size() > MAX_IDEA_TEXT_LEN) {
                error = "bad idea: " + item;
                return false;
            }
            for (const RankedIdea& other : ideas) {
                if (other.id == idea.id) {
                    error = "duplicate idea id: " + idea.id;
                    return false;
                }
            }
            ideas.push_back(idea);
        }
    }
    if (static_cast<int>(ideas.size()) != n_ideas || ideas.size() > MAX_IDEAS) {
        error = "ideas_cnt mismatch";
        return false;
    }

    // ---- votes: A:I1,B:I3 (only votes for existing ideas are counted)
    int entries = 0;
    std::set<std::pair<std::string, std::string>> seen;   // (client, idea)
    if (!is_empty_list(votes_csv)) {
        for (const std::string& item : split_str(votes_csv, ',')) {
            size_t colon = item.find(':');
            if (colon == std::string::npos) {
                error = "vote without ':': " + item;
                return false;
            }
            std::string client = item.substr(0, colon);
            std::string idea_id = item.substr(colon + 1);
            if (!is_valid_token_id(client, MAX_CLIENT_ID_LEN) ||
                !is_valid_token_id(idea_id, MAX_IDEA_ID_LEN)) {
                error = "bad vote: " + item;
                return false;
            }
            ++entries;

            auto it = std::find_if(ideas.begin(), ideas.end(),
                                   [&](const RankedIdea& i) { return i.id == idea_id; });
            if (it == ideas.end() || !seen.insert({client, idea_id}).second) {
                ++out.ignored_votes;        // unknown idea or repeated vote
                continue;
            }
            ++it->votes;
            ++out.counted_votes;
        }
    }
    if (entries != n_votes) {
        error = "votes_cnt mismatch";
        return false;
    }

    // ---- ranking: votes DESC, then idea_id ASC (lexicographic)
    std::sort(ideas.begin(), ideas.end(), [](const RankedIdea& a, const RankedIdea& b) {
        if (a.votes != b.votes) return a.votes > b.votes;
        return a.id < b.id;
    });
    out.ranking = std::move(ideas);
    return true;
}

std::string TallyEngine::top3_csv(const TallyResult& r) {
    if (r.ranking.empty()) return "NONE";
    std::string s;
    for (size_t i = 0; i < r.ranking.size() && i < 3; ++i) {
        if (i) s += ",";
        s += r.ranking[i].id;
    }
    return s;
}

std::string TallyEngine::full_csv(const TallyResult& r) {
    if (r.ranking.empty()) return "NONE";
    std::string s;
    for (size_t i = 0; i < r.ranking.size(); ++i) {
        if (i) s += ",";
        s += r.ranking[i].id + "=" + std::to_string(r.ranking[i].votes);
    }
    return s;
}

// Writes ranking.csv: first into a temporary file, then replaces the old
// ranking in one step, so a reader never sees a half-written file.
bool TallyEngine::write_ranking_csv(const TallyResult& r, std::string& error) const {
    const std::string tmp = ranking_path_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!f) {
            error = "cannot open " + tmp;
            return false;
        }
        f << "rank,idea_id,text,votes,is_top3\n";
        std::string top3_pipe;
        for (size_t i = 0; i < r.ranking.size(); ++i) {
            const RankedIdea& idea = r.ranking[i];
            bool top = i < 3;
            f << (i + 1) << "," << idea.id << "," << csv_field(idea.text) << ","
              << idea.votes << "," << (top ? "YES" : "NO") << "\n";
            if (top) top3_pipe += (top3_pipe.empty() ? "" : "|") + idea.id;
        }
        f << "SUMMARY,ideas=" << r.ranking.size()
          << ",votes=" << r.counted_votes
          << ",top3=" << (top3_pipe.empty() ? "NONE" : top3_pipe)
          << ",winner=" << (r.counted_votes == 0 ? "NONE" : r.ranking[0].id) << "\n";
        f.flush();
        if (!f) {
            error = "write failed " + tmp;
            return false;
        }
    }
    if (!MoveFileExA(tmp.c_str(), ranking_path_.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = "MoveFileExA failed, code " + std::to_string(GetLastError());
        DeleteFileA(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace ideaboard

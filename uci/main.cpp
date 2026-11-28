// engine_uci: speaks the UCI protocol over stdin/stdout.
// Protocol reference: https://www.shredderchess.com/download/div/uci.zip

#include <chrono>
#include <cstdint>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <chess.hpp>

#include "engine/search.hpp"
#include "engine/time_manager.hpp"

namespace {

// Prints one UCI "info" line for a depth `findBestMove` just finished —
// what GUIs use to show live depth/score/nps while the engine is still
// thinking, and what a Lichess bot's "!eval" chat command reports (without
// this, there was nothing for either to show: see engine_wrapper.py's
// get_stats(), which only has whatever "info" lines the engine itself sent).
void printInfo(int depth, int score, std::chrono::milliseconds elapsed, std::uint64_t nodes,
               const std::vector<chess::Move>& pv) {
    std::ostringstream out;
    out << "info depth " << depth;

    const int magnitude = score < 0 ? -score : score;
    if (magnitude > engine::kMateScore - 1000) {
        // Close enough to a mate score to report as one: convert the
        // remaining plies to the moves-to-mate count UCI expects, keeping
        // the side (positive = this engine mates, negative = gets mated).
        const int pliesToMate = engine::kMateScore - magnitude;
        const int movesToMate = (pliesToMate + 1) / 2;
        out << " score mate " << (score > 0 ? movesToMate : -movesToMate);
    } else {
        out << " score cp " << score;
    }

    const long long ms = elapsed.count();
    out << " nodes " << nodes << " time " << ms;
    if (ms > 0) out << " nps " << (nodes * 1000ULL / static_cast<unsigned long long>(ms));

    if (!pv.empty()) {
        out << " pv";
        for (chess::Move m : pv) out << " " << chess::uci::moveToUci(m);
    }

    std::cout << out.str() << "\n";
}

engine::TimeLimit parseGo(std::istringstream& tokens) {
    using namespace std::chrono_literals;
    engine::TimeLimit limit;
    std::string token;
    while (tokens >> token) {
        if (token == "wtime") {
            long long ms; tokens >> ms;
            limit.whiteTime = std::chrono::milliseconds(ms);
        } else if (token == "btime") {
            long long ms; tokens >> ms;
            limit.blackTime = std::chrono::milliseconds(ms);
        } else if (token == "winc") {
            long long ms; tokens >> ms;
            limit.whiteIncrement = std::chrono::milliseconds(ms);
        } else if (token == "binc") {
            long long ms; tokens >> ms;
            limit.blackIncrement = std::chrono::milliseconds(ms);
        } else if (token == "movestogo") {
            int n; tokens >> n;
            limit.movesToGo = n;
        } else if (token == "depth") {
            int d; tokens >> d;
            limit.depth = d;
        } else if (token == "movetime") {
            long long ms; tokens >> ms;
            limit.moveTime = std::chrono::milliseconds(ms);
        } else if (token == "nodes") {
            std::uint64_t n; tokens >> n;
            limit.nodes = n; // not enforced by the search yet; parsed so it isn't mistaken for a move string
        } else if (token == "infinite") {
            limit.infinite = true;
        }
        // "ponder", "mate", and "searchmoves ..." are accepted by the UCI
        // spec but intentionally unsupported here: unknown tokens (and
        // searchmoves' move list) are simply skipped over.
    }

    if (limit.infinite && !limit.moveTime && !limit.depth) {
        // There's no cancellation hook into an in-progress search (findBestMove
        // is one blocking call), so real "search until told to stop" isn't
        // possible yet. Approximate it with a long but finite budget instead
        // of hanging forever if "stop" never arrives.
        limit.moveTime = 600000ms;
    }

    return limit;
}

// uciToMove() only parses the string's shape (source/target squares, promo
// letter) — it doesn't check the move is actually legal here. Validating
// against the real legal move list before playing it is what caught a real
// bug before (see the opening book's buildBook/lookupBookMove): acting on an
// unvalidated Move later crashes deep inside makeMove instead of failing
// cleanly right here.
chess::Move parseLegalMove(const chess::Board& board, const std::string& uci) {
    chess::Move candidate = chess::uci::uciToMove(board, uci);
    if (candidate == chess::Move::NO_MOVE) return chess::Move::NO_MOVE;

    chess::Movelist legal;
    chess::movegen::legalmoves(legal, board);
    for (chess::Move m : legal) {
        if (m == candidate) return m;
    }
    return chess::Move::NO_MOVE;
}

void applyPosition(chess::Board& board, std::istringstream& tokens) {
    std::vector<std::string> rest;
    std::string tok;
    while (tokens >> tok) rest.push_back(tok);

    std::size_t movesIdx = rest.size();
    for (std::size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == "moves") { movesIdx = i; break; }
    }

    if (!rest.empty() && rest[0] == "startpos") {
        board = chess::Board();
    } else if (!rest.empty() && rest[0] == "fen") {
        std::string fen;
        for (std::size_t i = 1; i < movesIdx; ++i) {
            if (!fen.empty()) fen += ' ';
            fen += rest[i];
        }
        board.setFen(fen);
    }

    for (std::size_t i = movesIdx + 1; i < rest.size(); ++i) {
        chess::Move m = parseLegalMove(board, rest[i]);
        if (m == chess::Move::NO_MOVE) break; // malformed/illegal move in the list: stop applying
        board.makeMove(m);
    }
}

} // namespace

int main() {
    // UCI GUIs expect unbuffered, line-oriented output.
    std::ios::sync_with_stdio(false);
    std::cout.setf(std::ios::unitbuf);

    chess::Board board; // starts at the standard initial position

    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream tokens(line);
        std::string command;
        tokens >> command;

        if (command == "uci") {
            std::cout << "id name BobetteChessEngine\n";
            std::cout << "id author Wanton\n";
            std::cout << "uciok\n";
        } else if (command == "isready") {
            std::cout << "readyok\n";
        } else if (command == "ucinewgame") {
            board = chess::Board();
        } else if (command == "position") {
            applyPosition(board, tokens);
        } else if (command == "go") {
            engine::TimeLimit limit = parseGo(tokens);
            chess::Move best = engine::findBestMove(board, limit, nullptr, printInfo);
            std::cout << "bestmove "
                      << (best == chess::Move::NO_MOVE ? "0000" : chess::uci::moveToUci(best))
                      << "\n";
        } else if (command == "stop") {
            // No cancellation hook into an in-progress search exists yet —
            // by the time this is read, "go" has already finished and
            // printed its bestmove, so there's nothing left to stop.
        } else if (command == "quit") {
            break;
        }
        // Unknown commands are ignored, as the UCI spec requires.
    }

    return 0;
}
